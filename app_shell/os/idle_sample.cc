// Dev sample for the on-demand frame contract (Wayland). One window, one panel
// and a button; a click runs a 1.5 s slide animation. Nothing else ever moves,
// so an idle window must draw ZERO frames. This is what docs/PERFORMANCE.md's
// "Render on demand" numbers were measured with.
//
//   idle_sample [--seconds N] [--continuous] [--always]
//
//   --seconds N   exit after N seconds and print the frame count
//   --continuous  opt in to drawing every loop iteration (FrameScheduler)
//   --animate     the slide animation loops forever (frames paced by FIFO present)
//   --always      the pre-P1.5c demo loop: pump(true) + draw, no scheduling
//                 (only for before/after measurement)
//
// Built with -DIDLE_SAMPLE_LEGACY it uses only the pre-P1.5c API (a plain dirty
// flag), which is how the "before" numbers were taken from the old tree.
//
// It prints "frames=<n>" every second so a log shows the idle rate.
#include "app_main.hh"
#include "app_view.hh"
#include "canvas.hh"
#ifndef IDLE_SAMPLE_LEGACY
#include "frame_scheduler.hh"
#endif
#include "host.hh"
#include "platform.hh"
#include "renderer.hh"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <memory>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

class IdleSample : public AppView {
public:
    int run(int seconds, bool continuous, bool always, bool animate) {
        if (animate) { animating_ = true; animStart_ = Clock::now(); loop_ = true; }
        host_ = make_host();
        WindowOptions wo; wo.width = 640; wo.height = 360; wo.fullscreen = false;
        host_->setWindowOptions(wo);
        if (!host_ || !host_->init(this)) return 1;
        renderer_ = std::make_unique<Renderer>(host_->surfaceProvider(), host_->assetReader());
#ifndef IDLE_SAMPLE_LEGACY
        frames_.setContinuous(continuous);
#else
        (void)continuous;
#endif
        if (seconds > 0) host_->startTimer(1, seconds * 1000);   // wakes a sleeping pump

        const auto start = Clock::now();
        auto lastReport = start;
        uint64_t drawn = 0, lastDrawn = 0;
        while (!host_->quitRequested() && !quit_) {
#ifndef IDLE_SAMPLE_LEGACY
            const bool haveWork = always ? true : frames_.haveWork();
#else
            const bool haveWork = always ? true : dirty_;
#endif
            host_->pump(haveWork);
            if (host_->quitRequested()) break;
            if (timedOut_) break;
#ifndef IDLE_SAMPLE_LEGACY
            if (host_->takeFrameRequest()) frames_.requestFrame();
            const bool doDraw = always || frames_.takeFrame();
#else
            const bool doDraw = always || dirty_;
            dirty_ = false;
#endif
            if (doDraw) {
                const bool animating = draw();
                ++drawn;
#ifndef IDLE_SAMPLE_LEGACY
                if (!always) frames_.endFrame(animating, renderer_->takeTextAtlasBaked());
#else
                dirty_ = animating;
#endif
            }
            const auto now = Clock::now();
            if (now - lastReport >= std::chrono::seconds(1)) {
                std::printf("frames=%llu (+%llu)\n", (unsigned long long)drawn,
                            (unsigned long long)(drawn - lastDrawn));
                std::fflush(stdout);
                lastDrawn = drawn; lastReport = now;
            }
        }
        std::printf("total frames=%llu\n", (unsigned long long)drawn);
        shutdown();
        renderer_.reset();
        return 0;
    }

    void onHostResized() override {
        if (renderer_) renderer_->notifyResized();
#ifdef IDLE_SAMPLE_LEGACY
        dirty_ = true;
#endif
    }
    void shutdown() override { quit_ = true; }

    void onMouseMove(int x, int y) override {
        mx_ = x; my_ = y;
#ifdef IDLE_SAMPLE_LEGACY
        dirty_ = true;
#endif
    }
    void onLButtonDown(int x, int y) override {
        if (x >= btnX() && x <= btnX() + btnW() && y >= btnY() && y <= btnY() + btnH()) {
            animStart_ = Clock::now();
            animating_ = true;
#ifdef IDLE_SAMPLE_LEGACY
            dirty_ = true;
#endif
        }
    }
    void onTimer(int) override { timedOut_ = true; }

private:
    float btnX() const { return 40; }
    float btnY() const { return 280; }
    float btnW() const { return 160; }
    float btnH() const { return 50; }

    // Returns true while the slide animation is still running.
    bool draw() {
        curves_.clear(); shapes_.clear();
        Canvas c(curves_, renderer_->width(), renderer_->height(), 0, 0, 0, 0);
        c.useShapes(&shapes_);
        c.rect(20, 20, c.w() - 40, c.h() - 40, Color{0.12f, 0.13f, 0.16f, 1}, 12);
        float t = 0;
        if (animating_) {
            const float s = std::chrono::duration<float>(Clock::now() - animStart_).count() / 1.5f;
            if (s >= 1.0f) { if (loop_) animStart_ = Clock::now(); else animating_ = false; } else t = s;
        }
        c.rect(40 + t * (c.w() - 140), 60, 60, 60, Color{0.2f, 0.6f, 0.9f, 1}, 8);
        c.rect(btnX(), btnY(), btnW(), btnH(), Color{0.3f, 0.3f, 0.36f, 1}, 8);
        renderer_->draw(curves_, 0, {}, {}, {}, shapes_);
        return animating_;
    }

    std::unique_ptr<Host>     host_;
    std::unique_ptr<Renderer> renderer_;
#ifndef IDLE_SAMPLE_LEGACY
    FrameScheduler            frames_;
#endif
    std::vector<float>        curves_, shapes_;
    Clock::time_point         animStart_;
    bool loop_ = false, animating_ = false, quit_ = false, timedOut_ = false;
#ifdef IDLE_SAMPLE_LEGACY
    bool dirty_ = true;
#endif
    int  mx_ = 0, my_ = 0;
};

} // namespace

int app_shell_main(int argc, char** argv) {
    int seconds = 0; bool continuous = false, always = false, animate = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--continuous")) continuous = true;
        else if (!std::strcmp(argv[i], "--always")) always = true;
        else if (!std::strcmp(argv[i], "--animate")) animate = true;
    }
    IdleSample app;
    return app.run(seconds, continuous, always, animate);
}
