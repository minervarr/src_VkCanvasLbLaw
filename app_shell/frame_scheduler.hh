#pragma once
#include <cstdint>

// ── When does a frame get drawn? ─────────────────────────────────────────────
//
// The default answer is: only when something asked for one. A static screen
// draws nothing, and the process sleeps in the kernel (Host::pump() blocks with
// no timeout) until input, a window event, a timer, a cross-thread post or an
// explicit request wakes it. That is the whole contract; this class is the pure
// bookkeeping of it, with no clock, no Vulkan and no platform header, so the
// rules are unit-tested rather than inferred from a GPU graph.
//
// An app's loop (one page, the shape every host expects):
//
//   FrameScheduler frames;                    // on demand; setContinuous() to opt out
//   while (!host_->quitRequested()) {
//       host_->pump(frames.haveWork());       // blocks while there is nothing to do
//       if (host_->takeFrameRequest()) frames.requestFrame();
//       if (frames.takeFrame()) {
//           bool animating = drawFrame();     // true = something is still moving
//           frames.endFrame(animating, renderer.takeTextAtlasBaked());
//       }
//   }
//
// What is NOT here, on purpose: no timers and no frame pacing. An animation
// asks for its next frame while it draws (endFrame(true)); the swapchain's
// vsync paces that. Continuous mode is the explicit opt-in for the rare app
// that really redraws every iteration (a game, a live video preview); it is
// never implied, and "to animate static content" is never a reason for it.
class FrameScheduler {
public:
    // Opt in to drawing on every iteration of the loop. Off by default.
    void setContinuous(bool on) { continuous_ = on; }
    bool continuous() const { return continuous_; }

    // Something changed that the screen must show: input, a resize, new data
    // from another thread, an app timer. Idempotent until the frame is taken.
    void requestFrame() { pending_ = true; }

    // The same effect, spelled for the one caller that matters: a frame that
    // is mid-animation asks for the next one (requestAnimationFrame
    // semantics). Nothing repeats by itself; the animation must ask each time.
    void requestAnimationFrame() { pending_ = true; }

    // The renderer baked glyphs while drawing (Renderer::takeTextAtlasBaked()).
    // The frame that triggered it was laid out before the cells existed, so
    // exactly one more frame shows them. Several bakes still mean one frame.
    void noteTextAtlasBaked() { pending_ = true; }

    // Pass to Host::pump(): true means do not block, a frame is waiting.
    bool haveWork() const { return continuous_ || pending_; }

    // Call once per loop iteration after pump(). True means draw now; the
    // request is consumed, so asking again without a new request says false.
    bool takeFrame() {
        if (!continuous_ && !pending_) return false;
        pending_ = false;
        ++framesTaken_;
        return true;
    }

    // Call after drawing. `animating` schedules the next frame; `atlasBaked`
    // schedules the one extra frame a text bake needs.
    void endFrame(bool animating, bool atlasBaked = false) {
        if (animating) requestAnimationFrame();
        if (atlasBaked) noteTextAtlasBaked();
    }

    // Frames handed out so far. The idle measurement reads this: an idle
    // screen must not move it.
    uint64_t framesTaken() const { return framesTaken_; }

private:
    bool     continuous_  = false;
    bool     pending_     = true;   // the first frame is always owed
    uint64_t framesTaken_ = 0;
};
