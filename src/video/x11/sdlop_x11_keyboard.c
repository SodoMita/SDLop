/* SDLop - X11 keyboard, split from sdlop_x11.c (SDL3 layout: src/video/sdlop_x11/SDL_x11keyboard.c). Zlib license, see LICENSE. */

#include "sdlop_x11_internal.h"
#include "internal/scancode_evdev.h"
#include "internal/sdlop_xkb_dyn.h"
#include "../sdlop_xcursor.h"


/* ------------------------------------------------------------------ */
/* keyboard                                                            */
/* ------------------------------------------------------------------ */

 void x11_sync_xkb_state(void)
{
    if (!sdlop_x11.has_xkb) {
        return;
    }
    xcb_xkb_get_state_reply_t *st = X11_xcb_xkb_get_state_reply(
        sdlop_x11.conn, X11_xcb_xkb_get_state(sdlop_x11.conn, (xcb_xkb_device_spec_t)sdlop_x11.xkb_device_id), NULL);
    if (st) {
        SDLOP_KeyboardUpdateXkbState(st->baseMods, st->latchedMods, st->lockedMods,
                                     (Uint32)st->baseGroup, (Uint32)st->latchedGroup, st->lockedGroup);
        free(st);
    }
}

/* XKB re-announces the keymap whenever the master keyboard switches slave
 * devices (e.g. physical keyboard <-> XTest). Only a real change may
 * reach the core, which emits SDL_EVENT_KEYMAP_CHANGED. */
static bool set_keymap_string(const char *str)
{
    uint64_t h = 1469598103934665603ull; /* FNV-1a */
    for (const char *p = str; *p; p++) {
        h = (h ^ (uint8_t)*p) * 1099511628211ull;
    }
    if (h == sdlop_x11.keymap_hash) {
        return true;
    }
    if (!SDLOP_KeyboardSetKeymapString(str, strlen(str))) {
        return false;
    }
    sdlop_x11.keymap_hash = h;
    return true;
}

static bool keymap_from_xkbcommon_x11(void)
{
    if (!sdlop_x11.has_xkb || !SDLOP_X11_HAVE(XKBX11) || !SDLOP_Xkb_LoadSymbols()) {
        return false;
    }
    bool ok = false;
    struct xkb_context *ctx = SDLOP_XKB_xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (ctx) {
        struct xkb_keymap *km = X11_xkb_x11_keymap_new_from_device(ctx, sdlop_x11.conn, sdlop_x11.xkb_device_id,
                                                                    XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (km) {
            char *str = SDLOP_XKB_xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
            if (str) {
                ok = set_keymap_string(str);
                free(str);
            }
            SDLOP_XKB_xkb_keymap_unref(km);
        }
        SDLOP_XKB_xkb_context_unref(ctx);
    }
    return ok;
}

/* without libxkbcommon-sdlop_x11: compile the server's RMLVO names locally */
static bool keymap_from_rules_names(void)
{
    if (!SDLOP_Xkb_LoadSymbols()) {
        return false;
    }
    char *names = NULL;
    int len = x11_get_property_bytes(sdlop_x11.root, sdlop_x11.atom._XKB_RULES_NAMES, XCB_ATOM_STRING, &names);
    if (len <= 0) {
        free(names);
        return false;
    }
    const char *part[5] = { NULL, NULL, NULL, NULL, NULL };
    int p = 0;
    for (int i = 0; i < len && p < 5;) {
        part[p++] = names + i;
        i += (int)strlen(names + i) + 1;
    }
    struct xkb_rule_names rmlvo = { part[0], part[1], part[2], part[3], part[4] };
    bool ok = false;
    struct xkb_context *ctx = SDLOP_XKB_xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (ctx) {
        struct xkb_keymap *km = SDLOP_XKB_xkb_keymap_new_from_names(ctx, &rmlvo, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (km) {
            char *str = SDLOP_XKB_xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
            if (str) {
                ok = set_keymap_string(str);
                free(str);
            }
            SDLOP_XKB_xkb_keymap_unref(km);
        }
        SDLOP_XKB_xkb_context_unref(ctx);
    }
    free(names);
    return ok;
}

 void x11_load_keymap(void)
{
    if (!keymap_from_xkbcommon_x11() && !keymap_from_rules_names()) {
        SDL_ClearError(); /* the core falls back to the default keymap */
        return;
    }
    x11_sync_xkb_state();
}

 void x11_init_xkb(void)
{
    if (!SDLOP_X11_HAVE(XKB)) {
        return;
    }
    const xcb_query_extension_reply_t *ext = X11_xcb_get_extension_data(sdlop_x11.conn, X11_xcb_xkb_id);
    if (!ext || !ext->present) {
        return;
    }
    if (SDLOP_X11_HAVE(XKBX11)) {
        uint16_t major = 0, minor = 0;
        uint8_t base_event = 0, base_error = 0;
        if (!X11_xkb_x11_setup_xkb_extension(sdlop_x11.conn, XKB_X11_MIN_MAJOR_XKB_VERSION, XKB_X11_MIN_MINOR_XKB_VERSION,
                                             XKB_X11_SETUP_XKB_EXTENSION_NO_FLAGS, &major, &minor,
                                             &base_event, &base_error)) {
            return;
        }
        sdlop_x11.xkb_device_id = X11_xkb_x11_get_core_keyboard_device_id(sdlop_x11.conn);
        if (sdlop_x11.xkb_device_id < 0) {
            return;
        }
    } else {
        xcb_xkb_use_extension_reply_t *r =
            X11_xcb_xkb_use_extension_reply(sdlop_x11.conn, X11_xcb_xkb_use_extension(sdlop_x11.conn, 1, 0), NULL);
        bool supported = r && r->supported;
        free(r);
        if (!supported) {
            return;
        }
        sdlop_x11.xkb_device_id = XCB_XKB_ID_USE_CORE_KBD;
    }
    sdlop_x11.has_xkb = true;
    sdlop_x11.xkb_event_base = ext->first_event;

    /* keymap, state and repeat-rate notifications (libxkbcommon's
     * interactive-sdlop_x11 recipe, as used by swa) */
    const uint16_t events = XCB_XKB_EVENT_TYPE_NEW_KEYBOARD_NOTIFY | XCB_XKB_EVENT_TYPE_MAP_NOTIFY |
                            XCB_XKB_EVENT_TYPE_STATE_NOTIFY | XCB_XKB_EVENT_TYPE_CONTROLS_NOTIFY;
    const uint16_t map_parts = XCB_XKB_MAP_PART_KEY_TYPES | XCB_XKB_MAP_PART_KEY_SYMS |
                               XCB_XKB_MAP_PART_MODIFIER_MAP | XCB_XKB_MAP_PART_EXPLICIT_COMPONENTS |
                               XCB_XKB_MAP_PART_KEY_ACTIONS | XCB_XKB_MAP_PART_VIRTUAL_MODS |
                               XCB_XKB_MAP_PART_VIRTUAL_MOD_MAP;
    xcb_xkb_select_events_details_t details;
    memset(&details, 0, sizeof(details));
    details.affectNewKeyboard = XCB_XKB_NKN_DETAIL_KEYCODES;
    details.newKeyboardDetails = XCB_XKB_NKN_DETAIL_KEYCODES;
    details.affectState = XCB_XKB_STATE_PART_MODIFIER_BASE | XCB_XKB_STATE_PART_MODIFIER_LATCH |
                          XCB_XKB_STATE_PART_MODIFIER_LOCK | XCB_XKB_STATE_PART_GROUP_BASE |
                          XCB_XKB_STATE_PART_GROUP_LATCH | XCB_XKB_STATE_PART_GROUP_LOCK;
    details.stateDetails = details.affectState;
    details.affectCtrls = XCB_XKB_BOOL_CTRL_REPEAT_KEYS;
    details.ctrlDetails = XCB_XKB_BOOL_CTRL_REPEAT_KEYS;
    free(X11_xcb_request_check(sdlop_x11.conn, X11_xcb_xkb_select_events_aux_checked(
                                              sdlop_x11.conn, (xcb_xkb_device_spec_t)sdlop_x11.xkb_device_id, events, 0, 0,
                                              map_parts, map_parts, &details)));

    /* "detectable autorepeat": held keys produce press,press,..,release
     * instead of release/press pairs, so repeats are trivially dropped
     * (SDLop generates its own repeats, like on Wayland) */
    xcb_xkb_per_client_flags_reply_t *pcf = X11_xcb_xkb_per_client_flags_reply(
        sdlop_x11.conn,
        X11_xcb_xkb_per_client_flags(sdlop_x11.conn, (xcb_xkb_device_spec_t)sdlop_x11.xkb_device_id,
                                     XCB_XKB_PER_CLIENT_FLAG_DETECTABLE_AUTO_REPEAT,
                                     XCB_XKB_PER_CLIENT_FLAG_DETECTABLE_AUTO_REPEAT, 0, 0, 0),
        NULL);
    if (pcf) {
        sdlop_x11.detectable_repeat = (pcf->value & XCB_XKB_PER_CLIENT_FLAG_DETECTABLE_AUTO_REPEAT) != 0;
        free(pcf);
    }
}

 void x11_sync_repeat_info(void)
{
    if (!sdlop_x11.has_xkb) {
        return;
    }
    xcb_xkb_get_controls_reply_t *c = X11_xcb_xkb_get_controls_reply(
        sdlop_x11.conn, X11_xcb_xkb_get_controls(sdlop_x11.conn, (xcb_xkb_device_spec_t)sdlop_x11.xkb_device_id), NULL);
    if (c) {
        sdlop.repeat_disabled = !(c->enabledControls & XCB_XKB_BOOL_CTRL_REPEAT_KEYS); /* xset r off */
        if (c->repeatDelay > 0 && c->repeatInterval > 0) {
            SDLOP_RawInputSetRepeatInfo(c->repeatDelay, c->repeatInterval);
        }
        free(c);
    }
}

 void x11_handle_xkb_event(xcb_generic_event_t *ev)
{
    /* every XKB event shares this header */
    struct {
        uint8_t response_type;
        uint8_t xkbType;
        uint16_t sequence;
        xcb_timestamp_t time;
        uint8_t deviceID;
    } *any = (void *)ev;
    if (any->deviceID != (uint8_t)sdlop_x11.xkb_device_id && sdlop_x11.xkb_device_id != XCB_XKB_ID_USE_CORE_KBD) {
        return;
    }
    switch (any->xkbType) {
    case XCB_XKB_STATE_NOTIFY: {
        xcb_xkb_state_notify_event_t *s = (xcb_xkb_state_notify_event_t *)ev;
        SDLOP_KeyboardUpdateXkbState(s->baseMods, s->latchedMods, s->lockedMods,
                                     (Uint32)s->baseGroup, (Uint32)s->latchedGroup, s->lockedGroup);
        break;
    }
    case XCB_XKB_NEW_KEYBOARD_NOTIFY: {
        xcb_xkb_new_keyboard_notify_event_t *nk = (xcb_xkb_new_keyboard_notify_event_t *)ev;
        if (nk->changed & XCB_XKB_NKN_DETAIL_KEYCODES) {
            sdlop_x11.keymap_dirty = true;
        }
        break;
    }
    case XCB_XKB_MAP_NOTIFY:
        sdlop_x11.keymap_dirty = true; /* coalesce: setxkbmap sends bursts */
        break;
    case XCB_XKB_CONTROLS_NOTIFY:
        x11_sync_repeat_info();
        break;
    default:
        break;
    }
}

 void x11_handle_key(const xcb_key_press_event_t *kev, bool down, bool from_im)
{
    SDL_Window *window = x11_window_from_xid(kev->event);
    (void)window;
    if (SDLOP_RawInputIsSource()) {
        return; /* SDLOP_RAW_INPUT: evdev delivers every key; never mix the two */
    }
    if (kev->detail < 8) {
        return;
    }
    if (!from_im && SDLOP_X11_XIM_FilterKey(kev)) {
        return; /* taken by the input method: no key event (stock) */
    }
    Uint16 evdev = (Uint16)(kev->detail - 8);
    SDL_Scancode sc = SDL_SCANCODE_UNKNOWN;
    if (evdev <= SDLOP_EVDEV_KEY_MAX) {
        sc = (SDL_Scancode)sdlop_evdev_to_scancode[evdev];
    }
    if (sc == SDL_SCANCODE_UNKNOWN) {
        return;
    }
    if (down && sdlop.keystate[sc]) {
        return; /* server autorepeat (detectable mode); repeats are client side */
    }
    if (!down && !sdlop_x11.detectable_repeat) {
        /* classic autorepeat: Release+Press with the same timestamp */
        xcb_generic_event_t *next = sdlop_x11.peeked ? sdlop_x11.peeked : X11_xcb_poll_for_event(sdlop_x11.conn);
        sdlop_x11.peeked = next;
        if (next && (next->response_type & 0x7f) == XCB_KEY_PRESS) {
            xcb_key_press_event_t *np = (xcb_key_press_event_t *)next;
            if (np->detail == kev->detail && np->time == kev->time && np->event == kev->event) {
                free(next);
                sdlop_x11.peeked = NULL;
                return; /* swallow both halves */
            }
        }
    }
    SDLOP_SendKeyboardKey(down, false, sc, evdev, SDLOP_MonotonicNS());
}

void SDLOP_X11_HandleKeyFromIM(const xcb_key_press_event_t *kev)
{
    x11_handle_key(kev, (kev->response_type & 0x7f) == XCB_KEY_PRESS, true);
}
