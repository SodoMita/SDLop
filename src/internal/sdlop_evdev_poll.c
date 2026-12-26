/* SDLop - evdev main-thread consumption, split from sdlop_evdev.c (SDL3 layout). Zlib license, see LICENSE. */

#include "internal/sdlop_evdev_internal.h"

/* ------------------------------------------------------------------ */
/* Main-thread consumption                                             */
/* ------------------------------------------------------------------ */

static Uint8 mouse_button_from_btn(Uint16 code)
{
    switch (code) {
    case BTN_LEFT:
    case BTN_TOUCH:  return SDL_BUTTON_LEFT;
    case BTN_RIGHT:  return SDL_BUTTON_RIGHT;
    case BTN_MIDDLE: return SDL_BUTTON_MIDDLE;
    case BTN_SIDE:   return SDL_BUTTON_X1;
    case BTN_EXTRA:  return SDL_BUTTON_X2;
    default:         return 0;
    }
}

static bool raw_console_foreground(void)
{
    struct vt_stat state;
    unsigned int dev = 0;
    return sdlop_evdev_chord.kb_owns_off && sdlop_evdev_chord.vt_fd >= 0 &&
           ioctl(sdlop_evdev_chord.vt_fd, TIOCGDEV, &dev) == 0 && major(dev) == 4 &&
           ioctl(sdlop_evdev_chord.vt_fd, VT_GETSTATE, &state) == 0 && state.v_active == minor(dev);
}

/* Ctrl+Alt+Fn: the kernel's own VT switch chord, but the console keyboard is
   in K_OFF, so its events arrive here instead. Returns true when the event was
   the chord and must not surface as an SDL key event. */
static bool sdlop_vt_handle_chord(const SDLop_RawEvent *ev, bool allow_switch)
{
    if (!raw_console_foreground()) {
        return false;
    }
    unsigned int modifier = 0;
    switch (ev->code) {
    case KEY_LEFTCTRL:  modifier = 1; break;
    case KEY_RIGHTCTRL: modifier = 2; break;
    case KEY_LEFTALT:   modifier = 4; break;
    case KEY_RIGHTALT:  modifier = 8; break;
    default: break;
    }
    if (modifier) {
        if (ev->value) {
            sdlop_evdev_chord.modifiers |= modifier;
        } else {
            sdlop_evdev_chord.modifiers &= ~modifier;
        }
        return false;
    }
    if (sdlop_evdev_chord.fn_swallowed == ev->code) {
        if (ev->value == 0) {
            sdlop_evdev_chord.fn_swallowed = 0;
        }
        return true;
    }
    const int fn = (ev->code == KEY_F11) ? 11 : (ev->code == KEY_F12) ? 12 :
                   (ev->code >= KEY_F1 && ev->code <= KEY_F10) ? (int)ev->code - (int)KEY_F1 + 1 : 0;
    if (!allow_switch || !fn || !(sdlop_evdev_chord.modifiers & 3) || !(sdlop_evdev_chord.modifiers & 12) || ev->value != 1) {
        return false;
    }
    sdlop_evdev_chord.fn_swallowed = ev->code;
    /* The kernel owns the switch protocol: we are in VT_PROCESS, so this
       request makes the kernel send the release signal to us and remember the
       target. The driver releases the console (master, mode, keyboard) and
       acknowledges; the switch then completes. */
    SDL_LogInfo(SDL_LOG_CATEGORY_INPUT, "SDLop raw input: Ctrl+Alt+F%d -> VT %d", fn, fn);
    if (ioctl(sdlop_evdev_chord.vt_fd, VT_ACTIVATE, fn) != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                    "SDLop raw input: VT_ACTIVATE(%d) failed: %s", fn, strerror(errno));
    }
    return true;
}

/* Window-system mode: /dev/input sees every keystroke and mouse movement of
   the seat, whichever client they are meant for. Deliver only what the
   window system would have delivered to us, using its focus as the truth:
   keys while one of our windows has keyboard focus, pointer input while the
   pointer is over one of our windows (or relative mode holds it), neither
   while another client holds an active grab (screen locker, WM menu or
   move). Releases
   of keys/buttons we reported down always pass, so nothing sticks. */
static bool winsys_relative_active(void)
{
    return sdlop.relative_mode_window && sdlop.keyboard_focus == sdlop.relative_mode_window;
}

static bool winsys_pointer_focus(void)
{
    return !sdlop.pointer_grabbed_elsewhere && (sdlop.mouse_focus || winsys_relative_active());
}

static bool winsys_keyboard_focus(void)
{
    return sdlop.keyboard_focus && !sdlop.keyboard_grabbed_elsewhere;
}

void SDLOP_RawInputResetPointerFrame(void)
{
    for (int i = 0; i < sdlop_evdev_raw.num_devices; i++) {
        sdlop_evdev_raw.devices[i].hi_res_x = sdlop_evdev_raw.devices[i].hi_res_y = 0;
    }
}

bool SDLOP_RawInputKeyboardAllowed(void)
{
    return !sdlop_evdev_raw.running || sdlop_evdev_raw.source_lost || (sdlop_evdev_raw.winsys ? (!sdlop_evdev_raw.fallback_pending && winsys_keyboard_focus()) : raw_console_foreground());
}

/* absolute pointers, per device (main thread) */

/* union of all displays: what an absolute device spans on a desktop */
static void desktop_size(float *w, float *h)
{
    int n = 0;
    SDL_DisplayID *ids = SDL_GetDisplays(&n);
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (int i = 0; ids && i < n; i++) {
        SDL_Rect r;
        if (SDL_GetDisplayBounds(ids[i], &r)) {
            if (i == 0 || r.x < x0) {
                x0 = r.x;
            }
            if (i == 0 || r.y < y0) {
                y0 = r.y;
            }
            if (i == 0 || r.x + r.w > x1) {
                x1 = r.x + r.w;
            }
            if (i == 0 || r.y + r.h > y1) {
                y1 = r.y + r.h;
            }
        }
    }
    SDL_free(ids);
    *w = x1 > x0 ? (float)(x1 - x0) : 1920.0f;
    *h = y1 > y0 ? (float)(y1 - y0) : 1080.0f;
}

static void abs_motion(const SDLOP_RawDevice *dev, Uint64 timestamp_ns, bool winsys)
{
    SDLOP_AbsState *st = &sdlop_evdev_abs_state[dev->index];
    if (!st->dirty || !st->has_cur[0] || !st->has_cur[1]) {
        return;
    }
    st->dirty = false;
    const float nx = (float)(st->cur[0] - dev->abs_min[0]) / (float)dev->abs_range[0];
    const float ny = (float)(st->cur[1] - dev->abs_min[1]) / (float)dev->abs_range[1];
    SDL_Window *w = sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.keyboard_focus;
    if (!winsys) {
        /* console: the window covers the display, like stock's mapping
         * onto the display mode */
        if (!w || w->w <= 0 || w->h <= 0) {
            return;
        }
        const float x = SDL_clamp(nx * (float)w->w, 0.0f, (float)(w->w - 1));
        const float y = SDL_clamp(ny * (float)w->h, 0.0f, (float)(w->h - 1));
        const float dx = sdlop.mouse_has_position ? x - sdlop.mouse_x : 0.0f;
        const float dy = sdlop.mouse_has_position ? y - sdlop.mouse_y : 0.0f;
        st->last[0] = st->cur[0];
        st->last[1] = st->cur[1];
        st->has_last = true;
        SDLOP_SendMouseMotion(x, y, dx, dy, timestamp_ns);
        return;
    }
    /* window system: the device spans the desktop and the window's place
     * on it is unknown (Wayland), so move by the device's motion scaled to
     * the desktop, anchored where the window system said the pointer
     * entered - like relative mice */
    const bool had_last = st->has_last;
    const int lx = st->last[0], ly = st->last[1];
    st->last[0] = st->cur[0];
    st->last[1] = st->cur[1];
    st->has_last = true;
    if (!had_last || (!winsys_pointer_focus() && !sdlop.mouse_buttons)) {
        return; /* first sample, or not over our window: just track */
    }
    float dw, dh;
    desktop_size(&dw, &dh);
    const float dx = (float)(st->cur[0] - lx) * dw / (float)dev->abs_range[0];
    const float dy = (float)(st->cur[1] - ly) * dh / (float)dev->abs_range[1];
    if (dx == 0.0f && dy == 0.0f) {
        return;
    }
    float x = SDLOP_NO_POS, y = SDLOP_NO_POS;
    if (w && !sdlop.relative_mode_window) {
        x = SDL_clamp(sdlop.mouse_x + dx, 0.0f, (float)(w->w - 1));
        y = SDL_clamp(sdlop.mouse_y + dy, 0.0f, (float)(w->h - 1));
    } else if (w) {
        x = sdlop.mouse_x + dx;
        y = sdlop.mouse_y + dy;
    }
    SDLOP_SendMouseMotion(x, y, dx, dy, timestamp_ns);
}

/* tests: a fake device entry (no fd) for SDLOP_RawInputTestFeed; only while
 * the worker isn't running. Returns its index or -1. */
int SDLOP_RawInputTestAddDevice(bool keyboard, bool pointer, bool absolute, int min_x, int max_x, int min_y, int max_y,
                                bool touch_is_left)
{
    if (sdlop_evdev_raw.running || sdlop_evdev_raw.num_devices >= SDLOP_MAX_DEVICES) {
        return -1;
    }
    SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[sdlop_evdev_raw.num_devices];
    memset(dev, 0, sizeof(*dev));
    dev->fd = -1;
    dev->index = (Uint32)sdlop_evdev_raw.num_devices;
    dev->is_keyboard = keyboard;
    dev->is_pointer = pointer || absolute;
    dev->has_abs = absolute;
    dev->touch_is_left = touch_is_left;
    dev->abs_min[0] = min_x;
    dev->abs_max[0] = max_x;
    dev->abs_range[0] = max_x - min_x;
    dev->abs_min[1] = min_y;
    dev->abs_max[1] = max_y;
    dev->abs_range[1] = max_y - min_y;
    return (int)sdlop_evdev_raw.num_devices++;
}

static void pump_event(const SDLop_RawEvent *ev, bool recovering);

static void pump_event(const SDLop_RawEvent *ev, bool recovering)
{
    SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[ev->device];
    const bool winsys = sdlop_evdev_raw.winsys;

    switch (ev->type) {
    case SDLop_EV_KEY: {
        if (mouse_button_from_btn(ev->code)) {
            Uint8 btn = mouse_button_from_btn(ev->code);
            abs_motion(dev, ev->timestamp_ns, winsys);
            if (winsys && !winsys_pointer_focus() &&
                !(ev->value == 0 && (sdlop.mouse_buttons & SDL_BUTTON_MASK(btn)))) {
                return;
            }
            SDLOP_SendMouseButton(ev->value != 0, btn, SDLOP_NO_POS, SDLOP_NO_POS, ev->timestamp_ns);
            return;
        }
        if (ev->code == BTN_TOUCH || ev->code == BTN_STYLUS || ev->code == BTN_STYLUS2) {
            /* pen tip / touch = left, barrel buttons = right / middle. A
             * touchscreen with no BTN_LEFT reports contact as BTN_TOUCH, and
             * that contact is its left button. */
            const Uint8 btn = ev->code == BTN_STYLUS ? SDL_BUTTON_RIGHT
                              : ev->code == BTN_STYLUS2 ? SDL_BUTTON_MIDDLE
                              : dev->touch_is_left ? SDL_BUTTON_LEFT : 0;
            if (!btn || ev->value == 2) {
                return;
            }
            abs_motion(dev, ev->timestamp_ns, winsys); /* act where the tip is */
            if (winsys && !winsys_pointer_focus() &&
                !(ev->value == 0 && (sdlop.mouse_buttons & SDL_BUTTON_MASK(btn)))) {
                return;
            }
            SDLOP_SendMouseButton(ev->value != 0, btn, SDLOP_NO_POS, SDLOP_NO_POS, ev->timestamp_ns);
            return;
        }
        if (ev->code > SDLOP_EVDEV_KEY_MAX) {
            return;
        }
        SDL_Scancode sc = (SDL_Scancode)sdlop_evdev_to_scancode[ev->code];
        if (winsys) {
            /* no VT chord here: the window system owns the console. Kernel
               autorepeat (value 2) is dropped: SDL's own repeat runs with the
               window system's delay/rate, as for native key events. */
            if (sc == SDL_SCANCODE_UNKNOWN || ev->value == 2 ||
                (!winsys_keyboard_focus() && !(ev->value == 0 && sdlop.keystate[sc]))) {
                return;
            }
            SDLOP_SendKeyboardKey(ev->value != 0, false, sc, ev->code, ev->timestamp_ns);
            return;
        }
        if (sdlop_vt_handle_chord(ev, !recovering)) {
            return;
        }
        if (raw_console_foreground() && sc != SDL_SCANCODE_UNKNOWN) {
            SDLOP_SendKeyboardKey(ev->value != 0, ev->value == 2, sc, ev->code, ev->timestamp_ns);
        }
        break;
    }
    case SDLop_EV_REL: {
        if (winsys && !winsys_pointer_focus() &&
            !((ev->code == SDLop_REL_X || ev->code == SDLop_REL_Y) && sdlop.mouse_buttons)) {
            break; /* not ours (a drag that started in our window keeps its motion) */
        }
        switch (ev->code) {
        case SDLop_REL_X:
        case SDLop_REL_Y: {
            float dx = (ev->code == SDLop_REL_X) ? (float)ev->value : 0.0f;
            float dy = (ev->code == SDLop_REL_Y) ? (float)ev->value : 0.0f;
            /* absolute position best-effort: accumulate into window space */
            float x = SDLOP_NO_POS, y = SDLOP_NO_POS;
            SDL_Window *w = sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.keyboard_focus;
            if (w && !sdlop.relative_mode_window) {
                x = SDL_clamp(sdlop.mouse_x + dx, 0.0f, (float)(w->w - 1));
                y = SDL_clamp(sdlop.mouse_y + dy, 0.0f, (float)(w->h - 1));
            } else if (w) {
                x = sdlop.mouse_x + dx;
                y = sdlop.mouse_y + dy;
            }
            SDLOP_SendMouseMotion(x, y, dx, dy, ev->timestamp_ns);
            break;
        }
        case SDLop_REL_WHEEL:
            if (dev->wheel_highres_y) { break; }
            SDLOP_SendMouseWheel(0.0f, (float)ev->value, ev->timestamp_ns);
            break;
        case SDLop_REL_HWHEEL:
            if (dev->wheel_highres_x) { break; }
            SDLOP_SendMouseWheel((float)ev->value, 0.0f, ev->timestamp_ns);
            break;
        case SDLop_REL_WHEEL_HI_RES:
            if (dev->wheel_focus != (sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.relative_mode_window)) {
                dev->hi_res_x = dev->hi_res_y = 0;
            }
            dev->wheel_focus = sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.relative_mode_window;
            dev->hi_res_y += (float)ev->value / 120.0f;
            break;
        case SDLop_REL_HWHEEL_HI_RES:
            if (dev->wheel_focus != (sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.relative_mode_window)) {
                dev->hi_res_x = dev->hi_res_y = 0;
            }
            dev->wheel_focus = sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.relative_mode_window;
            dev->hi_res_x += (float)ev->value / 120.0f;
            break;
        default:
            break;
        }
        break;
    }
    case SDLop_EV_ABS:
        if (dev->has_abs && (ev->code == ABS_X || ev->code == ABS_Y)) {
            const int axis = ev->code - ABS_X;
            sdlop_evdev_abs_state[dev->index].cur[axis] = ev->value;
            sdlop_evdev_abs_state[dev->index].has_cur[axis] = true;
            sdlop_evdev_abs_state[dev->index].dirty = true;
        }
        break;
    case SDLop_EV_SYN:
        if (ev->code == SDLop_SYN_REPORT) { abs_motion(dev, ev->timestamp_ns, winsys); }
        if (ev->code == SDLop_SYN_REPORT && (dev->hi_res_x != 0.0f || dev->hi_res_y != 0.0f)) {
            SDL_Window *focus = sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.relative_mode_window;
            if (!winsys || (winsys_pointer_focus() && focus == dev->wheel_focus)) {
                SDLOP_SendMouseWheel(dev->hi_res_x, dev->hi_res_y, ev->timestamp_ns);
            }
            dev->hi_res_x = dev->hi_res_y = 0.0f;
        }
        break;
    default:
        break;
    }
}

/* SDL key/button state is the union of per-device states. Recovery of one
 * keyboard must not release a key still held on another keyboard. */
void SDLOP_RawInputTestFeed(const SDLop_RawEvent *ev, bool winsys)
{
    const bool saved = sdlop_evdev_raw.winsys;
    sdlop_evdev_raw.winsys = winsys;
    pump_event(ev, false);
    sdlop_evdev_raw.winsys = saved;
}

static void pump_key(const SDLop_RawEvent *ev, bool recovering)
{
    if (ev->code > KEY_MAX) {
        return;
    }
    SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[ev->device];
    bool was_down = sdlop_evdev_test_bit(dev->keys, ev->code);
    if (ev->value == 2) {
        if (was_down) {
            pump_event(ev, recovering);
        }
        return;
    }
    bool down = ev->value != 0;
    if (was_down == down) {
        return; /* includes stale/duplicate transitions following a snapshot */
    }
    unsigned int word = ev->code / (8 * sizeof(unsigned long));
    unsigned long mask = 1ul << (ev->code % (8 * sizeof(unsigned long)));
    if (down) {
        dev->keys[word] |= mask;
    } else {
        dev->keys[word] &= ~mask;
    }
    SDL_Scancode sc = ev->code <= SDLOP_EVDEV_KEY_MAX ?
        (SDL_Scancode)sdlop_evdev_to_scancode[ev->code] : SDL_SCANCODE_UNKNOWN;
    Uint16 head = sc != SDL_SCANCODE_UNKNOWN ? sdlop_evdev_raw.alias_head[sc] : 0;
    bool aliases = head && sdlop_evdev_raw.alias_next[head - 1];
    for (int i = 0; i < sdlop_evdev_raw.num_devices; i++) {
        bool held = (Uint32)i != ev->device && sdlop_evdev_test_bit(sdlop_evdev_raw.devices[i].keys, ev->code);
        if (mouse_button_from_btn(ev->code) == SDL_BUTTON_LEFT) {
            held |= (ev->code != BTN_LEFT || (Uint32)i != ev->device) && sdlop_evdev_test_bit(sdlop_evdev_raw.devices[i].keys, BTN_LEFT);
            held |= (ev->code != BTN_TOUCH || (Uint32)i != ev->device) && sdlop_evdev_test_bit(sdlop_evdev_raw.devices[i].keys, BTN_TOUCH);
        }
        if (aliases) {
            for (Uint16 link = head; link; link = sdlop_evdev_raw.alias_next[link - 1]) {
                unsigned code = link - 1;
                if ((Uint32)i != ev->device || code != ev->code) {
                    held |= sdlop_evdev_test_bit(sdlop_evdev_raw.devices[i].keys, code);
                }
            }
        }
        if (held) {
            /* A prior physical press may have been focus-filtered. Do not
             * suppress a fresh focused press unless SDL saw a press too. */
            Uint8 button = mouse_button_from_btn(ev->code);
            bool delivered = button ? (sdlop.mouse_buttons & SDL_BUTTON_MASK(button)) != 0 :
                (ev->code <= SDLOP_EVDEV_KEY_MAX &&
                 sdlop.keystate[sdlop_evdev_to_scancode[ev->code]]);
            if (!down || delivered) {
                return;
            }
        }
    }
    if (aliases && !mouse_button_from_btn(ev->code)) {
        SDLop_RawEvent logical = *ev;
        if (down && !sdlop.keystate[sc]) { sdlop_evdev_raw.delivered_code[sc] = ev->code; }
        if (!down) { logical.code = sdlop_evdev_raw.delivered_code[sc]; }
        pump_event(&logical, recovering);
    } else {
        pump_event(ev, recovering);
    }
}

static void begin_sync(SDLOP_RawDevice *dev, bool wait_report)
{
    dev->syncing = true;
    dev->wait_report = wait_report;
    dev->sync_generation++;
    dev->sync_code = 0;
    dev->retry_ns = 0;
    dev->hi_res_x = dev->hi_res_y = 0.0f; /* damaged partial wheel frame */
    dev->abs_recovered = false;
    sdlop_evdev_raw.have_sync = true;
    sdlop.repeat_active = false; /* don't repeat uncertain key state */
}

static void request_snapshot(SDLOP_RawDevice *dev)
{
    dev->request_generation = dev->sync_generation;
    dev->requested = true;
    dev->abs_recovered = false;
    atomic_store_explicit(&dev->snapshot_ready, false, memory_order_relaxed);
    atomic_fetch_or_explicit(&sdlop_evdev_raw.resync_requests, 1u << dev->index, memory_order_release);
#ifdef SDLOP_THREADS_BACKEND
    /* Readers are blocked in read(); query kernel state on the main thread
     * instead of interrupting them. */
    sdlop_evdev_device_snapshot(dev);
#else
    uint64_t one = 1;
    ssize_t result;
    do {
        result = write(sdlop_evdev_raw.control_fd, &one, sizeof(one));
    } while (result < 0 && errno == EINTR);
#endif
}

/* Main-thread recovery slow path. The snapshot is immutable until the next
 * request. Consume all ring records preceding its publication boundary before
 * diffing it; do not replay stale queued key transitions after the diff. SDL
 * state recovery always completes; event delivery may be dropped under pressure. */
static void pump_recovery(void)
{
    bool any = false;
#ifndef SDLOP_THREADS_BACKEND
    uint64_t tail = atomic_load_explicit(&sdlop_evdev_raw.sdl_ring.tail, memory_order_relaxed);
#endif
    for (int i = 0; i < sdlop_evdev_raw.num_devices; i++) {
        SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[i];
#ifdef SDLOP_THREADS_BACKEND
        uint64_t tail = atomic_load_explicit(&dev->sdl_ring.tail, memory_order_relaxed);
        uint64_t observed_dropped = dev->observed_dropped;
#else
        uint64_t observed_dropped = sdlop_evdev_raw.observed_dropped;
#endif
        if ((sdlop_evdev_raw.fallback_pending || atomic_load_explicit(&dev->disconnected, memory_order_acquire)) &&
            !dev->removal_done) {
            dev->hi_res_x = dev->hi_res_y = 0;
            /* a slot being reused must not keep the old device's absolute
             * baseline, or the first sample of the new one makes a delta */
            SDL_zero(sdlop_evdev_abs_state[dev->index]);
            for (unsigned code = 0; code <= KEY_MAX; code++) {
                if (!sdlop_evdev_test_bit(dev->keys, code)) { continue; }
                SDLop_RawEvent up = { .device = dev->index, .type = EV_KEY, .code = (Uint16)code };
                pump_key(&up, true);
            }
            dev->removal_done = true;
            dev->syncing = dev->requested = false;
        }
        if (!dev->syncing || dev->removal_done) {
            continue;
        }
        if (dev->requested && atomic_load_explicit(&dev->snapshot_ready, memory_order_acquire)) {
            if (dev->request_generation != dev->sync_generation ||
                dev->snapshot_dropped < observed_dropped || !dev->snapshot_ok) {
                /* Never turn a failed query into an all-keys-up snapshot.
                 * Retry failures at most every 100ms while pumping. */
                bool failed = !dev->snapshot_ok;
                dev->requested = false;
                atomic_store_explicit(&dev->snapshot_ready, false, memory_order_relaxed);
                dev->retry_ns = failed ? SDLOP_MonotonicNS() + 100000000ull : 0;
                dev->sync_code = 0;
            } else if (!dev->wait_report && (int64_t)(tail - dev->snapshot_boundary) >= 0) {
                if (dev->has_abs && !dev->abs_recovered) {
                    /* Restore the position the device actually has, in the
                     * model abs_motion reads (#10's abs_state), and drop the
                     * motion baseline: the deltas lost while SYN_DROPPED are
                     * unknown, so the next sample re-anchors rather than
                     * manufacturing one jump across the gap. */
                    SDLOP_AbsState *st = &sdlop_evdev_abs_state[dev->index];
                    for (int axis = 0; axis < 2; axis++) {
                        dev->abs_min[axis] = dev->snapshot_abs[axis].minimum;
                        dev->abs_max[axis] = dev->snapshot_abs[axis].maximum;
                        /* abs_motion divides by this; keep it in step with the
                         * refreshed min/max and never let it be zero/negative. */
                        dev->abs_range[axis] = dev->abs_max[axis] - dev->abs_min[axis];
                        if (dev->abs_range[axis] <= 0) {
                            dev->abs_range[axis] = 1;
                        }
                        st->cur[axis] = dev->snapshot_abs[axis].value;
                        st->has_cur[axis] = true;
                    }
                    st->has_last = false;
                    st->dirty = true;
                    abs_motion(dev, 0, sdlop_evdev_raw.winsys);
                    dev->abs_recovered = true;
                }
                while (dev->sync_code <= KEY_MAX) {
                    unsigned int code = dev->sync_code;
                    bool down = sdlop_evdev_test_bit(dev->snapshot_keys, code);
                    if (down != sdlop_evdev_test_bit(dev->keys, code)) {
                        SDLop_RawEvent ev = { .device = dev->index, .type = EV_KEY,
                                             .code = (Uint16)code, .value = down };
                        pump_key(&ev, true);
                    }
                    dev->sync_code++;
                }
                dev->requested = dev->syncing = false;
                atomic_store_explicit(&dev->snapshot_ready, false, memory_order_relaxed);
            }
        }
        if (dev->syncing) {
            any = true;
            if (!dev->wait_report && !dev->requested &&
                (!dev->retry_ns || SDLOP_MonotonicNS() >= dev->retry_ns)) {
                request_snapshot(dev);
            }
        }
    }
    sdlop_evdev_raw.have_sync = any;
    if (sdlop_evdev_raw.fallback_pending) {
        bool done = true;
        for (int i = 0; i < sdlop_evdev_raw.num_devices; i++) { done &= sdlop_evdev_raw.devices[i].removal_done; }
        if (done) {
            sdlop.repeat_active = false;
            sdlop_evdev_raw.source_lost = true; /* enable seat keyboard+mouse only after ALL raw releases */
        }
    }
}

void SDLOP_RawInputPump(void)
{
    if (!sdlop_evdev_raw.running) {
        return;
    }
    if (!sdlop_evdev_raw.source_lost) {
        bool keyboard = false, pointer = false, removed = false;
        for (int i = 0; i < sdlop_evdev_raw.num_devices; i++) {
            SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[i];
            bool dead = atomic_load_explicit(&dev->disconnected, memory_order_acquire);
            removed |= dead && !dev->removal_done;
            keyboard |= !dead && dev->is_keyboard;
            pointer |= !dead && dev->is_pointer;
        }
        sdlop_evdev_raw.have_keyboard = keyboard;
        sdlop_evdev_raw.have_pointer = pointer;
        if (removed) {
            sdlop_evdev_raw.have_sync = true;
            sdlop_evdev_raw.fallback_pending |= sdlop_evdev_raw.winsys && !(keyboard && pointer);
        }
    }
#ifdef SDLOP_THREADS_BACKEND
    for (int i = 0; i < sdlop_evdev_raw.num_devices; i++) {
        SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[i];
        uint64_t dropped = atomic_load_explicit(&dev->sdl_dropped, memory_order_acquire);
        if (dropped != dev->observed_dropped) {
            dev->observed_dropped = dropped;
            begin_sync(dev, false);
        }
    }
    if (sdlop_evdev_raw.have_sync) {
        pump_recovery();
    }
    if (atomic_load_explicit(&sdlop_evdev_raw.sdl_dirty_mask, memory_order_acquire)) {
        unsigned int mask = atomic_exchange_explicit(&sdlop_evdev_raw.sdl_dirty_mask, 0, memory_order_acquire);
        unsigned int remaining = 0;
        int n = 0;
        if (mask && (mask & (mask - 1)) == 0) {
            /* Single-device fast path: bulk pop with zero merge overhead. */
            int i = __builtin_ctz(mask);
            if (i < sdlop_evdev_raw.num_devices) {
                SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[i];
                SDLop_RawEvent batch[SDLOP_MAX_EVENTS_PER_READ];
                for (;;) {
                    uint32_t popped;
                    if (SDLOP_PREDICT_FALSE(sdlop_evdev_raw.have_sync)) {
                        uint64_t head = atomic_load_explicit(&dev->sdl_ring.head, memory_order_acquire);
                        pump_recovery();
                        if (atomic_load_explicit(&dev->sdl_ring.tail, memory_order_relaxed) == head) {
                            break;
                        }
                        popped = SDLOP_RingPop(&dev->sdl_ring, &batch[0]) ? 1u : 0u;
                    } else {
                        uint32_t want = (uint32_t)(SDLOP_SDL_RING_SIZE - n);
                        if (want > SDLOP_MAX_EVENTS_PER_READ) {
                            want = SDLOP_MAX_EVENTS_PER_READ;
                        }
                        popped = SDLOP_RingPopBatch(&dev->sdl_ring, batch, want);
                    }
                    if (!popped) {
                        break;
                    }
                    for (uint32_t k = 0; k < popped; ++k) {
                        const SDLop_RawEvent *ev = &batch[k];
                        if (sdlop_evdev_raw.fallback_pending || dev->removal_done) {
                            /* Native callbacks/poll ring stay global; no SDL source mixing. */
                        } else if (ev->type == EV_SYN && ev->code == SYN_DROPPED) {
                            begin_sync(dev, true);
                        } else if (ev->type == SDLOP_EV_SENSOR) {
                            sdlop_pump_sensor(ev);
                        } else if (dev->syncing) {
                            if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
                                dev->wait_report = false;
                            }
                        } else if (ev->type == EV_KEY) {
                            pump_key(ev, false);
                        } else {
                            pump_event(ev, false);
                        }
                    }
                    n += (int)popped;
                    if (n >= SDLOP_SDL_RING_SIZE) {
                        if (!SDLOP_RingEmpty(&dev->sdl_ring)) {
                            remaining |= mask;
                        }
                        break;
                    }
                }
            }
        } else {
            /* Multi-device path: merge by timestamp_ns so cross-device chords
             * (e.g. Shift+A across two keyboards, Ctrl+click across keyboard
             * and mouse) are delivered in chronological order. */
            int active[SDLOP_MAX_DEVICES];
            SDLop_RawEvent heads[SDLOP_MAX_DEVICES];
            int n_active = 0;
            while (mask) {
                int i = __builtin_ctz(mask);
                mask &= mask - 1;
                if (i >= sdlop_evdev_raw.num_devices) {
                    continue;
                }
                if (SDLOP_RingPeek(&sdlop_evdev_raw.devices[i].sdl_ring, &heads[n_active])) {
                    active[n_active++] = i;
                }
            }
            while (n < SDLOP_SDL_RING_SIZE && n_active > 0) {
                int best = 0;
                Uint64 best_ts = heads[0].timestamp_ns;
                for (int k = 1; k < n_active; ++k) {
                    if (heads[k].timestamp_ns < best_ts) {
                        best_ts = heads[k].timestamp_ns;
                        best = k;
                    }
                }
                int dev_idx = active[best];
                SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[dev_idx];
                if (SDLOP_PREDICT_FALSE(sdlop_evdev_raw.have_sync)) {
                    uint64_t head = atomic_load_explicit(&dev->sdl_ring.head, memory_order_acquire);
                    pump_recovery();
                    if (atomic_load_explicit(&dev->sdl_ring.tail, memory_order_relaxed) == head) {
                        active[best] = active[--n_active];
                        heads[best] = heads[n_active];
                        continue;
                    }
                }
                SDLop_RawEvent ev = heads[best];
                SDLOP_RingConsume(&dev->sdl_ring);
                if (!SDLOP_RingPeek(&dev->sdl_ring, &heads[best])) {
                    active[best] = active[--n_active];
                    heads[best] = heads[n_active];
                }
                if (sdlop_evdev_raw.fallback_pending || dev->removal_done) {
                    /* Native callbacks/poll ring stay global; no SDL source mixing. */
                } else if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                    begin_sync(dev, true);
                } else if (ev.type == SDLOP_EV_SENSOR) {
                    sdlop_pump_sensor(&ev);
                } else if (dev->syncing) {
                    if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                        dev->wait_report = false;
                    }
                } else if (ev.type == EV_KEY) {
                    pump_key(&ev, false);
                } else {
                    pump_event(&ev, false);
                }
                ++n;
            }
            for (int k = 0; k < n_active; ++k) {
                remaining |= (1u << active[k]);
            }
        }
        if (remaining) {
            atomic_fetch_or_explicit(&sdlop_evdev_raw.sdl_dirty_mask, remaining, memory_order_release);
        }
    }
#else
    uint64_t dropped = atomic_load_explicit(&sdlop_evdev_raw.sdl_dropped, memory_order_acquire);
    if (dropped != sdlop_evdev_raw.observed_dropped) {
        sdlop_evdev_raw.observed_dropped = dropped;
        /* The missing records have no device identity in a full ring. Recover
         * every device, without modifying any already-published ring entry. */
        for (int i = 0; i < sdlop_evdev_raw.num_devices; i++) {
            begin_sync(&sdlop_evdev_raw.devices[i], false);
        }
    }
    SDLop_RawEvent ev;
    int n = 0;
    /* Always consume and translate native records. Input senders update SDL
     * state first, then drop notifications if the bounded queue lacks room. */
    for (;;) {
        if (sdlop_evdev_raw.have_sync) {
            /* Acquire head BEFORE checking snapshot readiness. Any record
             * published after a snapshot boundary then also makes ready
             * visible before we decide whether to discard that record. Do
             * not pop a newer record if this head snapshot was empty. */
            uint64_t head = atomic_load_explicit(&sdlop_evdev_raw.sdl_ring.head, memory_order_acquire);
            pump_recovery();
            if (atomic_load_explicit(&sdlop_evdev_raw.sdl_ring.tail, memory_order_relaxed) == head) {
                break;
            }
        }
        if (!SDLOP_RingPop(&sdlop_evdev_raw.sdl_ring, &ev)) {
            break;
        }
        SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[ev.device];
        if (sdlop_evdev_raw.fallback_pending || dev->removal_done) {
            /* Native callbacks/poll ring stay global; no SDL source mixing. */
        } else if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
            begin_sync(dev, true);
        } else if (ev.type == SDLOP_EV_SENSOR) {
            sdlop_pump_sensor(&ev);
        } else if (dev->syncing) {
            if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                dev->wait_report = false;
            }
        } else if (ev.type == EV_KEY) {
            pump_key(&ev, false);
        } else {
            pump_event(&ev, false);
        }
        if (++n >= SDLOP_SDL_RING_SIZE) {
            break;
        }
    }
#endif
    SDLOP_KeyboardProcessRepeats();
}

