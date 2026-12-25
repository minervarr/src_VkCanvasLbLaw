#include "wayland_display.hh"

#include "keys.hh"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {


// Cursor: Wayland clients must provide their own pointer image on enter or
// the cursor is undefined over their surfaces. libwayland-cursor (part of
// the wayland package — a theme loader, not a toolkit) + wl_shm cover it.
struct CursorState {
    wl_shm*          shm           = nullptr;
    wl_cursor_theme* theme         = nullptr;
    wl_cursor*       arrow         = nullptr;
    wl_surface*      surface       = nullptr;
    uint32_t         enter_serial  = 0;
    bool             load_attempted = false;
    // Shapes beyond the arrow, resolved lazily from the same theme. Cursor
    // names are not standardised across themes — X11's legacy names
    // ("hand2", "xterm") and the freedesktop/CSS names ("pointer", "text")
    // both appear in the wild, so each shape carries a candidate list and
    // takes the first the theme actually has.
    wl_cursor*       hand          = nullptr;
    wl_cursor*       text          = nullptr;
    bool             hand_attempted = false;
    bool             text_attempted = false;
};
CursorState g_cursor;   // one seat/pointer per process is all we support

// First of `names` the loaded theme knows, or null.
wl_cursor* lookup_cursor(const char* const* names, int count)
{
    if (!g_cursor.theme) return nullptr;
    for (int i = 0; i < count; ++i)
        if (wl_cursor* c = wl_cursor_theme_get_cursor(g_cursor.theme, names[i]))
            return c;
    return nullptr;
}

// The theme cursor for `shape`, falling back to the arrow whenever a theme
// lacks the name — a missing shape must never leave the pointer undefined.
wl_cursor* cursor_for(WaylandDisplay::CursorShape shape)
{
    switch (shape) {
    case WaylandDisplay::CursorShape::Hand:
        if (!g_cursor.hand_attempted) {
            g_cursor.hand_attempted = true;
            static const char* kNames[] = { "pointer", "hand2", "hand1", "pointing_hand" };
            g_cursor.hand = lookup_cursor(kNames, 4);
        }
        return g_cursor.hand ? g_cursor.hand : g_cursor.arrow;
    case WaylandDisplay::CursorShape::Text:
        if (!g_cursor.text_attempted) {
            g_cursor.text_attempted = true;
            static const char* kNames[] = { "text", "xterm", "ibeam" };
            g_cursor.text = lookup_cursor(kNames, 3);
        }
        return g_cursor.text ? g_cursor.text : g_cursor.arrow;
    case WaylandDisplay::CursorShape::Arrow:
    default:
        return g_cursor.arrow;
    }
}

void show_cursor(wl_compositor* compositor, wl_pointer* pointer,
                 WaylandDisplay::CursorShape shape)
{
    if (!g_cursor.load_attempted) {
        g_cursor.load_attempted = true;
        if (g_cursor.shm) {
            const char* size_env = std::getenv("XCURSOR_SIZE");
            int size = size_env ? std::atoi(size_env) : 0;
            if (size <= 0) size = 24;
            g_cursor.theme = wl_cursor_theme_load(std::getenv("XCURSOR_THEME"),
                                                  size, g_cursor.shm);
            if (g_cursor.theme) {
                g_cursor.arrow = wl_cursor_theme_get_cursor(g_cursor.theme, "default");
                if (!g_cursor.arrow)
                    g_cursor.arrow = wl_cursor_theme_get_cursor(g_cursor.theme, "left_ptr");
            }
            if (g_cursor.arrow && !g_cursor.surface)
                g_cursor.surface = wl_compositor_create_surface(compositor);
        }
    }
    wl_cursor* cur = cursor_for(shape);
    if (!cur || !g_cursor.surface || cur->image_count == 0)
        return;
    wl_cursor_image* img = cur->images[0];
    wl_buffer* buf = wl_cursor_image_get_buffer(img);
    if (!buf) return;
    wl_pointer_set_cursor(pointer, g_cursor.enter_serial, g_cursor.surface,
                          static_cast<int32_t>(img->hotspot_x),
                          static_cast<int32_t>(img->hotspot_y));
    wl_surface_attach(g_cursor.surface, buf, 0, 0);
    wl_surface_damage(g_cursor.surface, 0, 0,
                      static_cast<int32_t>(img->width),
                      static_cast<int32_t>(img->height));
    wl_surface_commit(g_cursor.surface);
}

// The inverse: a null cursor surface is Wayland's only "no pointer image"
// state (there is no separate hide request) — the counterpart of Win32's
// SetCursor(nullptr). Costs no theme load, so it works even if show_cursor's
// wl_shm/theme lookup never succeeded.
void hide_cursor(wl_pointer* pointer)
{
    wl_pointer_set_cursor(pointer, g_cursor.enter_serial, nullptr, 0, 0);
}

}  // namespace

namespace {
// Forward-declared: defined further down alongside the other listener
// tables, but WaylandListeners' inline data_device_data_offer body (below)
// needs the name visible already — an unrelated file-scope name isn't part
// of the class's "complete-class" lookup the way a later class member is.
extern const wl_data_offer_listener kDataOfferListener;
}  // namespace

// ── static listener thunks ──────────────────────────────────────────────────

struct WaylandListeners {
    // wl_pointer
    static void pointer_enter(void* data, wl_pointer* p, uint32_t serial,
                              wl_surface* s, wl_fixed_t x, wl_fixed_t y) {
        auto* d = static_cast<WaylandDisplay*>(data);
        g_cursor.enter_serial = serial;
        if (d->cursor_hidden_.count(s)) hide_cursor(p);
        else                            show_cursor(d->compositor_, p, d->shape_for(s));
        d->pointer_enter(s, wl_fixed_to_double(x), wl_fixed_to_double(y));
    }
    static void pointer_leave(void* data, wl_pointer*, uint32_t, wl_surface* s) {
        static_cast<WaylandDisplay*>(data)->pointer_leave(s);
    }
    static void pointer_motion(void* data, wl_pointer*, uint32_t,
                               wl_fixed_t x, wl_fixed_t y) {
        static_cast<WaylandDisplay*>(data)->pointer_motion(
            wl_fixed_to_double(x), wl_fixed_to_double(y));
    }
    static void pointer_button(void* data, wl_pointer*, uint32_t serial, uint32_t,
                               uint32_t button, uint32_t state) {
        auto* d = static_cast<WaylandDisplay*>(data);
        d->last_serial_ = serial;   // freshest serial for a click-driven copy
        d->pointer_button(button, state == WL_POINTER_BUTTON_STATE_PRESSED);
    }
    static void pointer_axis(void* data, wl_pointer*, uint32_t,
                             uint32_t axis, wl_fixed_t value) {
        if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
            static_cast<WaylandDisplay*>(data)->pointer_axis(
                wl_fixed_to_double(value));
    }
    static void pointer_frame(void*, wl_pointer*) {}
    static void pointer_axis_source(void*, wl_pointer*, uint32_t) {}
    static void pointer_axis_stop(void*, wl_pointer*, uint32_t, uint32_t) {}
    static void pointer_axis_discrete(void*, wl_pointer*, uint32_t, int32_t) {}

    // wl_keyboard
    static void keyboard_keymap(void* data, wl_keyboard*, uint32_t format,
                                int32_t fd, uint32_t size) {
        if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1)
            static_cast<WaylandDisplay*>(data)->keyboard_keymap(fd, size);
        else
            close(fd);
    }
    static void keyboard_enter(void* data, wl_keyboard*, uint32_t serial,
                               wl_surface* s, wl_array*) {
        auto* d = static_cast<WaylandDisplay*>(data);
        d->last_serial_ = serial;
        d->keyboard_enter(s);
    }
    static void keyboard_leave(void* data, wl_keyboard*, uint32_t, wl_surface* s) {
        static_cast<WaylandDisplay*>(data)->keyboard_leave(s);
    }
    static void keyboard_key(void* data, wl_keyboard*, uint32_t serial, uint32_t,
                             uint32_t key, uint32_t state) {
        auto* d = static_cast<WaylandDisplay*>(data);
        d->last_serial_ = serial;
        d->keyboard_key(key, state == WL_KEYBOARD_KEY_STATE_PRESSED);
    }
    static void keyboard_modifiers(void* data, wl_keyboard*, uint32_t,
                                   uint32_t depressed, uint32_t latched,
                                   uint32_t locked, uint32_t group) {
        static_cast<WaylandDisplay*>(data)->keyboard_modifiers(
            depressed, latched, locked, group);
    }
    static void keyboard_repeat_info(void* data, wl_keyboard*,
                                     int32_t rate, int32_t delay) {
        static_cast<WaylandDisplay*>(data)->keyboard_repeat_info(rate, delay);
    }

    // wl_seat
    static void seat_capabilities(void* data, wl_seat*, uint32_t caps) {
        static_cast<WaylandDisplay*>(data)->update_seat_devices(caps);
    }
    static void seat_name(void*, wl_seat*, const char*) {}

    // wl_output
    static void output_geometry(void* data, wl_output* o, int32_t x, int32_t y,
                                int32_t phys_w_mm, int32_t phys_h_mm, int32_t,
                                const char*, const char*, int32_t) {
        auto* d = static_cast<WaylandDisplay*>(data);
        for (auto& out : d->outputs_)
            if (out.output == o) {
                out.x = x; out.y = y;
                out.phys_mm_w = phys_w_mm;
                out.phys_mm_h = phys_h_mm;
            }
    }
    static void output_mode(void* data, wl_output* o, uint32_t flags,
                            int32_t w, int32_t h, int32_t) {
        if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
        auto* d = static_cast<WaylandDisplay*>(data);
        for (auto& out : d->outputs_)
            if (out.output == o) { out.width = w; out.height = h; }
    }
    static void output_done(void*, wl_output*) {}
    static void output_scale(void* data, wl_output* o, int32_t factor) {
        auto* d = static_cast<WaylandDisplay*>(data);
        for (auto& out : d->outputs_)
            if (out.output == o) out.scale = factor;
    }
    static void output_name(void* data, wl_output* o, const char* name) {
        auto* d = static_cast<WaylandDisplay*>(data);
        for (auto& out : d->outputs_)
            if (out.output == o) out.name = name;
    }
    static void output_description(void*, wl_output*, const char*) {}

    // xdg_wm_base
    static void wm_base_ping(void*, xdg_wm_base* wm, uint32_t serial) {
        xdg_wm_base_pong(wm, serial);
    }

    // wl_registry (thunks so the private statics stay private)
    static void registry_global(void* data, wl_registry* reg, uint32_t name,
                                const char* iface, uint32_t version) {
        WaylandDisplay::on_global(data, reg, name, iface, version);
    }
    static void registry_global_remove(void* data, wl_registry* reg, uint32_t name) {
        WaylandDisplay::on_global_remove(data, reg, name);
    }

    // wl_data_source (clipboard selection we own)
    static void data_source_target(void*, wl_data_source*, const char*) {}
    static void data_source_send(void* data, wl_data_source*,
                                 const char* /*mime*/, int32_t fd) {
        // Another client is pasting: stream the selection text to its fd.
        // SIGPIPE is ignored (see set_clipboard_text), so a reader that
        // closes early surfaces as a write error, not a signal.
        const std::string& s = static_cast<WaylandDisplay*>(data)->selection_text_;
        size_t off = 0;
        while (off < s.size()) {
            ssize_t n = write(fd, s.data() + off, s.size() - off);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
        close(fd);
    }
    static void data_source_cancelled(void* data, wl_data_source* src) {
        // Selection replaced by another client (or by us): drop our source.
        auto* d = static_cast<WaylandDisplay*>(data);
        if (d->selection_source_ == src) d->selection_source_ = nullptr;
        wl_data_source_destroy(src);
    }
    static void data_source_dnd_drop_performed(void*, wl_data_source*) {}
    static void data_source_dnd_finished(void*, wl_data_source*) {}
    static void data_source_action(void*, wl_data_source*, uint32_t) {}

    // wl_data_offer (an announced clipboard/DnD content — we only care about
    // the clipboard/selection use, never drag-and-drop)
    static void data_offer_offer(void* data, wl_data_offer* offer, const char* mime) {
        auto* d = static_cast<WaylandDisplay*>(data);
        if (d->pending_offer_ == offer &&
            (std::strcmp(mime, "text/plain;charset=utf-8") == 0 ||
             std::strcmp(mime, "text/plain") == 0))
            d->pending_offer_is_text_ = true;
    }
    static void data_offer_source_actions(void*, wl_data_offer*, uint32_t) {}
    static void data_offer_action(void*, wl_data_offer*, uint32_t) {}

    // wl_data_device (the receiving half of the selection protocol)
    static void data_device_data_offer(void* data, wl_data_device*, wl_data_offer* offer) {
        auto* d = static_cast<WaylandDisplay*>(data);
        d->pending_offer_ = offer;
        d->pending_offer_is_text_ = false;
        wl_data_offer_add_listener(offer, &kDataOfferListener, d);
    }
    static void data_device_selection(void* data, wl_data_device*, wl_data_offer* offer) {
        auto* d = static_cast<WaylandDisplay*>(data);
        if (d->selection_offer_ && d->selection_offer_ != offer)
            wl_data_offer_destroy(d->selection_offer_);
        if (offer == d->pending_offer_) {
            d->selection_offer_ = offer;
            d->selection_offer_is_text_ = d->pending_offer_is_text_;
        } else {
            // Not the offer we were just tracking (shouldn't normally
            // happen) — still adopt it, just without known mime types.
            d->selection_offer_ = offer;
            d->selection_offer_is_text_ = false;
        }
        d->pending_offer_ = nullptr;
        d->pending_offer_is_text_ = false;
    }
    static void data_device_enter(void*, wl_data_device*, uint32_t, wl_surface*,
                                  wl_fixed_t, wl_fixed_t, wl_data_offer*) {}
    static void data_device_leave(void*, wl_data_device*) {}
    static void data_device_motion(void*, wl_data_device*, uint32_t,
                                   wl_fixed_t, wl_fixed_t) {}
    static void data_device_drop(void*, wl_data_device*) {}
};

namespace {

const wl_pointer_listener kPointerListener = {
    WaylandListeners::pointer_enter,
    WaylandListeners::pointer_leave,
    WaylandListeners::pointer_motion,
    WaylandListeners::pointer_button,
    WaylandListeners::pointer_axis,
    WaylandListeners::pointer_frame,
    WaylandListeners::pointer_axis_source,
    WaylandListeners::pointer_axis_stop,
    WaylandListeners::pointer_axis_discrete,
};

const wl_keyboard_listener kKeyboardListener = {
    WaylandListeners::keyboard_keymap,
    WaylandListeners::keyboard_enter,
    WaylandListeners::keyboard_leave,
    WaylandListeners::keyboard_key,
    WaylandListeners::keyboard_modifiers,
    WaylandListeners::keyboard_repeat_info,
};

const wl_seat_listener kSeatListener = {
    WaylandListeners::seat_capabilities,
    WaylandListeners::seat_name,
};

const wl_output_listener kOutputListener = {
    WaylandListeners::output_geometry,
    WaylandListeners::output_mode,
    WaylandListeners::output_done,
    WaylandListeners::output_scale,
    WaylandListeners::output_name,
    WaylandListeners::output_description,
};

const xdg_wm_base_listener kWmBaseListener = {
    WaylandListeners::wm_base_ping,
};

const wl_data_source_listener kDataSourceListener = {
    WaylandListeners::data_source_target,
    WaylandListeners::data_source_send,
    WaylandListeners::data_source_cancelled,
    WaylandListeners::data_source_dnd_drop_performed,
    WaylandListeners::data_source_dnd_finished,
    WaylandListeners::data_source_action,
};

const wl_data_offer_listener kDataOfferListener = {
    WaylandListeners::data_offer_offer,
    WaylandListeners::data_offer_source_actions,
    WaylandListeners::data_offer_action,
};

const wl_data_device_listener kDataDeviceListener = {
    WaylandListeners::data_device_data_offer,
    WaylandListeners::data_device_enter,
    WaylandListeners::data_device_leave,
    WaylandListeners::data_device_motion,
    WaylandListeners::data_device_drop,
    WaylandListeners::data_device_selection,
};

const wl_registry_listener kRegistryListener = {
    WaylandListeners::registry_global,
    WaylandListeners::registry_global_remove,
};

template <typename T>
T* bind(wl_registry* reg, uint32_t name, const wl_interface* iface,
        uint32_t version) {
    return static_cast<T*>(wl_registry_bind(reg, name, iface, version));
}

uint32_t min_u32(uint32_t a, uint32_t b) { return a < b ? a : b; }

}  // namespace

// ── registry ────────────────────────────────────────────────────────────────

void WaylandDisplay::on_global(void* data, wl_registry* reg, uint32_t name,
                               const char* iface, uint32_t version)
{
    auto* d = static_cast<WaylandDisplay*>(data);
    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
        d->compositor_ = bind<wl_compositor>(reg, name, &wl_compositor_interface,
                                             min_u32(version, 4));
    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
        d->wm_base_ = bind<xdg_wm_base>(reg, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(d->wm_base_, &kWmBaseListener, d);
    } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
        if (!d->seat_) d->bind_seat(name, version);
    } else if (std::strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        d->data_device_manager_ = bind<wl_data_device_manager>(
            reg, name, &wl_data_device_manager_interface, min_u32(version, 3));
        d->ensure_data_device();
    } else if (std::strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0) {
        d->idle_inhibit_manager_ = bind<zwp_idle_inhibit_manager_v1>(
            reg, name, &zwp_idle_inhibit_manager_v1_interface, 1);
    } else if (std::strcmp(iface, zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) == 0) {
        d->shortcuts_manager_ = bind<zwp_keyboard_shortcuts_inhibit_manager_v1>(
            reg, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
        g_cursor.shm = bind<wl_shm>(reg, name, &wl_shm_interface, 1);
    } else if (std::strcmp(iface, wl_output_interface.name) == 0) {
        WaylandOutput out;
        out.name_id = name;
        out.output  = bind<wl_output>(reg, name, &wl_output_interface,
                                      min_u32(version, 4));
        d->outputs_.push_back(out);
        wl_output_add_listener(d->outputs_.back().output, &kOutputListener, d);
    }
}

void WaylandDisplay::on_global_remove(void* data, wl_registry*, uint32_t name)
{
    auto* d = static_cast<WaylandDisplay*>(data);
    for (size_t i = 0; i < d->outputs_.size(); ++i) {
        if (d->outputs_[i].name_id == name) {
            wl_output_destroy(d->outputs_[i].output);
            d->outputs_.erase(d->outputs_.begin() + i);
            return;
        }
    }
}

void WaylandDisplay::bind_seat(uint32_t name, uint32_t version)
{
    // v5: complete pointer event set (frame/axis_*); v4 minimum gives
    // keyboard repeat_info. Older compositors still work — the listener
    // entries for events they never send just sit unused.
    seat_ = bind<wl_seat>(registry_, name, &wl_seat_interface,
                          min_u32(version, 5));
    wl_seat_add_listener(seat_, &kSeatListener, this);
    ensure_data_device();
}

void WaylandDisplay::update_seat_devices(uint32_t capabilities)
{
    bool want_pointer  = capabilities & WL_SEAT_CAPABILITY_POINTER;
    bool want_keyboard = capabilities & WL_SEAT_CAPABILITY_KEYBOARD;

    if (want_pointer && !pointer_) {
        pointer_ = wl_seat_get_pointer(seat_);
        wl_pointer_add_listener(pointer_, &kPointerListener, this);
    } else if (!want_pointer && pointer_) {
        wl_pointer_destroy(pointer_);
        pointer_ = nullptr;
    }

    if (want_keyboard && !keyboard_) {
        keyboard_ = wl_seat_get_keyboard(seat_);
        wl_keyboard_add_listener(keyboard_, &kKeyboardListener, this);
    } else if (!want_keyboard && keyboard_) {
        disarm_repeat();
        wl_keyboard_destroy(keyboard_);
        keyboard_ = nullptr;
    }
}

// ── lifecycle ───────────────────────────────────────────────────────────────

WaylandDisplay::WaylandDisplay()
{
    display_ = wl_display_connect(nullptr);
    if (!display_) {
        std::fprintf(stderr, "[wayland] no compositor (WAYLAND_DISPLAY unset?)\n");
        return;
    }
    registry_ = wl_display_get_registry(display_);
    wl_registry_add_listener(registry_, &kRegistryListener, this);
    // Two roundtrips: one to learn the globals, one so their own initial
    // events (output modes, seat capabilities, keymap) arrive too.
    wl_display_roundtrip(display_);
    wl_display_roundtrip(display_);

    if (!compositor_ || !wm_base_)
        std::fprintf(stderr, "[wayland] compositor lacks wl_compositor/xdg_wm_base\n");

    repeat_timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);

    xkb_context_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
}

WaylandDisplay::~WaylandDisplay()
{
    disarm_repeat();
    if (repeat_timer_fd_ >= 0) close(repeat_timer_fd_);
    if (xkb_state_)   xkb_state_unref(xkb_state_);
    if (xkb_keymap_)  xkb_keymap_unref(xkb_keymap_);
    if (xkb_context_) xkb_context_unref(xkb_context_);
    if (g_cursor.surface) { wl_surface_destroy(g_cursor.surface); g_cursor.surface = nullptr; }
    if (g_cursor.theme)   { wl_cursor_theme_destroy(g_cursor.theme); g_cursor.theme = nullptr; }
    g_cursor = CursorState{};
    if (selection_source_)     wl_data_source_destroy(selection_source_);
    if (selection_offer_)      wl_data_offer_destroy(selection_offer_);
    if (pending_offer_ && pending_offer_ != selection_offer_)
        wl_data_offer_destroy(pending_offer_);
    if (data_device_)          wl_data_device_destroy(data_device_);
    if (data_device_manager_)  wl_data_device_manager_destroy(data_device_manager_);
    // Inhibitors before their manager — each is a child object of it.
    for (auto& [surface, inh] : idle_inhibitors_) zwp_idle_inhibitor_v1_destroy(inh);
    idle_inhibitors_.clear();
    if (idle_inhibit_manager_) zwp_idle_inhibit_manager_v1_destroy(idle_inhibit_manager_);
    for (auto& [surface, inh] : shortcuts_inhibitors_)
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(inh);
    shortcuts_inhibitors_.clear();
    if (shortcuts_manager_)
        zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(shortcuts_manager_);
    if (pointer_)  wl_pointer_destroy(pointer_);
    if (keyboard_) wl_keyboard_destroy(keyboard_);
    if (seat_)     wl_seat_destroy(seat_);
    for (auto& out : outputs_) wl_output_destroy(out.output);
    if (wm_base_)    xdg_wm_base_destroy(wm_base_);
    if (compositor_) wl_compositor_destroy(compositor_);
    if (registry_)   wl_registry_destroy(registry_);
    if (display_)    wl_display_disconnect(display_);
}

const WaylandOutput* WaylandDisplay::find_output(wl_output* o) const
{
    for (const auto& out : outputs_)
        if (out.output == o) return &out;
    return nullptr;
}

void WaylandDisplay::set_sink(wl_surface* surface, InputSink* sink)
{
    if (sink) sinks_[surface] = sink;
    else      sinks_.erase(surface);
}

void WaylandDisplay::set_cursor_hidden(wl_surface* surface, bool hidden)
{
    if (!surface) return;
    if (hidden) cursor_hidden_.insert(surface);
    else        cursor_hidden_.erase(surface);
    // If the pointer is already inside that surface its enter event has long
    // since fired, so nothing would apply the new policy on its own — do it
    // now. g_cursor.enter_serial is that latest enter's serial, which is
    // exactly what wl_pointer.set_cursor wants.
    if (pointer_ && pointer_focus_ == surface) {
        if (hidden) hide_cursor(pointer_);
        else        show_cursor(compositor_, pointer_, shape_for(surface));
    }
}

void WaylandDisplay::set_idle_inhibited(wl_surface* surface, bool inhibited)
{
    if (!surface || !idle_inhibit_manager_) return;
    auto it = idle_inhibitors_.find(surface);
    if (inhibited) {
        if (it != idle_inhibitors_.end()) return;               // already held
        if (auto* inh = zwp_idle_inhibit_manager_v1_create_inhibitor(
                            idle_inhibit_manager_, surface))
            idle_inhibitors_[surface] = inh;
    } else if (it != idle_inhibitors_.end()) {
        // Destroying the object IS the release — the protocol has no
        // "uninhibit" request.
        zwp_idle_inhibitor_v1_destroy(it->second);
        idle_inhibitors_.erase(it);
    }
}

namespace {
void shortcuts_active(void*, zwp_keyboard_shortcuts_inhibitor_v1*)
{ std::fprintf(stderr, "[wayland] shortcuts inhibitor ACTIVE (compositor shortcuts off)\n"); }
void shortcuts_inactive(void*, zwp_keyboard_shortcuts_inhibitor_v1*)
{ std::fprintf(stderr, "[wayland] shortcuts inhibitor inactive (compositor shortcuts restored)\n"); }
const zwp_keyboard_shortcuts_inhibitor_v1_listener kShortcutsListener = {
    shortcuts_active, shortcuts_inactive };
}  // namespace

void WaylandDisplay::set_shortcuts_inhibited(wl_surface* surface, bool inhibited)
{
    if (!surface || !shortcuts_manager_ || !seat_) return;
    auto it = shortcuts_inhibitors_.find(surface);
    if (inhibited) {
        if (it != shortcuts_inhibitors_.end()) return;           // already held
        if (auto* inh = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
                            shortcuts_manager_, surface, seat_)) {
            zwp_keyboard_shortcuts_inhibitor_v1_add_listener(inh, &kShortcutsListener, this);
            shortcuts_inhibitors_[surface] = inh;
        }
    } else if (it != shortcuts_inhibitors_.end()) {
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(it->second);   // destroy IS release
        shortcuts_inhibitors_.erase(it);
    }
}

WaylandDisplay::CursorShape WaylandDisplay::shape_for(wl_surface* surface) const
{
    auto it = cursor_shape_.find(surface);
    return it == cursor_shape_.end() ? CursorShape::Arrow : it->second;
}

void WaylandDisplay::set_cursor_shape(wl_surface* surface, CursorShape shape)
{
    if (!surface) return;
    // Arrow is the default, so it is stored as absence — that keeps the map
    // empty for the common case and makes shape_for()'s fallback the only
    // place the default is spelled out.
    if (shape == CursorShape::Arrow) {
        if (cursor_shape_.erase(surface) == 0) return;   // already the default
    } else {
        auto it = cursor_shape_.find(surface);
        if (it != cursor_shape_.end() && it->second == shape) return;  // unchanged
        cursor_shape_[surface] = shape;
    }
    // Same reasoning as set_cursor_hidden: if the pointer is already inside,
    // its enter event is long past and nothing else would apply this. Hidden
    // wins — a surface that asked for no pointer keeps none.
    if (pointer_ && pointer_focus_ == surface && !cursor_hidden_.count(surface))
        show_cursor(compositor_, pointer_, shape);
}

InputSink* WaylandDisplay::sink_for(wl_surface* surface) const
{
    auto it = sinks_.find(surface);
    return it == sinks_.end() ? nullptr : it->second;
}

void WaylandDisplay::ensure_data_device()
{
    if (data_device_ || !data_device_manager_ || !seat_) return;
    data_device_ = wl_data_device_manager_get_data_device(data_device_manager_, seat_);
    wl_data_device_add_listener(data_device_, &kDataDeviceListener, this);
}

void WaylandDisplay::set_clipboard_text(const std::string& utf8)
{
    if (!data_device_manager_ || !seat_) return;   // compositor lacks the protocol

    // A paste request streams the text to a pipe; a reader that closes early
    // would otherwise SIGPIPE us. Ignore it once (benign for a GUI app).
    static bool sigpipe_ignored = false;
    if (!sigpipe_ignored) { std::signal(SIGPIPE, SIG_IGN); sigpipe_ignored = true; }

    ensure_data_device();

    // Replace any source we already own.
    if (selection_source_) {
        wl_data_source_destroy(selection_source_);
        selection_source_ = nullptr;
    }

    selection_text_   = utf8;
    selection_source_ = wl_data_device_manager_create_data_source(data_device_manager_);
    wl_data_source_add_listener(selection_source_, &kDataSourceListener, this);
    wl_data_source_offer(selection_source_, "text/plain;charset=utf-8");
    wl_data_source_offer(selection_source_, "text/plain");
    wl_data_device_set_selection(data_device_, selection_source_, last_serial_);
    if (display_) wl_display_flush(display_);
}

std::string WaylandDisplay::get_clipboard_text()
{
    if (!selection_offer_ || !selection_offer_is_text_) return "";

    int fds[2];
    if (pipe(fds) != 0) return "";

    wl_data_offer_receive(selection_offer_, "text/plain;charset=utf-8", fds[1]);
    close(fds[1]);
    if (display_) wl_display_flush(display_);

    // The offering client writes straight into the pipe (no further
    // round-trip needed) — read with a bounded total timeout so a client
    // that never responds can't hang the caller indefinitely.
    std::string out;
    char buf[4096];
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
    for (;;) {
        auto left = deadline - std::chrono::steady_clock::now();
        int left_ms = (int)std::chrono::duration_cast<std::chrono::milliseconds>(left).count();
        if (left_ms <= 0) break;
        pollfd pfd{fds[0], POLLIN, 0};
        int n = poll(&pfd, 1, left_ms);
        if (n <= 0) break;   // timeout or error
        ssize_t r = read(fds[0], buf, sizeof buf);
        if (r <= 0) break;   // EOF or error
        out.append(buf, (size_t)r);
    }
    close(fds[0]);
    return out;
}

// ── the pump ────────────────────────────────────────────────────────────────

bool WaylandDisplay::dispatch(int timeout_ms, int extra_fd)
{
    if (!display_) return false;

    while (wl_display_prepare_read(display_) != 0)
        wl_display_dispatch_pending(display_);
    wl_display_flush(display_);

    pollfd fds[4];
    fds[0] = { wl_display_get_fd(display_), POLLIN, 0 };
    fds[1] = { waker_.fd(),                 POLLIN, 0 };
    fds[2] = { repeat_timer_fd_,            POLLIN, 0 };
    nfds_t count = 3;
    if (extra_fd >= 0) {
        fds[3] = { extra_fd, POLLIN, 0 };
        count = 4;
    }
    int n = poll(fds, count, timeout_ms);

    if (n > 0 && (fds[0].revents & POLLIN))
        wl_display_read_events(display_);
    else
        wl_display_cancel_read(display_);

    wl_display_dispatch_pending(display_);

    if (n > 0 && (fds[1].revents & POLLIN))
        waker_.drain();

    if (n > 0 && (fds[2].revents & POLLIN)) {
        uint64_t expirations = 0;
        if (read(repeat_timer_fd_, &expirations, sizeof expirations) == sizeof expirations)
            fire_repeat(expirations);
    }

    return wl_display_get_error(display_) == 0;
}

void WaylandDisplay::roundtrip()
{
    if (display_) wl_display_roundtrip(display_);
}

// Pixels per inch, from the mode size and the physical millimetres. Both come
// from wl_output and neither is a preference, which is the point: a UI that
// wants a margin to be the same SIZE on a phone and a monitor cannot get there
// from pixels or from a compositor scale factor.
//
// Returns 0 when no output reported a physical size. That is a real answer and
// not a failure — a nested or headless compositor has nothing to report — and
// the caller has to have a fallback either way.
float WaylandDisplay::primaryDpi() const {
    for (const auto& o : outputs_) {
        if (o.phys_mm_w <= 0 || o.width <= 0) continue;
        return (float)o.width * 25.4f / (float)o.phys_mm_w;
    }
    return 0.0f;
}
