#pragma once
#include "app_view.hh"
#include "layout_rect.hh"
#include <string>
#include <memory>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <atomic>

#ifdef _WIN32
#include <windows.h>
#endif

// Forward declaration for Android-only JNI access (see javaVm()/activityObject()).
// On Android, <jni.h> defines JavaVM as a typedef; elsewhere we provide our own.
#if defined(__ANDROID__)
#include <jni.h>
#else
struct _JavaVM;
using JavaVM = _JavaVM;
#endif

// vk_canvas platform seams (framework/vk_canvas/core/platform.hh) — already
// portable base classes, so Host doesn't need to re-abstract rendering at
// all, only window/monitor/input/message-pump concerns.
struct SurfaceProvider;
struct AssetReader;

// Which edge of its monitor a window is asked to sit against. Center is both
// axes at once, which is why it is a fifth value rather than a pair of flags.
enum class SnapEdge { Left, Right, Top, Bottom, Center };

// Pointer images the UI distinguishes. Kept to what a hit-test can honestly
// answer — "this is clickable", "you can type here" — and deliberately
// separate from vk_canvas's own CursorShape so the portable seam doesn't
// depend on the Wayland backend's header; linux_host.cc maps between them.
//
// Hidden is for viewing surfaces — a fullscreen picture is looked at, not
// pointed at. It is a policy, not a shape, so it does not collapse with a
// repeat of itself inside the hosts' "already showing" checks the way Arrow/
// Hand/Text do; each backend answers it with its own hide mechanism
// (Wayland's set_cursor_hidden, Win32's SetCursor(NULL)), and Android has no
// pointer to hide. The next non-Hidden setCursor brings the pointer back.
enum class CursorShape { Arrow, Hand, Text, Hidden };

struct MonitorInfo {
    LayoutRect bounds;    // full monitor bounds, px
    LayoutRect workArea;  // bounds minus taskbar/panels (Windows only; equals bounds elsewhere)
};

// Pixels along each edge of OUR OWN window that the app must not draw in,
// because the hardware or the system already owns them.
//
// Zero on both desktops, and that is not a stub — a desktop window is given a
// rectangle it owns completely. A phone is not: the camera is a hole punched
// through the glass in the middle of the display, and it is still there when
// every system bar is hidden. Nothing can be drawn under it and read.
//
// The distinction that makes this necessary rather than merely tidy: system
// bars are SOFTWARE and can be hidden, so they never belong here — hiding them
// is the right answer and an inset would be a worse one. The cutout is GLASS.
// Measured on a moto g06: hiding the bars extends the window to the full
// 720x1640 panel and puts the app's navigation rail under a 70 px camera
// notch, which is exactly the case this exists for.
struct SafeInsets {
    int top = 0, bottom = 0, left = 0, right = 0;
};

// ── Two vocabularies the host carries and never reads ────────────────────────
//
// Cross-thread notifications an app's background threads need serviced on the
// UI thread — the portable equivalent of PostMessageW(hwnd_, WM_APP_*, ...) —
// and the ids of the repeating timers it asks for.
//
// Both are the APPLICATION's enums, passed through as plain integers. A host
// queues an event and hands the same three numbers back to
// AppView::onAppEvent(); it starts a timer and hands the same id back to
// AppView::onTimer(). Neither ever branches on the value.
//
// They used to be enums declared right here — `AppEvent{TrackChange, ScanDone,
// ArtDecoded, RequestPlay}` and `TimerId{SeekUpdate}` — which is a music
// player's vocabulary sitting in the one file that is supposed to know nothing
// about music. Worse, each backend then had to switch on it, so the same
// dispatch was written out four times over.
//
// Windows maps the event id onto its own WM_APP+N range; Linux and Android
// queue it and drain it from pump(). Windows is also the only backend that
// currently distinguishes timer ids at all (SetTimer needs a real id); the
// other two have one timer fd and ignore the value, which is a narrowing to fix
// on the day a second timer exists, not before.

// How the app wants its window to exist when it first appears. Fullscreen is
// the historical default and stays the default: a consumer that says nothing
// keeps today's behaviour, and a host that cannot honour a request keeps its
// own (a phone window is the activity's surface, whatever this says).
//
// Call it BEFORE Host::init(); the size is what the window is created with, not
// something that can be resized into place afterwards. On a tiling compositor
// the tile size is the compositor's decision — Wayland has no client-side
// "float at this size" request — so honouring the size is a property of the
// compositor, not a promise this seam can make.
struct WindowOptions {
    int width = 1200;
    int height = 700;
    bool fullscreen = true;
    // Wayland connector name to fullscreen on, e.g. "DP-2". Empty means the
    // compositor chooses. A windowed request cannot be positioned by a Wayland
    // client; this only selects the output for a fullscreen request.
    std::string output;
};

// Owns the real OS window handle and drives every window/monitor/input/
// message-pump concern PlayerWindow never touches directly — see
// os/windows_host.cc (moved almost verbatim from the pre-reorg
// create()/wndProc/handleMsg) and os/linux_host.cc (new, built on vk_canvas's
// platform/linux Wayland backend).
//
// Windows and Linux genuinely differ here, not just in mechanism: Wayland
// clients cannot set their own window position or query a monitor's "work
// area" (no taskbar/panel concept is exposed to clients) — so edge-snap
// (snapToEdge) and cross-monitor re-fit (adaptToCurrentMonitor) are windowing-
// shell features with no Wayland equivalent, not just a different API to call
// them through. Both are real no-ops on Linux, documented at the call site,
// not silently-do-nothing bugs. Complete mode's "true fullscreen" DOES have a
// real Wayland equivalent (xdg_toplevel's set_fullscreen()) and uses it.
class Host {
public:
    virtual ~Host() = default;

    // Ask for the window's initial geometry and mode. Call before init().
    // Defaulted to a no-op: a host that has no such concept (Android) or has
    // not implemented it (Win32 today) keeps the mode the app has always got.
    virtual void setWindowOptions(const WindowOptions&) {}

    // Switch an existing window between fullscreen and windowed mode.
    //
    // Wayland answers asynchronously with a configure; the host reports the
    // resulting size through onHostResized(), exactly as it does for an
    // interactive resize. Defaulted to a no-op for hosts without a windowing
    // mode (Android) or without the implementation yet.
    virtual void setFullscreen(bool) {}

    // Portable executable-relative directory, UTF-8, trailing separator.
    // (GetModuleFileNameW-derived on Windows, /proc/self/exe on Linux —
    // same discovery FileAssetReader's own per-platform impl already uses.)
    virtual std::string exeDir() const = 0;

    // Creates the native window, sized to the monitor (true fullscreen).
    // owner's on*()/handle*() methods are what pump() dispatches into.
    // Returns false on failure.
    //
    // There is no mode argument any more: which LAYOUT the app draws is
    // derived from the window's own shape (see ui_orientation.hh) and is none
    // of the host's business. That removal is also what killed applyUiMode(),
    // whose Wayland implementation could only ask the compositor for a
    // fullscreen and wait for an asynchronous configure to come back.
    virtual bool init(AppView* owner) = 0;

    virtual SurfaceProvider& surfaceProvider() = 0;
    virtual AssetReader&     assetReader()     = 0;

    // Reads the app's READ-ONLY shipped data — today that is fonts/ and
    // nothing else — at paths relative to exeDir().
    //
    // Separate from assetReader(), which vk_canvas roots at <exe>/assets/ for
    // its shaders. On both desktops this is a plain filesystem read and the
    // two could have been one; on Android they genuinely differ in kind,
    // because the faces are not files at all — they live inside the APK and
    // come out through AAssetManager. Routing the font opens through here is
    // what lets PlayerWindow::create() load its typeface with no #ifdef and
    // no knowledge that an APK exists: exeDir() is "" on Android, so
    // exeDir() + "fonts/…" is exactly the asset name.
    //
    // NOT for the music library. Album art and audio files are ordinary
    // absolute paths on every platform, and go on reading through
    // FileByteReader directly.
    virtual AssetReader&     dataReader()      = 0;

    // Opaque per-platform handle so a second top-level window (ArtWindow)
    // can share the platform's connection instead of opening an
    // independent one of its own. Windows: unused (nullptr) — ArtWindow
    // builds a fully independent HWND from scratch, no dependency on Host
    // at all. Linux: the WaylandDisplay* the main window's WaylandWindow
    // was created on, so ArtWindow's second WaylandWindow shares the one
    // Wayland connection instead of opening a second (wasteful/wrong — one
    // process, one compositor connection).
    virtual void* secondaryWindowHandle() { return nullptr; }

    virtual void showWindow() = 0;

    virtual MonitorInfo primaryMonitor() const = 0;

    // How many pixels there are to an inch on the display this window is on,
    // or 0 when the platform will not say.
    //
    // The distinction from every other size in this header is that this one is
    // a MEASUREMENT rather than a preference. A compositor scale factor and a
    // UiScale both answer "how big should things look"; neither answers "how
    // big is a pixel", and a UI that wants a margin to be the same physical
    // size on a phone and on a monitor needs the second question.
    //
    // Zero is a real answer — a nested or headless compositor has no physical
    // output to report — so a caller must carry a fallback rather than treat
    // it as an error.
    virtual float displayDpi() const { return 0.0f; }

    // See SafeInsets. Defaulted rather than pure so the two desktop hosts and
    // the headless one need no implementation at all: a window they are given
    // is a window they own, and the honest answer is zero on every edge.
    // Re-read on every layout pass, never cached by the caller — a rotation or
    // a fold changes it without the app restarting.
    virtual SafeInsets safeInsets() const { return {}; }

    // Re-fits the window if it moved to a different monitor since the last
    // call. No-op on Linux (see class comment) — Wayland has no client-side
    // "which monitor am I on, reposition to fit" capability.
    virtual void adaptToCurrentMonitor() = 0;

    // Move the window to an edge of its monitor. No-op on Linux (see the class
    // comment) — a Wayland client cannot position itself.
    //
    // It used to take the APP's hotkey id and switch on it, which meant the
    // Win32 host held a table mapping one music player's Alt+F/J/C/U/G/H to
    // window geometry. An edge is what a window system deals in; which key
    // asks for it is the app's business.
    virtual void snapToEdge(SnapEdge edge) = 0;

    // Ask for Alt+<keyCode> to come back as AppView::onHotkey(id). The id is
    // the app's own, carried and never read — the same contract as timers and
    // app events.
    //
    // Windows makes these SYSTEM-WIDE (RegisterHotKey), so they fire with the
    // app in the background. Wayland has no cross-compositor equivalent and
    // checks the focused window's own key events instead: a deliberate,
    // documented narrowing rather than a silent drop. Android has no keyboard
    // to speak of and does nothing.
    //
    // Call it after Host::init() — Win32 needs the window to exist.
    virtual void registerHotkey(int, int) {}

    // Schedule a repaint: the next takeFrameRequest() answers true. Same as
    // requestFrame(); kept because every host and app already calls it.
    virtual void invalidate() = 0;

    // ── Frames are drawn on demand (see frame_scheduler.hh) ─────────────────
    //
    // The host never draws. It tells the app that something happened which the
    // screen may need to show, and the app's loop (which owns drawing) decides.
    // "Something happened" is: pointer, wheel, key or character input; a resize
    // or scale change; an expose; a timer tick; a postAppEvent(); the window
    // (re)appearing; and an explicit requestFrame()/invalidate().
    //
    // requestFrame() is safe from ANY thread and wakes a blocked pump(): it is
    // how a worker thread says "new data, please redraw" without inventing an
    // app event for it.
    void requestFrame() {
        frameRequested_.store(true, std::memory_order_release);
        wakeLoop();
    }

    // True once if anything above happened since the last call. Call it right
    // after pump() and feed the answer to FrameScheduler::requestFrame().
    bool takeFrameRequest() {
        return frameRequested_.exchange(false, std::memory_order_acq_rel);
    }

    // Pointer image over the main window. Called from hit-testing every time
    // the hovered element changes; both backends collapse a repeat of the
    // shape already showing, so callers need not track it themselves.
    virtual void setCursor(CursorShape shape) = 0;

    // Hold the display awake (fullscreen artwork, a long background job).
    // SetThreadExecutionState on Windows; a Wayland idle inhibitor on Linux,
    // which needs the compositor to expose zwp_idle_inhibit_manager_v1 — a
    // no-op where it doesn't, since nothing else can ask. Android sets
    // FLAG_KEEP_SCREEN_ON on the activity window.
    virtual void setKeepAwake(bool on) = 0;

    // Take every key for this window while it is focused, so the compositor's
    // own shortcuts (volume keys, workspace bindings) stop answering first.
    // Wayland: zwp_keyboard_shortcuts_inhibit_v1, which is all-or-nothing and
    // up to the compositor. Everywhere else the focused window already gets
    // its keys, so the default is a no-op rather than a pure virtual.
    virtual void setShortcutsGrab(bool on) { (void)on; }

    // Cross-thread wakeup: safe to call from any thread. The three integers
    // come back out of AppView::onAppEvent() unread, on the UI thread, inside
    // pump().
    virtual void postAppEvent(int id, intptr_t p1 = 0, intptr_t p2 = 0) = 0;

    virtual void startTimer(int id, int intervalMs) = 0;
    virtual void stopTimer(int id) = 0;

    // What the platform was launched WITH, if anything — Android reads it off
    // the activity's intent. Empty on both desktops, and empty is the honest
    // answer there rather than a stub: a desktop app is started by a user who
    // is about to tell it what to do.
    //
    // The host states the fact and stops. What it MEANS is the app's business,
    // decided in AppView::onHostReady(); this is the seam that replaced
    // AndroidHost calling the music player's own commitAddFolder().
    virtual std::string launchArgument() const { return {}; }

    // ── Services a platform offers, that an app cannot fake ─────────────────
    //
    // All defaulted rather than pure, and the defaults are honest refusals
    // rather than silent no-ops where a caller could tell the difference: a
    // host that has not implemented one must not make the app believe it did.
    // Each is here rather than in the app because only the platform can answer
    // it, and each passes the test this library applies to everything —
    // a drawing program would want every one of them.

    // Raise or dismiss the on-screen keyboard.
    //
    // `text`/`cursorByte` SEED the platform's own edit buffer, and that is the
    // whole subtlety: while an input method is composing, the platform owns the
    // field's contents (see AppView::onTextEditPortable), so it has to be told
    // what is already there or the first composed syllable replaces the text
    // the user typed before it.
    //
    // No-ops on a desktop, where a physical keyboard is always present and
    // there is nothing to raise. That is not a stub — it is the honest answer.
    virtual void showKeyboard(const std::string&, size_t) {}
    virtual void hideKeyboard() {}

    // Whether this host's pointer is a FINGER rather than a mouse.
    //
    // Asked because the two disagree about what a scroll delta means, and the
    // disagreement is not a bug to be normalised away. A wheel notch is an
    // abstract step whose traditional sense is "away from me scrolls up"; a
    // finger is direct manipulation, where the content is expected to follow
    // it. A host reports its own convention faithfully -- Android sends the
    // finger's own displacement, the desktops send +/-120 per notch -- and an
    // app that offers a "reverse scrolling" preference therefore needs TWO of
    // them, because one flag applied to both necessarily gets one wrong.
    //
    // A property of the host, not of the moment: a device with both a
    // touchscreen and a mouse would need this per event, and none of the three
    // hosts here is one. Stated as the honest narrowing rather than faked.
    virtual bool inputIsTouch() const { return false; }

    // How much of the bottom of OUR window the on-screen keyboard is currently
    // covering, in pixels. Zero when it is down, and always zero on a desktop.
    //
    // Deliberately NOT part of safeInsets(). A cutout is glass: permanent,
    // hardware, and the same on every frame. A keyboard is software, comes and
    // goes, and only ever eats the bottom edge. Folding the two together means
    // either a permanent dead strip once the keyboard has been up, or a cutout
    // that stops being avoided when it goes down — both were observed before
    // they were separated.
    virtual int keyboardInset() const { return 0; }

    // System clipboard, text only.
    //
    // getClipboardText() is synchronous and may block BRIEFLY: on Wayland a
    // paste is a real round trip to whichever client owns the selection. That
    // is acceptable because paste is user-triggered and rare; nothing on a
    // frame path may call it. Returns "" when the clipboard is empty, holds
    // something that is not text, or the host cannot do this yet.
    virtual void setClipboardText(const std::string&) {}
    virtual std::string getClipboardText() { return {}; }

    // Open `url` in whatever the user has chosen as their browser.
    // Fire-and-forget: nothing here can observe what the browser then does.
    // False means this host has no launcher at all, so the caller can offer
    // the URL as text to copy instead of appearing to have done nothing.
    virtual bool openUrl(const std::string&) { return false; }

    // Native directory picker. `cb` receives the chosen absolute path, or ""
    // if the user cancelled.
    //
    // A CALLBACK rather than a return value because the platforms genuinely
    // differ in kind and neither can be made to look like the other: a Win32
    // picker is a modal that returns when it closes, while Android's is a
    // separate activity whose answer arrives on a later trip through the pump.
    // Callers must therefore not assume `cb` runs before the current frame
    // ends — nor that it runs at all, since an unimplemented host never calls
    // it.
    virtual void pickDirectory(std::function<void(const std::string&)>) {}

    // One iteration of the platform's message/event pump. With haveWork false
    // it BLOCKS in the kernel (poll/epoll/GetMessage family, no timeout, no
    // spinning, no short sleeps) until the platform has something for the app:
    // an input event, a window event, a timer tick, a postAppEvent() or a
    // requestFrame(). With haveWork true it processes what is ready and returns
    // at once. Dispatches input into owner's on*() methods.
    //
    // Pass FrameScheduler::haveWork(): that is what makes an idle app idle.
    virtual void pump(bool haveWork) = 0;
    virtual bool quitRequested() const = 0;

    // Startup-failure fallback (Vulkan init failure, USB DAC not found).
    // Phase 7 replaces this with a real vk_canvas panel; until then this is
    // a native MessageBox on Windows, a stderr log line on Linux.
    virtual void showErrorMessage(const std::string& title, const std::string& msg) = 0;

    // Android-only: the JavaVM pointer from the activity, so consumers can make
    // JNI calls without owning the android_app* state. nullptr on desktops.
    virtual JavaVM* javaVm() const { return nullptr; }
    // Android-only: the ANativeActivity jobject, so consumers can make JNI
    // calls against the Activity class. nullptr on desktops.
    virtual void* activityObject() const { return nullptr; }
    // Android-only: the raw android_app* from native_app_glue, for legacy code
    // that still needs it (permissions, fullscreen, etc.). nullptr on desktops.
    virtual void* nativeApp() const { return nullptr; }

protected:
    // For hosts: note that a frame is wanted (no wake: the caller is already
    // running on the pump thread, or has just been woken).
    void markFrameWanted() { frameRequested_.store(true, std::memory_order_release); }
    // Wake a pump() blocked with no timeout. Thread-safe. This is the
    // FrameWaker seam's job (core/gpu/platform.hh): Wayland writes its eventfd,
    // Android its looper eventfd, Win32 posts a null message.
    virtual void wakeLoop() {}

private:
    std::atomic<bool> frameRequested_{true};   // the first frame is owed

public:
#ifdef _WIN32
    // Only exists on Windows: player_view.cc's TRACKMOUSEEVENT (mouse-leave
    // detection) needs a real HWND — vk_canvas has no portable equivalent.
    // Not part of the portable surface.
    virtual HWND nativeHandle() const = 0;
#endif
};

std::unique_ptr<Host> make_host();
