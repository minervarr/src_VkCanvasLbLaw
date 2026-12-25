#pragma once
// One Wayland connection: registry globals, outputs, seat input, event pump.
//
// The pump (dispatch()) is the MsgWaitForMultipleObjects equivalent: it
// sleeps on {display fd, waker eventfd, key-repeat timerfd} up to a timeout,
// then dispatches whatever arrived. Seat events are translated into the
// engine's InputSink (input.hh) — the counterpart of win32_translate_input —
// routed per focused wl_surface: hosts register a sink per surface they care
// about (set_sink); surfaces without a sink drop input (that is how a
// read-only mirror window ignores clicks). Key codes are mapped from xkb
// keysyms into the keys.hh space; key repeat is client-side on Wayland, so
// the pump re-emits the held key from a timerfd armed per wl_keyboard's
// repeat_info.

#include "input.hh"
#include "wayland_platform.hh"

#include <wayland-client.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct xdg_wm_base;   // generated xdg-shell-client-protocol.h (linked in .cc)

struct WaylandOutput {
    wl_output*  output = nullptr;
    uint32_t    name_id = 0;       // registry name, for hotplug removal
    int32_t     x = 0, y = 0;      // position in the compositor's layout
    int32_t     width = 0, height = 0;  // current mode, physical px
    int32_t     scale = 1;
    // The output's physical size in MILLIMETRES, as wl_output.geometry reports
    // it. Both were being received and discarded, which left nothing anywhere
    // in this engine that could answer "how big is a pixel" — so a margin could
    // only ever be authored in pixels and came out a different physical size on
    // every panel. Zero means the compositor did not say (it is entitled not
    // to: a headless or nested output has no physical size), and a caller must
    // treat that as unknown rather than as a very small screen.
    int32_t     phys_mm_w = 0, phys_mm_h = 0;
    std::string name;              // connector name, e.g. "HDMI-A-1" (v4+)
};

class WaylandDisplay {
public:
    WaylandDisplay();   // connect + bind globals; check valid() after
    ~WaylandDisplay();

    WaylandDisplay(const WaylandDisplay&) = delete;
    WaylandDisplay& operator=(const WaylandDisplay&) = delete;

    bool valid() const { return display_ && compositor_ && wm_base_; }

    wl_display*    display()    const { return display_; }
    wl_compositor* compositor() const { return compositor_; }
    xdg_wm_base*   wm_base()    const { return wm_base_; }

    // Outputs in bind order (Wayland has no "primary"; index 0 by convention).
    const std::vector<WaylandOutput>& outputs() const { return outputs_; }
    const WaylandOutput* find_output(wl_output* o) const;

    // Pixels per inch of the first output that reported a physical size, or 0
    // when none did. Derived from the mode and the millimetres rather than
    // from any compositor-side scale factor: the scale is a UI preference, and
    // this is a measurement.
    float primaryDpi() const;

    // Route input events from `surface` to `sink` (null unregisters).
    void set_sink(wl_surface* surface, InputSink* sink);

    // Cursor policy per surface. By default every surface gets the themed
    // arrow on pointer enter (Wayland requires the client to supply one, or
    // the pointer image is undefined over it). Register a surface here to
    // leave the pointer hidden over it instead — for a pure viewing surface
    // (fullscreen art, video) where the cursor is only clutter. Applied on
    // the next pointer enter, and immediately if the pointer is already
    // inside that surface.
    void set_cursor_hidden(wl_surface* surface, bool hidden);

    // Pointer images a surface can ask for. Deliberately tiny: the shapes a
    // UI actually needs to distinguish — "you can click this" and "you can
    // type here" — not a mirror of the full X cursor font. Nested rather than
    // file-scope so it cannot collide with a consumer's own cursor enum.
    enum class CursorShape { Arrow, Hand, Text };

    // Which themed pointer a surface shows. Orthogonal to set_cursor_hidden:
    // hidden wins while it is set, and the shape is what returns when it is
    // cleared. Applied on the next pointer enter, and immediately if the
    // pointer is already inside that surface — so a client may call this from
    // its own hover hit-testing, every frame if it likes (a repeat of the
    // shape already showing costs nothing).
    void set_cursor_shape(wl_surface* surface, CursorShape shape);

    // Hold the screen awake while `surface` is up (fullscreen artwork, video)
    // — Wayland's answer to SetThreadExecutionState(ES_DISPLAY_REQUIRED).
    // Needs the compositor to expose zwp_idle_inhibit_manager_v1; a no-op if
    // it doesn't, since there is no other portable way to ask. Idempotent:
    // inhibiting an already-inhibited surface does nothing.
    void set_idle_inhibited(wl_surface* surface, bool inhibited);

    // Ask the compositor to stop handling ITS shortcuts (volume keys, $mod
    // bindings) while `surface` has keyboard focus, delivering every key to
    // us instead — zwp_keyboard_shortcuts_inhibit_v1. All-or-nothing by
    // design of the protocol. The compositor decides (sway: `seat *
    // shortcuts_inhibitor`, bindsym --inhibited as the escape hatch); a no-op
    // where the manager is absent. Idempotent.
    void set_shortcuts_inhibited(wl_surface* surface, bool inhibited);

    // Put UTF-8 text on the system clipboard (the selection). Needs the
    // compositor to expose wl_data_device_manager and a recent input serial
    // (captured from key/pointer events); a no-op if either is missing. The
    // owning data source stays alive to answer paste requests until replaced
    // or cancelled, serviced by dispatch().
    void set_clipboard_text(const std::string& utf8);

    // Reads the current system clipboard as UTF-8 (empty string if there is
    // none, the compositor lacks the protocol, or nothing offers text).
    // Synchronous: writes to a pipe the offering client reads from, then
    // blocks on our end with a bounded poll() timeout — the same pattern
    // every desktop toolkit uses for paste (it's a short, user-triggered op).
    std::string get_clipboard_text();

    FrameWaker& waker() { return waker_; }

    // Pump: sleep up to timeout_ms for display events / waker / key repeat,
    // dispatch them. `extra_fd` (when >= 0) is included in the poll and left
    // readable for the caller to drain — the host does this with its own
    // timerfd, so a 60 Hz animation is not paced by the 250 ms display timeout.
    // Returns false when the connection died (compositor gone or protocol
    // error) — the host should quit.
    bool dispatch(int timeout_ms, int extra_fd = -1);

    void roundtrip();

private:
    // registry
    static void on_global(void* data, wl_registry* reg, uint32_t name,
                          const char* iface, uint32_t version);
    static void on_global_remove(void* data, wl_registry* reg, uint32_t name);

    void bind_seat(uint32_t name, uint32_t version);
    void update_seat_devices(uint32_t capabilities);

    InputSink* sink_for(wl_surface* surface) const;

    // seat handlers (members called from static listener thunks in the .cc)
    void pointer_enter(wl_surface* s, double x, double y);
    void pointer_leave(wl_surface* s);
    void pointer_motion(double x, double y);
    void pointer_button(uint32_t button, bool down);
    void pointer_axis(double value);   // vertical, wayland sign (positive=down)
    void keyboard_keymap(int32_t fd, uint32_t size);
    void keyboard_enter(wl_surface* s);
    void keyboard_leave(wl_surface* s);
    void keyboard_key(uint32_t key, bool down);
    void keyboard_modifiers(uint32_t depressed, uint32_t latched,
                            uint32_t locked, uint32_t group);
    void keyboard_repeat_info(int32_t rate, int32_t delay);

    void arm_repeat(uint32_t keycode);
    void disarm_repeat();
    void fire_repeat(uint64_t expirations);
    void emit_key(uint32_t xkb_keycode, bool down);

    // Creates data_device_ (and registers its listener) the first time both
    // data_device_manager_ and seat_ are available — shared by the copy path
    // (set_clipboard_text) and the eager registration done as soon as the
    // registry binds both globals, so the receiving half (data_offer/
    // selection events) is live even before the app ever copies anything.
    void ensure_data_device();

    wl_display*    display_    = nullptr;
    wl_registry*   registry_   = nullptr;
    wl_compositor* compositor_ = nullptr;
    xdg_wm_base*   wm_base_    = nullptr;

    wl_seat*     seat_     = nullptr;
    wl_pointer*  pointer_  = nullptr;
    wl_keyboard* keyboard_ = nullptr;

    // Clipboard (selection) via the core data-device protocol. The source
    // outlives set_clipboard_text() to answer paste requests; last_serial_ is
    // the most recent input-event serial (required by set_selection).
    wl_data_device_manager* data_device_manager_ = nullptr;
    wl_data_device*         data_device_         = nullptr;
    wl_data_source*         selection_source_    = nullptr;
    std::string             selection_text_;
    uint32_t                last_serial_ = 0;

    // Receiving half (paste): `pending_offer_` is the offer currently being
    // announced (mime types trickling in via its own listener) until a
    // `selection` event promotes it — or drops it — to `selection_offer_`,
    // the offer that actually answers get_clipboard_text().
    wl_data_offer* pending_offer_          = nullptr;
    bool           pending_offer_is_text_  = false;
    wl_data_offer* selection_offer_        = nullptr;
    bool           selection_offer_is_text_ = false;

    std::vector<WaylandOutput> outputs_;

    std::unordered_map<wl_surface*, InputSink*> sinks_;
    std::unordered_set<wl_surface*> cursor_hidden_;   // see set_cursor_hidden
    // Per-surface pointer image; absent = Arrow. See set_cursor_shape.
    std::unordered_map<wl_surface*, CursorShape> cursor_shape_;
    CursorShape shape_for(wl_surface* surface) const;

    // Idle inhibitors, one per inhibited surface (the protocol has no
    // "inhibit everything" request — each is scoped to a surface, and is
    // released by destroying the object). Opaque here: the real
    // zwp_idle_inhibit* types only exist in the .cc, like xdg_wm_base.
    struct zwp_idle_inhibit_manager_v1* idle_inhibit_manager_ = nullptr;
    std::unordered_map<wl_surface*, struct zwp_idle_inhibitor_v1*> idle_inhibitors_;
    // Same shape for keyboard-shortcut inhibitors (one per surface).
    struct zwp_keyboard_shortcuts_inhibit_manager_v1* shortcuts_manager_ = nullptr;
    std::unordered_map<wl_surface*, struct zwp_keyboard_shortcuts_inhibitor_v1*> shortcuts_inhibitors_;
    wl_surface* pointer_focus_  = nullptr;
    wl_surface* keyboard_focus_ = nullptr;
    double      pointer_x_ = 0.0, pointer_y_ = 0.0;

    // xkbcommon state (opaque pointers; real types only in the .cc)
    struct xkb_context* xkb_context_ = nullptr;
    struct xkb_keymap*  xkb_keymap_  = nullptr;
    struct xkb_state*   xkb_state_   = nullptr;

    // client-side key repeat
    int      repeat_timer_fd_ = -1;
    int32_t  repeat_rate_     = 25;   // chars/sec; wl_keyboard.repeat_info
    int32_t  repeat_delay_    = 400;  // ms
    uint32_t repeat_keycode_  = 0;    // xkb keycode currently repeating (0 = none)

    EventFdFrameWaker waker_;

    friend struct WaylandListeners;   // the .cc's static listener thunks
};
