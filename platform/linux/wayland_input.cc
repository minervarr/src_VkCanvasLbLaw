// Pointer, keyboard and key-repeat half of WaylandDisplay, split out of
// wayland_display.cc (registry, lifecycle, clipboard and the pump stay there).
// No behaviour change: the same member functions, moved.
#include "wayland_display.hh"

#include "keys.hh"

#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

namespace {

// xkb keysym -> keys.hh code (the Win32 VK numeric space; see keys.hh).
int keysym_to_keycode(xkb_keysym_t sym)
{
    switch (sym) {
        case XKB_KEY_BackSpace: return key::Backspace;
        case XKB_KEY_Tab:       return key::Tab;
        case XKB_KEY_Return:
        case XKB_KEY_KP_Enter:  return key::Enter;
        case XKB_KEY_Escape:    return key::Escape;
        case XKB_KEY_space:     return key::Space;
        case XKB_KEY_Prior:     return key::PageUp;
        case XKB_KEY_Next:      return key::PageDown;
        case XKB_KEY_End:       return key::End;
        case XKB_KEY_Home:      return key::Home;
        case XKB_KEY_Left:      return key::Left;
        case XKB_KEY_Up:        return key::Up;
        case XKB_KEY_Right:     return key::Right;
        case XKB_KEY_Down:      return key::Down;
        case XKB_KEY_Delete:    return key::Delete;
        case XKB_KEY_XF86AudioMute:        return key::VolumeMute;
        case XKB_KEY_XF86AudioLowerVolume: return key::VolumeDown;
        case XKB_KEY_XF86AudioRaiseVolume: return key::VolumeUp;
        case XKB_KEY_Shift_L:
        case XKB_KEY_Shift_R:   return key::Shift;
        case XKB_KEY_Control_L:
        case XKB_KEY_Control_R: return key::Control;
        case XKB_KEY_Alt_L:
        case XKB_KEY_Alt_R:     return key::Alt;
        default: break;
    }
    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F12)
        return key::F1 + static_cast<int>(sym - XKB_KEY_F1);
    if (sym >= XKB_KEY_KP_0 && sym <= XKB_KEY_KP_9)
        return key::Numpad0 + static_cast<int>(sym - XKB_KEY_KP_0);
    if (sym >= '0' && sym <= '9') return static_cast<int>(sym);
    if (sym >= 'a' && sym <= 'z') return static_cast<int>(sym) - 0x20;
    if (sym >= 'A' && sym <= 'Z') return static_cast<int>(sym);
    return 0;   // unmapped: onChar still carries any text it produced
}
}  // namespace

// ── pointer ─────────────────────────────────────────────────────────────────

void WaylandDisplay::pointer_enter(wl_surface* s, double x, double y)
{
    pointer_focus_ = s;
    pointer_x_ = x;
    pointer_y_ = y;
    if (InputSink* sink = sink_for(s))
        sink->onPointer({PointerAction::Enter, (float)x, (float)y, 0});
}

void WaylandDisplay::pointer_leave(wl_surface* s)
{
    if (InputSink* sink = sink_for(s))
        sink->onPointer({PointerAction::Leave, 0, 0, 0});
    if (pointer_focus_ == s) pointer_focus_ = nullptr;
}

void WaylandDisplay::pointer_motion(double x, double y)
{
    pointer_x_ = x;
    pointer_y_ = y;
    if (InputSink* sink = sink_for(pointer_focus_))
        sink->onPointer({PointerAction::Move, (float)x, (float)y, 0});
}

void WaylandDisplay::pointer_button(uint32_t button, bool down)
{
    int b = 0;
    if      (button == BTN_LEFT)   b = 0;
    else if (button == BTN_RIGHT)  b = 1;
    else if (button == BTN_MIDDLE) b = 2;
    // The two thumb buttons. evdev names them SIDE/EXTRA rather than
    // back/forward, but every desktop maps them that way — see input.hh.
    else if (button == BTN_SIDE)   b = 3;
    else if (button == BTN_EXTRA)  b = 4;
    else return;
    if (InputSink* sink = sink_for(pointer_focus_))
        sink->onPointer({down ? PointerAction::Down : PointerAction::Up,
                         (float)pointer_x_, (float)pointer_y_, b});
}

void WaylandDisplay::pointer_axis(double value)
{
    // Wayland: positive = scroll down; one wheel detent ≈ 15. The engine
    // (like Win32) wants positive = up, ±1 per detent.
    if (InputSink* sink = sink_for(pointer_focus_))
        sink->onWheel({(float)pointer_x_, (float)pointer_y_,
                       (float)(-value / 15.0)});
}

// ── keyboard ────────────────────────────────────────────────────────────────

void WaylandDisplay::keyboard_keymap(int32_t fd, uint32_t size)
{
    disarm_repeat();
    if (xkb_state_)  { xkb_state_unref(xkb_state_);   xkb_state_  = nullptr; }
    if (xkb_keymap_) { xkb_keymap_unref(xkb_keymap_); xkb_keymap_ = nullptr; }

    char* mapped = static_cast<char*>(mmap(nullptr, size, PROT_READ,
                                           MAP_PRIVATE, fd, 0));
    if (mapped != MAP_FAILED) {
        xkb_keymap_ = xkb_keymap_new_from_string(xkb_context_, mapped,
                                                 XKB_KEYMAP_FORMAT_TEXT_V1,
                                                 XKB_KEYMAP_COMPILE_NO_FLAGS);
        munmap(mapped, size);
    }
    close(fd);
    if (xkb_keymap_)
        xkb_state_ = xkb_state_new(xkb_keymap_);
}

void WaylandDisplay::keyboard_enter(wl_surface* s) { keyboard_focus_ = s; }

void WaylandDisplay::keyboard_leave(wl_surface* s)
{
    disarm_repeat();
    if (keyboard_focus_ == s) keyboard_focus_ = nullptr;
}

void WaylandDisplay::emit_key(uint32_t xkb_keycode, bool down)
{
    InputSink* sink = sink_for(keyboard_focus_);
    if (!sink || !xkb_state_) return;

    xkb_keysym_t sym = xkb_state_key_get_one_sym(xkb_state_, xkb_keycode);
    int code = keysym_to_keycode(sym);
    if (code)
        sink->onKey({code, down});
    if (down) {
        uint32_t cp = xkb_state_key_get_utf32(xkb_state_, xkb_keycode);
        if (cp)
            sink->onChar({cp});
    }
}

void WaylandDisplay::keyboard_key(uint32_t key, bool down)
{
    uint32_t xkb_keycode = key + 8;   // evdev -> xkb offset
    emit_key(xkb_keycode, down);

    if (down) {
        if (xkb_keymap_ && xkb_keymap_key_repeats(xkb_keymap_, xkb_keycode))
            arm_repeat(xkb_keycode);
    } else if (xkb_keycode == repeat_keycode_) {
        disarm_repeat();
    }
}

void WaylandDisplay::keyboard_modifiers(uint32_t depressed, uint32_t latched,
                                        uint32_t locked, uint32_t group)
{
    if (xkb_state_)
        xkb_state_update_mask(xkb_state_, depressed, latched, locked,
                              0, 0, group);
}


void WaylandDisplay::keyboard_repeat_info(int32_t rate, int32_t delay)
{
    repeat_rate_  = rate;    // keys/sec; 0 disables repeat (protocol)
    repeat_delay_ = delay;   // ms
}

// ── key repeat (client-side on Wayland) ─────────────────────────────────────

void WaylandDisplay::arm_repeat(uint32_t keycode)
{
    repeat_keycode_ = keycode;
    if (repeat_timer_fd_ < 0 || repeat_rate_ <= 0) return;
    itimerspec spec{};
    spec.it_value.tv_sec     = repeat_delay_ / 1000;
    spec.it_value.tv_nsec    = (repeat_delay_ % 1000) * 1000000L;
    long interval_ns         = 1000000000L / repeat_rate_;
    spec.it_interval.tv_sec  = interval_ns / 1000000000L;
    spec.it_interval.tv_nsec = interval_ns % 1000000000L;
    timerfd_settime(repeat_timer_fd_, 0, &spec, nullptr);
}

void WaylandDisplay::disarm_repeat()
{
    repeat_keycode_ = 0;
    if (repeat_timer_fd_ < 0) return;
    itimerspec spec{};   // zero = disarm
    timerfd_settime(repeat_timer_fd_, 0, &spec, nullptr);
}

void WaylandDisplay::fire_repeat(uint64_t expirations)
{
    if (!repeat_keycode_) return;
    // Collapse a backlog to a handful — a stalled frame shouldn't dump
    // hundreds of repeats into the buffer at once.
    if (expirations > 4) expirations = 4;
    for (uint64_t i = 0; i < expirations; ++i)
        emit_key(repeat_keycode_, true);
}

