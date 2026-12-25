// Linux Host implementation — real Wayland window/surface/input via
// framework/vk_canvas/platform/linux (WaylandDisplay/WaylandWindow), no
// stubbing. See ../host.hh's class comment for what genuinely has no
// Wayland equivalent (edge-snap, cross-monitor re-fit) vs what does
// (Complete mode's fullscreen, via xdg_toplevel's set_fullscreen()).
#include "host.hh"
#include "file_byte_reader.hh"
#include "app_paths.hh"
#include "wayland_platform.hh"
#include "wayland_display.hh"
#include "wayland_window.hh"
#include "keys.hh"      // vk_canvas: the portable key:: space
#include "renderer.hh"

#include <sys/timerfd.h>
#include <sys/wait.h>   // waitpid, for openUrl()'s forked xdg-open
#include <unistd.h>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <chrono>
#include <algorithm>
#include <mutex>
#include <utility>
#include <vector>

namespace {
// Default surface size, used until the compositor's first configure lands and
// as the primaryMonitor() fallback when no output has been advertised yet
// (Wayland has no "work area" concept — see host.hh).
constexpr int kDefaultW = 1200;
constexpr int kDefaultH = 700;
}

class LinuxHost : public Host, public InputSink {
public:
    // The Wayland connection (and its output/monitor list) is established
    // here, not in init(), so primaryMonitor() can be answered before any
    // window exists — the same way Windows' MonitorFromPoint can.
    LinuxHost() : display_(std::make_unique<WaylandDisplay>()) {}

    ~LinuxHost() override {
        if (seekTimerFd_ >= 0) ::close(seekTimerFd_);
    }

    std::string exeDir() const override { return app_paths::exeDir(); }

    void setWindowOptions(const WindowOptions& options) override { windowOptions_ = options; }

    void setFullscreen(bool on) override {
        if (!window_) return;
        if (on) {
            window_->set_fullscreen(find_output(outputName_));
        } else {
            window_->unset_fullscreen();
        }
    }

    bool init(AppView* owner) override {
        owner_ = owner;
        if (!display_->valid()) {
            fprintf(stderr, "[LinuxHost] Failed to connect to Wayland display\n");
            return false;
        }

        // The size the app asked for, defaulting to the historical 1200x700.
        // Wayland has no "set my size" call: the constructor's first buffer is
        // the request, and the compositor may answer with its own tile.
        const uint32_t width = static_cast<uint32_t>(std::max(1, windowOptions_.width));
        const uint32_t height = static_cast<uint32_t>(std::max(1, windowOptions_.height));
        window_ = std::make_unique<WaylandWindow>(*display_, APP_SHELL_WINDOW_TITLE,
                                                   APP_SHELL_APP_ID, width, height);
        if (!window_->valid()) {
            fprintf(stderr, "[LinuxHost] Failed to create Wayland window\n");
            return false;
        }
        display_->set_sink(window_->surface(), this);

        surfaceProvider_ = std::make_unique<WaylandSurfaceProvider>(*display_, *window_);

        // Fullscreen only when asked for. The compositor answers with a
        // configure asynchronously (unlike Windows' synchronous SetWindowPos),
        // and pump() calls onHostResized() once that resize actually lands.
        outputName_ = windowOptions_.output;
        if (windowOptions_.fullscreen) {
            window_->set_fullscreen(find_output(outputName_));
        }

        seekTimerFd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        return true;
    }

    SurfaceProvider& surfaceProvider() override { return *surfaceProvider_; }
    AssetReader&     assetReader()     override { return assets_; }
    // fonts/ is a plain directory next to the executable here, so the trivial
    // filesystem reader is the whole implementation. Android is where this
    // and assetReader() stop being interchangeable — see host.hh.
    AssetReader&     dataReader()      override { return dataReader_; }

    void* secondaryWindowHandle() override { return display_.get(); }

    void showWindow() override {
        // Wayland windows are visible once the first frame commits — there
        // is no separate "make visible" call the way Windows' ShowWindow is.
    }

    float displayDpi() const override {
        return display_ ? display_->primaryDpi() : 0.0f;
    }

    MonitorInfo primaryMonitor() const override {
        MonitorInfo mi{};
        const auto& outputs = display_->outputs();
        if (!outputs.empty()) {
            // Wayland has no "primary" output concept; index 0 by
            // convention (see WaylandDisplay's own doc comment).
            const auto& o = outputs[0];
            mi.bounds = { o.x, o.y, o.x + o.width, o.y + o.height };
        } else {
            mi.bounds = { 0, 0, kDefaultW, kDefaultH };
        }
        mi.workArea = mi.bounds;  // no work-area concept on Wayland
        return mi;
    }

    void adaptToCurrentMonitor() override {
        // No-op: Wayland clients cannot query "which monitor am I nearest"
        // or reposition themselves — see host.hh's class comment.
    }

    void snapToEdge(SnapEdge) override {
        // No-op: Wayland clients cannot set their own window position.
    }

    void registerHotkey(int id, int keyCode) override {
        hotkeys_.emplace_back(id, keyCode);
    }

    void invalidate() override { requestFrame(); }

    // The FrameWaker seam: the display's eventfd is polled by dispatch(), so a
    // write from any thread ends a pump() that is blocking with no timeout.
    void wakeLoop() override { if (display_) display_->waker().wake(); }

    void setCursor(CursorShape shape) override {
        if (!window_) return;
        // Two enums on purpose: host.hh's is the portable one, WaylandDisplay's
        // belongs to the backend. This is the only place they meet.
        using WlShape = WaylandDisplay::CursorShape;
        // Hidden is a per-surface POLICY in vk_canvas (set_cursor_hidden), not
        // a shape — and it wins over any later set_cursor_shape (see
        // wayland_display.cc), so every visible shape must clear it first.
        // Matches ArtWindow's own one-time registration for its window.
        if (shape == CursorShape::Hidden) {
            display_->set_cursor_hidden(window_->surface(), true);
            return;
        }
        display_->set_cursor_hidden(window_->surface(), false);
        WlShape want = WlShape::Arrow;
        switch (shape) {
        case CursorShape::Hand: want = WlShape::Hand; break;
        case CursorShape::Text: want = WlShape::Text; break;
        case CursorShape::Arrow: break;
        case CursorShape::Hidden: break;   // handled above
        }
        display_->set_cursor_shape(window_->surface(), want);
    }

    void setKeepAwake(bool on) override {
        if (!window_) return;
        display_->set_idle_inhibited(window_->surface(), on);
    }

    void setShortcutsGrab(bool on) override {
        if (!window_) return;
        display_->set_shortcuts_inhibited(window_->surface(), on);
    }

    void postAppEvent(int id, intptr_t p1, intptr_t p2) override {
        {
            std::lock_guard<std::mutex> lk(eventsMu_);
            events_.push_back({id, p1, p2});
        }
        // A post is a reason to draw too (new data), and the wake ends the wait.
        requestFrame();
    }

    void startTimer(int id, int intervalMs) override {
        // One timer fd, so the id is remembered rather than honoured: whatever
        // the app armed is what fires. A second timer would need a fd map here.
        timerId_ = id;
        itimerspec spec{};
        spec.it_value.tv_sec  = intervalMs / 1000;
        spec.it_value.tv_nsec = (intervalMs % 1000) * 1000000L;
        spec.it_interval = spec.it_value;
        timerfd_settime(seekTimerFd_, 0, &spec, nullptr);
    }

    void stopTimer(int) override {
        itimerspec spec{};
        timerfd_settime(seekTimerFd_, 0, &spec, nullptr);
    }

    void pump(bool haveWork) override {
        if (window_->closed()) { owner_->shutdown(); quit_ = true; return; }

        // Idle means asleep: with nothing to draw, poll() has NO timeout and
        // the process is woken only by the compositor (input, configure,
        // close), the key-repeat timerfd, the app's timerfd, or the waker
        // eventfd (postAppEvent / requestFrame). The timerfd is in the poll so
        // a 16 ms app timer is noticed on time rather than at a timeout.
        if (!display_->dispatch(haveWork ? 0 : -1, seekTimerFd_)) {
            owner_->shutdown();
            quit_ = true;
            return;
        }
        // The close request arrives as a Wayland event, which is what woke us.
        if (window_->closed()) { owner_->shutdown(); quit_ = true; return; }

        if (window_->take_resized()) {
            owner_->onHostResized();
            markFrameWanted();
        }

        // Drain the app timerfd (armed by startTimer()). A tick is the app
        // asking to be run, so it also owes a frame.
        uint64_t expirations = 0;
        if (read(seekTimerFd_, &expirations, sizeof(expirations)) > 0) {
            owner_->onTimer(timerId_);
            markFrameWanted();
        }

        // Drain cross-thread app events posted via postAppEvent(). Keep the
        // buffer as a member: a local vector swap destroyed its capacity every
        // pump, so a producer posting events reallocated on the next frame.
        {
            std::lock_guard<std::mutex> lk(eventsMu_);
            pendingEvents_.swap(events_);
        }
        for (auto& e : pendingEvents_) dispatchAppEvent(e);
        pendingEvents_.clear();
    }

    bool quitRequested() const override { return quit_; }

    void showErrorMessage(const std::string& title, const std::string& msg) override {
        fprintf(stderr, "[%s] %s\n", title.c_str(), msg.c_str());
    }

    // ── Platform services (see host.hh) ─────────────────────────────────────

    // The selection round trip lives in WaylandDisplay, which owns the
    // wl_data_device this needs; there is nothing left to do here but forward.
    void setClipboardText(const std::string& utf8) override {
        display_->set_clipboard_text(utf8);
    }
    std::string getClipboardText() override {
        return display_->get_clipboard_text();
    }

    bool openUrl(const std::string& url) override {
        // Validate BEFORE anything reaches exec. This runs with the user's
        // environment, so a string that is not plainly an http(s) URL must
        // never get the chance to look like a flag or a second argument to
        // xdg-open. Rejecting is safe; guessing is not.
        if (url.find("://") == std::string::npos) return false;
        if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return false;

        pid_t pid = fork();
        if (pid < 0) return false;
        if (pid == 0) {
            execlp("xdg-open", "xdg-open", url.c_str(), (char*)nullptr);
            _exit(127);
        }
        // Reap it: xdg-open returns as soon as it has handed the URL off, so
        // this does not wait for a browser. Not reaping would leave a zombie
        // for every link the user ever opens.
        int status = 0;
        waitpid(pid, &status, 0);
        return true;
    }

    // Not implemented, and it says so by calling back with "" rather than
    // doing nothing: a caller that never hears back cannot tell a cancelled
    // picker from a missing one, and would wait forever for an answer.
    //
    // A real one means xdg-desktop-portal (org.freedesktop.portal.FileChooser)
    // over D-Bus, which is the only way a sandboxed Wayland client can show a
    // file dialog at all — a dependency worth adding deliberately, not as a
    // side effect of this commit.
    void pickDirectory(std::function<void(const std::string&)> cb) override {
        if (cb) cb("");
    }

    // ── InputSink (framework/vk_canvas/core/input.hh) ──────────────────────
    void onPointer(const PointerEvent& e) override {
        markFrameWanted();
        switch (e.action) {
        case PointerAction::Move:
            owner_->onMouseMove((int)e.x, (int)e.y);
            break;
        case PointerAction::Down:
            if (e.button == 0) {
                // Synthesize double-click (Wayland/InputSink has no native
                // dblclk event, unlike Win32's WM_LBUTTONDBLCLK) — same
                // ~400ms/small-radius heuristic most toolkits use.
                using Clock = std::chrono::steady_clock;
                auto now = Clock::now();
                bool isDouble = lastDownValid_ &&
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - lastDownTime_).count() < 400 &&
                    std::abs((int)e.x - lastDownX_) < 4 && std::abs((int)e.y - lastDownY_) < 4;
                lastDownTime_ = now;
                lastDownX_ = (int)e.x; lastDownY_ = (int)e.y;
                lastDownValid_ = true;
                dragStartX_ = (int)e.x; dragStartY_ = (int)e.y;
                dragValid_  = true;
                if (isDouble) {
                    owner_->onLButtonDblClk((int)e.x, (int)e.y);
                    lastDownValid_ = false;  // don't chain a third click into another dblclk
                } else {
                    owner_->onLButtonDown((int)e.x, (int)e.y);
                }
            } else if (e.button == 3) {
                owner_->onNavBack();      // the mouse's back button — see input.hh
            } else if (e.button == 4) {
                owner_->onNavForward();
            }
            break;
        case PointerAction::Up:
            // The plain release goes out FIRST, and unconditionally: an
            // immediate-mode app needs the up edge even for a tap that never
            // moved, and even when the drag bookkeeping below decides the
            // stroke meant nothing.
            if (e.button == 0)
                owner_->onLButtonUp((int)e.x, (int)e.y);
            // A drag that has ended. The 4 px is only "the pointer actually
            // moved" — whether the stroke was long enough to MEAN anything is
            // the app's question, not this file's (PlayerWindow::onDragEnd).
            if (e.button == 0 && dragValid_) {
                const int dx = (int)e.x - dragStartX_, dy = (int)e.y - dragStartY_;
                dragValid_ = false;
                if (std::abs(dx) > 4 || std::abs(dy) > 4)
                    owner_->onDragEnd(dx, dy);
            }
            break;
        case PointerAction::Leave:
            owner_->onMouseLeave();
            break;
        default:
            break;
        }
    }

    void onWheel(const WheelEvent& e) override {
        markFrameWanted();
        // WHEEL_DELTA (120) is the Win32 convention onMouseWheel's callers
        // already assume (see the old WM_MOUSEWHEEL path) — scale Wayland's
        // continuous axis value into the same units so onMouseWheel's
        // existing scroll-step math behaves identically on both platforms.
        owner_->onMouseWheel((int)e.x, (int)e.y, (int)(e.deltaY * 120.0f));
    }

    void onKey(const KeyEvent& e) override {
        markFrameWanted();
        if (e.keyCode == key::Alt) { altHeld_ = e.down; return; }
        if (!e.down) { owner_->onKeyUpPortable(e.keyCode); return; }

        // Alt+<key>: Windows delivers these as system-wide RegisterHotKey
        // WM_HOTKEY messages; Wayland has no cross-compositor equivalent, so
        // this is a focused-window-only check against whatever the app
        // registered — a deliberate, documented narrowing (see host.hh), not a
        // silent drop. The table is the APP's; this file knows no key by name.
        if (altHeld_) {
            for (const auto& hk : hotkeys_) {
                if (hk.second != e.keyCode) continue;
                owner_->onHotkey(hk.first);
                return;
            }
        }
        owner_->onKeyDownPortable(e.keyCode);
    }

    void onChar(const CharEvent& e) override {
        markFrameWanted();
        owner_->onCharPortable(e.codepoint);
    }

private:
    wl_output* find_output(const std::string& name) {
        if (name.empty() || !display_) return nullptr;
        for (const WaylandOutput& output : display_->outputs()) {
            if (output.name == name && output.output != nullptr) return output.output;
        }
        fprintf(stderr, "[LinuxHost] output \"%s\" not found; compositor chooses\n",
                name.c_str());
        return nullptr;
    }

    struct Event { int id; intptr_t p1, p2; };

    int timerId_ = 0;

    // (app hotkey id, key) pairs, Alt implied. A vector because there are seven.
    std::vector<std::pair<int,int>> hotkeys_;

    void dispatchAppEvent(const Event& e) { owner_->onAppEvent(e.id, e.p1, e.p2); }

    AppView* owner_ = nullptr;
    WindowOptions windowOptions_;
    std::unique_ptr<WaylandDisplay> display_;
    std::unique_ptr<WaylandWindow> window_;
    std::string outputName_;
    std::unique_ptr<WaylandSurfaceProvider> surfaceProvider_;
    FileAssetReader assets_;
    FileByteReader  dataReader_;
    bool quit_ = false;
    bool altHeld_ = false;
    int seekTimerFd_ = -1;

    std::mutex eventsMu_;
    std::vector<Event> events_;
    std::vector<Event> pendingEvents_;   // reused by pump()

    bool lastDownValid_ = false;
    std::chrono::steady_clock::time_point lastDownTime_;
    int lastDownX_ = 0, lastDownY_ = 0;
    // Where the button went down, for onDragEnd(). Separate from lastDown*_
    // above: those belong to the double-click heuristic and are cleared by it,
    // and a drag must not be cancelled by a preceding double-click.
    int  dragStartX_ = 0, dragStartY_ = 0;
    bool dragValid_  = false;
};

std::unique_ptr<Host> make_host() {
    return std::make_unique<LinuxHost>();
}

// ── Linux bootstrap (was main.cpp's WinMain) ────────────────────────────────
#include "app_main.hh"  // app_shell_main(), which the APP defines

namespace {

// No minidump equivalent on Linux — flush/close the log before re-raising so
// at least the log's last lines survive a crash, then let the default
// handler produce a core dump (or terminate) exactly as it would have
// otherwise. A real crash-report pipeline (core_pattern helper, etc.) is a
// documented gap, not attempted here.
void crashHandler(int sig) {
    fprintf(stderr, "[Crash][ERROR] Unhandled signal %d\n", sig);
    fflush(stdout);
    fflush(stderr);
    fclose(stdout);
    fclose(stderr);
    signal(sig, SIG_DFL);
    raise(sig);
}

int g_saved_stdout = -1;
int g_saved_stderr = -1;

void openLogFile() {
    // Only when there is no terminal to print to.
    //
    // A log file is the right answer for a program launched from a desktop
    // icon, where stdout goes nowhere and a diagnostic that is not written down
    // is lost. It is the WRONG answer when someone ran the binary in a shell:
    // they are looking at the terminal, and silently redirecting means every
    // message they asked for lands in a file they were not told about. Measured
    // the obvious way — `streamer_gui --selftest` printed nothing at all.
    //
    // isatty() answers exactly the question that distinguishes the two, and it
    // stays right under a pipe or a redirect, where the caller has already said
    // where output should go.
    if (isatty(fileno(stdout))) return;
    g_saved_stdout = dup(fileno(stdout));
    g_saved_stderr = dup(fileno(stderr));
    // app_paths::stateDir() (not the exe's own directory) so a read-only
    // install still gets a log — see app_paths.hh. Identical to the old path
    // unless MATRIX_STATE_HOME was defined at build time. This is the FIRST
    // thing main() does, which is why stateDir() has to be safe to call before
    // anything else exists: it creates the directory itself and falls back to
    // the exe's directory rather than failing.
    std::string logPath = app_paths::stateDir() + APP_SHELL_LOG_NAME ".log";
    freopen(logPath.c_str(), "w", stdout);
    // stderr must share stdout's DESCRIPTOR, not merely its path. Opening the
    // file twice gives the two streams independent offsets: stdout starts at 0
    // and grows, walking straight over everything stderr appended at EOF. The
    // whole audio engine logs to stderr — [AlsaSink], [JackSink], every
    // snd_strerror string — so a log that looked complete was silently missing
    // exactly the lines that explain a backend failure. That is why a crash
    // switching JACK -> ALSA left "not even a message".
    dup2(fileno(stdout), fileno(stderr));
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
}

} // namespace

void app_shell_restore_console() {
    if (g_saved_stdout >= 0) {
        dup2(g_saved_stdout, fileno(stdout));
        close(g_saved_stdout);
        g_saved_stdout = -1;
    }
    if (g_saved_stderr >= 0) {
        dup2(g_saved_stderr, fileno(stderr));
        close(g_saved_stderr);
        g_saved_stderr = -1;
    }
}

int main(int argc, char** argv) {
    openLogFile();
    signal(SIGSEGV, crashHandler);
    signal(SIGABRT, crashHandler);

    return app_shell_main(argc, argv);
}
