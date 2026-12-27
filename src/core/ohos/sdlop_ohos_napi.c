/*
  SDLop - HarmonyOS / OpenHarmony NAPI bridge and ArkUI input callbacks.

  Ported in shape from SDL3's src/core/openharmony/SDL_openharmony.c
  (libsdl-org/SDL#16281, zlib licensed), with three deliberate departures:

  - No prototype hijacking. Upstream's TakeOverUIAbility() replaces the
    UIAbility's own onForeground/onBackground/onDestroy with native functions, so
    an app that also needs them has to call through from C. Here the ArkTS side
    calls explicit exports instead (SDLopLifecycle), which composes with
    whatever the app's EntryAbility.ets already does.
  - Anything with a C API is not routed through here at all: system bars,
    keep-screen-on and window properties are OH_WindowManager_* calls in
    sdlop_ohos_window.c. What crosses this boundary is the soft keyboard (which
    has no NDK surface), IME text, ability lifecycle and the XComponent
    callbacks.
  - Every callback in this file runs on the ArkUI thread. The rule the platform
    docs state for OH_NativeXComponent_* ("上述接口不支持跨线程访问") is honoured
    by reading everything here and pushing plain data into SDLop's ring; no SDL
    call is made from this thread, exactly as in the Android backend where the
    JNI thread behaves the same way.

  Portions Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org> (SDL3).
  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include "../../video/ohos/sdlop_ohos_internal.h"

#include <arkui/ui_input_event.h>
#include <ace/xcomponent/native_interface_xcomponent.h>
#include <ace/xcomponent/native_xcomponent_key_event.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* hilog is deliberately not used: SDL_Log() already routes to it on this
 * platform (see src/SDL_Log.c) and costs no extra link dependency. */
#define SDLOP_OHOS_LOG(...) SDL_Log("SDLop/ohos: " __VA_ARGS__)

/* ------------------------------------------------------------------ */
/* Small NAPI helpers                                                  */
/* ------------------------------------------------------------------ */

static napi_value ohos_napi_string(napi_env env, const char *str)
{
    napi_value value = NULL;
    if (napi_create_string_utf8(env, str ? str : "", NAPI_AUTO_LENGTH, &value) != napi_ok) {
        return NULL;
    }
    return value;
}

static napi_value ohos_napi_int(napi_env env, int val)
{
    napi_value value = NULL;
    if (napi_create_int32(env, val, &value) != napi_ok) {
        return NULL;
    }
    return value;
}

static napi_value ohos_napi_bool(napi_env env, bool b)
{
    napi_value value = NULL;
    if (napi_get_boolean(env, b, &value) != napi_ok) {
        return NULL;
    }
    return value;
}

static napi_value ohos_napi_object(napi_env env)
{
    napi_value value = NULL;
    if (napi_create_object(env, &value) != napi_ok) {
        return NULL;
    }
    return value;
}

static void ohos_napi_set_field(napi_env env, napi_value obj, const char *name, napi_value value)
{
    if (obj && name) {
        napi_set_named_property(env, obj, name, value ? value : NULL);
    }
}

static napi_value ohos_napi_get_field(napi_env env, napi_value obj, const char *name)
{
    napi_value value = NULL;
    bool exists = false;
    if (!obj || napi_has_named_property(env, obj, name, &exists) != napi_ok || !exists) {
        return NULL;
    }
    if (napi_get_named_property(env, obj, name, &value) != napi_ok) {
        return NULL;
    }
    return value;
}

static int ohos_napi_get_int(napi_env env, napi_value value, int fallback)
{
    int out = fallback;
    if (value && napi_get_value_int32(env, value, &out) != napi_ok) {
        return fallback;
    }
    return out;
}

static napi_value ohos_napi_function(napi_env env, const char *name, napi_callback cb, void *userdata)
{
    napi_value value = NULL;
    if (napi_create_function(env, name, NAPI_AUTO_LENGTH, cb, userdata, &value) != napi_ok) {
        return NULL;
    }
    return value;
}

static void ohos_napi_call_method(napi_env env, napi_value obj, const char *method, int argc, napi_value *argv)
{
    napi_value fn = NULL;
    if (!obj || !method || napi_get_named_property(env, obj, method, &fn) != napi_ok || !fn) {
        return;
    }
    napi_value self = obj;
    napi_value result = NULL;
    napi_call_function(env, self, fn, (size_t)argc, argv, &result);
}

/* A UTF-8 copy of a JS string, SDL_free()-able; NULL on failure. */
static char *ohos_napi_to_utf8(napi_env env, napi_value value)
{
    size_t cap = 0;
    if (!value || napi_get_value_string_utf8(env, value, NULL, 0, &cap) != napi_ok) {
        return NULL;
    }
    char *out = (char *)malloc(cap + 1);
    if (!out) {
        return NULL;
    }
    size_t written = 0;
    if (napi_get_value_string_utf8(env, value, out, cap + 1, &written) != napi_ok) {
        free(out);
        return NULL;
    }
    out[written] = '\0';
    return out;
}

/* ------------------------------------------------------------------ */
/* Threadsafe calls into ArkTS                                         */
/* ------------------------------------------------------------------ */

typedef struct OhosJsFn
{
    napi_threadsafe_function tsfn;
} OhosJsFn;

static OhosJsFn show_keyboard_fn;   /* ime_controller.attach(true, ...) */
static OhosJsFn hide_keyboard_fn;   /* ime_controller.hideTextInput() */

static napi_ref ability_ref;
static napi_ref ime_controller_ref;
static napi_ref on_insert_text_ref;
static napi_ref on_delete_left_ref;
static bool arkts_objects_valid;

/* ------------------------------------------------------------------ */
/* XComponent callbacks (ArkUI thread)                                  */
/* ------------------------------------------------------------------ */

static int ohos_touch_action(OH_NativeXComponent_TouchEventType type)
{
    switch (type) {
    case OH_NATIVEXCOMPONENT_DOWN:   return SDLOP_OHOS_ACT_DOWN;
    case OH_NATIVEXCOMPONENT_UP:     return SDLOP_OHOS_ACT_UP;
    case OH_NATIVEXCOMPONENT_MOVE:   return SDLOP_OHOS_ACT_MOVE;
    case OH_NATIVEXCOMPONENT_CANCEL: return SDLOP_OHOS_ACT_CANCEL;
    default:                         return SDLOP_OHOS_ACT_NONE;
    }
}

static void ohos_xcomponent_size(OH_NativeXComponent *component, void *window, uint64_t *w, uint64_t *h)
{
    *w = 0;
    *h = 0;
    if (OH_NativeXComponent_GetXComponentSize(component, window, w, h) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        *w = 0;
        *h = 0;
    }
}

static void SDL_OnSurfaceCreated(OH_NativeXComponent *component, void *window)
{
    uint64_t w = 0, h = 0;
    ohos_xcomponent_size(component, window, &w, &h);
    sdlop_ohos.xcomponent = component;
    /* Runtime first: AttachSurface locks window_mutex, and although the
     * mutex is statically initialized (so locking is safe regardless), the
     * ring and eventfd only exist after this. The app thread may not have
     * reached ohos_Init yet - this callback may be the first init. */
    SDLOP_OHOS_InitRuntime();
    if (!SDLOP_OHOS_AttachSurface((OHNativeWindow *)window)) {
        SDLOP_OHOS_LOG("OnSurfaceCreated: could not reference the native window");
    }

    SDLOP_OhosEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDLOP_OHOS_EVENT_SURFACE_CREATED;
    ev.data1 = (int32_t)w;
    ev.data2 = (int32_t)h;
    SDLOP_OHOS_PushEvent(&ev);

    SDLOP_OHOS_LaunchApp();
}

static void SDL_OnSurfaceChanged(OH_NativeXComponent *component, void *window)
{
    uint64_t w = 0, h = 0;
    ohos_xcomponent_size(component, window, &w, &h);
    /* Idempotent: CREATED normally ran this first, but a CHANGED must
     * never lock or push into a half-initialized runtime either. */
    SDLOP_OHOS_InitRuntime();
    if (!SDLOP_OHOS_AttachSurface((OHNativeWindow *)window)) {
        return;
    }
    SDLOP_OhosEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDLOP_OHOS_EVENT_SURFACE_CHANGED;
    ev.data1 = (int32_t)w;
    ev.data2 = (int32_t)h;
    SDLOP_OHOS_PushEvent(&ev);
}

static void SDL_OnSurfaceDestroyed(OH_NativeXComponent *component, void *window)
{
    (void)component; (void)window;
    /* Defensive like CREATED/CHANGED: DetachSurface locks window_mutex,
     * so never run it against a half-initialized runtime. */
    SDLOP_OHOS_InitRuntime();
    SDLOP_OhosEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDLOP_OHOS_EVENT_SURFACE_DESTROYED;
    SDLOP_OHOS_PushEvent(&ev);
    /* Order matters: the event is queued while the window is still referenced,
     * so the application thread's RefreshWindowSurface sees the same object the
     * EGL/Vulkan layers were using, and the shared reference drops after. */
    SDLOP_OHOS_DetachSurface();
}

static void SDL_DispatchTouchEvent(OH_NativeXComponent *component, void *window)
{
    OH_NativeXComponent_TouchEvent touch;
    memset(&touch, 0, sizeof(touch));
    if (OH_NativeXComponent_GetTouchEvent(component, window, &touch) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        return;
    }
    /* One ring event per point: ArkUI reports the whole gesture's point list on
     * every callback, and SDL's FINGER_* events are per finger. The action comes
     * from each point's own type, not the event's, so a second finger landing
     * does not rewrite the first finger's state. */
    for (uint32_t i = 0; i < touch.numPoints; i++) {
        const OH_NativeXComponent_TouchPoint *pt = &touch.touchPoints[i];
        const int action = ohos_touch_action(pt->type);
        if (action == SDLOP_OHOS_ACT_NONE) {
            continue; /* unknown touch type: drop the point - inventing a CANCEL for it would cancel live fingers */
        }
        SDLOP_OhosEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = SDLOP_OHOS_EVENT_TOUCH;
        ev.action = action;
        ev.pointer_id = pt->id;
        /* x/y are component-relative in logical units; sdlop_ohos.c normalises
         * them against the window's logical size (screenX/screenY are display
         * coordinates and not what SDL_Window wants). */
        ev.x = pt->x;
        ev.y = pt->y;
        /* OH gives contact area and force; force is 0 on most touchscreens, so
         * fall back to a full press for anything but a cancel. */
        ev.pressure = pt->force > 0.0f ? pt->force : (pt->type == OH_NATIVEXCOMPONENT_UP || pt->type == OH_NATIVEXCOMPONENT_CANCEL ? 0.0f : 1.0f);
        SDLOP_OHOS_PushEvent(&ev);
    }
}

static int ohos_mouse_action(OH_NativeXComponent_MouseEventAction action)
{
    switch (action) {
    case OH_NATIVEXCOMPONENT_MOUSE_PRESS:   return SDLOP_OHOS_ACT_BUTTON_PRESS;
    case OH_NATIVEXCOMPONENT_MOUSE_RELEASE: return SDLOP_OHOS_ACT_BUTTON_RELEASE;
    case OH_NATIVEXCOMPONENT_MOUSE_MOVE:    return SDLOP_OHOS_ACT_MOVE;
    case OH_NATIVEXCOMPONENT_MOUSE_CANCEL:  return SDLOP_OHOS_ACT_CANCEL;
    default:                                return SDLOP_OHOS_ACT_NONE;
    }
}

static void SDL_DispatchMouseEvent(OH_NativeXComponent *component, void *window)
{
    OH_NativeXComponent_MouseEvent mouse;
    memset(&mouse, 0, sizeof(mouse));
    if (OH_NativeXComponent_GetMouseEvent(component, window, &mouse) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        return;
    }
    if (mouse.action == OH_NATIVEXCOMPONENT_MOUSE_NONE) {
        return; /* nothing changed */
    }
    SDLOP_OhosEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDLOP_OHOS_EVENT_MOUSE;
    ev.action = ohos_mouse_action(mouse.action);
    ev.data1 = (int32_t)mouse.button;
    ev.x = mouse.x;
    ev.y = mouse.y;
    SDLOP_OHOS_PushEvent(&ev);
}

static void SDL_DispatchHoverEvent(OH_NativeXComponent *component, bool isHover)
{
    (void)component;
    /* The hover callback carries no coordinates (the platform docs are explicit
     * about that), so it can only open and close the hover state; positions come
     * from the mouse-move path. */
    SDLOP_OhosEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDLOP_OHOS_EVENT_MOUSE;
    ev.action = isHover ? SDLOP_OHOS_ACT_HOVER_ENTER : SDLOP_OHOS_ACT_HOVER_LEAVE;
    ev.x = SDLOP_NO_POS; /* sdlop_ohos.c keeps the last position */
    ev.y = SDLOP_NO_POS;
    SDLOP_OHOS_PushEvent(&ev);
}

static void SDL_DispatchKeyEvent(OH_NativeXComponent *component, void *window)
{
    OH_NativeXComponent_KeyEvent *keyEvent = NULL;
    if (OH_NativeXComponent_GetKeyEvent(component, &keyEvent) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS || !keyEvent) {
        return;
    }
    OH_NativeXComponent_KeyAction action = OH_NATIVEXCOMPONENT_KEY_ACTION_UNKNOWN;
    OH_NativeXComponent_KeyCode code = KEY_UNKNOWN;
    OH_NativeXComponent_EventSourceType source = OH_NATIVEXCOMPONENT_SOURCE_TYPE_UNKNOWN;
    (void)OH_NativeXComponent_GetKeyEventAction(keyEvent, &action);
    (void)OH_NativeXComponent_GetKeyEventCode(keyEvent, &code);
    (void)OH_NativeXComponent_GetKeyEventSourceType(keyEvent, &source);

    /* The XComponent key callback also fires for the soft keyboard's own keys,
     * which would duplicate the text the IME controller commits, so only the
     * keyboard source is turned into key events. The event-source enum has no
     * separate dead-key/peaking value (unlike ArkUI's own key-source enum), and
     * what a firmware reports for a hardware keyboard on a 2-in-1 when the
     * on-screen panel is also open is a device question - if keys go missing in
     * practice, OH_NATIVEXCOMPONENT_SOURCE_TYPE_UNKNOWN has to be admitted too,
     * with the IME-commit path then needing de-duplication. */
    if (source != OH_NATIVEXCOMPONENT_SOURCE_TYPE_KEYBOARD) {
        return;
    }

    SDLOP_OhosEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDLOP_OHOS_EVENT_KEY;
    ev.down = (action == OH_NATIVEXCOMPONENT_KEY_ACTION_DOWN);
    ev.data1 = (int32_t)code;
    /* No repeat bit: this NDK's OH_NativeXComponent_KeyAction is only
     * DOWN/UP (+UNKNOWN), and ArkUI delivers a repeated DOWN/UP pair for a held
     * key rather than a long-press action. SDL apps that distinguish press from
     * repeat therefore see every key-down as fresh, which is what upstream's
     * OpenHarmony backend does too; verifying whether the repeats arrive at all
     * (and whether they carry distinct timestamps) is a device task. */
    ev.data2 = 0;
    /* ev.timestamp_ns stays 0, here and in the touch/mouse dispatchers:
     * the OH timestamps (GetKeyEventTimestamp, TouchPoint/TouchEvent
     * timeStamp, MouseEvent::timestamp) have no documented unit or epoch
     * in the SDK headers or the Huawei API docs, so trusting them as SDL
     * nanoseconds would be a guess. ohos_Handle* stamps with
     * SDLOP_MonotonicNS() instead, the fallback touch/mouse always took;
     * keys were the inconsistent ones. Device check before ever wiring
     * them: compare raw values against a monotonic clock. */
    SDLOP_OHOS_PushEvent(&ev);
}

static void SDL_DispatchFocus(OH_NativeXComponent *component, void *window)
{
    (void)component; (void)window;
    SDLOP_OhosEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDLOP_OHOS_EVENT_FOCUS_GAINED;
    SDLOP_OHOS_PushEvent(&ev);
}

static void SDL_DispatchBlur(OH_NativeXComponent *component, void *window)
{
    (void)component; (void)window;
    SDLOP_OhosEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDLOP_OHOS_EVENT_FOCUS_LOST;
    SDLOP_OHOS_PushEvent(&ev);
}

/* Wheel/trackpad scroll. The XComponent mouse callback does not report axes at
 * all on this platform, so this is the only way to get one without the
 * multimodal-input injectors (which need a system permission). */
static void SDL_DispatchUIInputEvent(OH_NativeXComponent *component, ArkUI_UIInputEvent *event, ArkUI_UIInputEvent_Type type)
{
    (void)component;
    if (!event || type != ARKUI_UIINPUTEVENT_TYPE_AXIS) {
        return;
    }
    const double vertical = OH_ArkUI_AxisEvent_GetVerticalAxisValue(event);
    const double horizontal = OH_ArkUI_AxisEvent_GetHorizontalAxisValue(event);
    if (vertical == 0.0 && horizontal == 0.0) {
        return;
    }
    SDLOP_OhosEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDLOP_OHOS_EVENT_WHEEL;
    /* SDL's wheel vector is (horizontal, vertical); ArkUI's axis values are
     * already per-step deltas, and its vertical sign convention matches SDL's
     * "positive scrolls away from the user". */
    ev.x = (float)horizontal;
    ev.y = (float)vertical;
    SDLOP_OHOS_PushEvent(&ev);
}

/* ------------------------------------------------------------------ */
/* ArkTS -> native entry points                                        */
/* ------------------------------------------------------------------ */

#define SDL_JS_ENTRY(expected)                                                        \
    napi_value argv[expected];                                                        \
    size_t argc = expected;                                                           \
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok) {            \
        return NULL;                                                                  \
    }                                                                                 \
    if (argc < (size_t)(expected)) {                                                  \
        return NULL;                                                                  \
    }

/* IME commit. Split into ring events of SDLOP_OHOS_TEXT_MAX bytes at UTF-8
 * boundaries, because the ring element is fixed-size. */
static napi_value SDL_JS_OnInsertText(napi_env env, napi_callback_info info)
{
    SDL_JS_ENTRY(1);
    char *utf8 = ohos_napi_to_utf8(env, argv[0]);
    if (!utf8) {
        return NULL;
    }
    const size_t len = strlen(utf8);
    size_t i = 0;
    do {
        size_t take = len - i;
        if (take > SDLOP_OHOS_TEXT_MAX) {
            take = SDLOP_OHOS_TEXT_MAX;
            /* Never cut a multi-byte sequence: step back over continuation
             * bytes (10xxxxxx). */
            while (take > 0 && ((unsigned char)utf8[i + take] & 0xC0) == 0x80) {
                take--;
            }
        }
        SDLOP_OhosEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = SDLOP_OHOS_EVENT_TEXT;
        memcpy(ev.text, utf8 + i, take);
        ev.text[take] = '\0';
        SDLOP_OHOS_PushEvent(&ev);
        i += take;
    } while (i < len);
    free(utf8);
    return NULL;
}

/* Backspace from the soft keyboard arrives as a count of deletions. */
static napi_value SDL_JS_OnDeleteLeft(napi_env env, napi_callback_info info)
{
    SDL_JS_ENTRY(1);
    const int total = ohos_napi_get_int(env, argv[0], 0);
    for (int i = 0; i < total; i++) {
        SDLOP_OhosEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = SDLOP_OHOS_EVENT_KEY;
        ev.data1 = (int32_t)KEY_DEL;
        for (int pass = 0; pass < 2; pass++) {
            ev.down = (pass == 0);
            SDLOP_OHOS_PushEvent(&ev);
        }
    }
    return NULL;
}

/* Ability lifecycle, called by the app's EntryAbility (see the template in
 * docs/harmonyos-status.md). Explicit calls rather than upstream's prototype
 * replacement, so an app that already has these hooks keeps working. */
static napi_value SDL_JS_OnLifecycle(napi_env env, napi_callback_info info)
{
    SDL_JS_ENTRY(1);
    const SDLOP_OhosEventType map[] = {
        SDLOP_OHOS_EVENT_FOREGROUND, SDLOP_OHOS_EVENT_BACKGROUND, SDLOP_OHOS_EVENT_DESTROY,
        SDLOP_OHOS_EVENT_LOW_MEMORY, SDLOP_OHOS_EVENT_FOCUS_GAINED, SDLOP_OHOS_EVENT_FOCUS_LOST
    };
    const int which = ohos_napi_get_int(env, argv[0], -1);
    if (which < 0 || (size_t)which >= SDL_arraysize(map)) {
        return NULL;
    }
    SDLOP_OhosEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = map[which];
    SDLOP_OHOS_PushEvent(&ev);
    if (map[which] == SDLOP_OHOS_EVENT_DESTROY) {
        atomic_store_explicit(&sdlop_ohos.shutting_down, true, memory_order_release);
    }
    return NULL;
}

/* The window id, for the OH_WindowManager_* calls that need it. Reported by the
 * ArkTS side from window.getWindowProperties().id; SDL3 has no equivalent C path
 * (it calls back into JS for the same reason it hijacks the prototype). */
static napi_value SDL_JS_OnWindowId(napi_env env, napi_callback_info info)
{
    SDL_JS_ENTRY(1);
    SDLOP_OHOS_SetWindowId(ohos_napi_get_int(env, argv[0], 0));
    return NULL;
}

/* ime_controller.attach()/hideTextInput(), run on the ArkTS thread. */
static napi_value SDL_JS_AttachKeyboardResult(napi_env env, napi_callback_info info);

static void CallJSShowScreenKeyboard(napi_env env, napi_value js_callback, void *context, void *userdata)
{
    (void)js_callback; (void)context;
    int *types = (int *)userdata;
    napi_value ime = NULL;
    if (napi_get_reference_value(env, ime_controller_ref, &ime) != napi_ok || !ime) {
        free(types);
        return;
    }
    napi_value input_attribute = ohos_napi_object(env);
    ohos_napi_set_field(env, input_attribute, "textInputType", ohos_napi_int(env, types[0]));
    ohos_napi_set_field(env, input_attribute, "capitalizeMode", ohos_napi_int(env, types[1]));
    /* enterKeyType UNSPECIFIED: SDL has no request that maps to the platform's
     * Done/Next/Search variants without a text-input property of its own. */
    ohos_napi_set_field(env, input_attribute, "enterKeyType", ohos_napi_int(env, 0));
    napi_value attach_params = ohos_napi_object(env);
    ohos_napi_set_field(env, attach_params, "inputAttribute", input_attribute);

    /* The listeners are attached in the completion callback, as upstream does:
     * attach() has not taken the panel over until it finishes, and 'on' before
     * that is silently dropped. */
    napi_value args[] = {
        ohos_napi_bool(env, true),
        attach_params,
        ohos_napi_function(env, "SDLopKeyboardAttached", SDL_JS_AttachKeyboardResult, NULL)
    };
    ohos_napi_call_method(env, ime, "attach", SDL_arraysize(args), args);
    free(types);
}

static napi_value SDL_JS_AttachKeyboardResult(napi_env env, napi_callback_info info)
{
    (void)info;
    napi_value ime = NULL;
    if (napi_get_reference_value(env, ime_controller_ref, &ime) != napi_ok || !ime) {
        return NULL;
    }
    napi_value cb_insert = NULL;
    napi_get_reference_value(env, on_insert_text_ref, &cb_insert);
    napi_value cb_delete = NULL;
    napi_get_reference_value(env, on_delete_left_ref, &cb_delete);

    napi_value on_insert[] = { ohos_napi_string(env, "insertText"), cb_insert };
    ohos_napi_call_method(env, ime, "on", SDL_arraysize(on_insert), on_insert);
    napi_value on_delete[] = { ohos_napi_string(env, "deleteLeft"), cb_delete };
    ohos_napi_call_method(env, ime, "on", SDL_arraysize(on_delete), on_delete);

    /* The panel is up. This flag is a plain atomic in shared state, so no ring
     * event is needed: ohos_ScreenKeyboardShown() reads it from the application
     * thread. */
    atomic_store_explicit(&sdlop_ohos.screen_keyboard_shown, true, memory_order_release);
    return NULL;
}

static void CallJSHideScreenKeyboard(napi_env env, napi_value js_callback, void *context, void *userdata)
{
    (void)js_callback; (void)context; (void)userdata;
    napi_value ime = NULL;
    if (napi_get_reference_value(env, ime_controller_ref, &ime) != napi_ok || !ime) {
        return;
    }
    napi_value args[] = { ohos_napi_function(env, "SDLopKeyboardHidden", NULL, NULL) };
    ohos_napi_call_method(env, ime, "hideTextInput", SDL_arraysize(args), args);
}

/* ArkTS hands over the objects this file needs, in the same order SDL3's
 * provideArkTSObjects does, so one EntryAbility.ets serves both libraries. */
static napi_value SDL_JS_ProvideArkTSObjects(napi_env env, napi_callback_info info)
{
    SDL_JS_ENTRY(5);
    if (arkts_objects_valid) {
        return NULL; /* documented as a one-shot; a second call means the script is confused */
    }
    napi_create_reference(env, argv[0], 1, &ability_ref);
    /* argv[1] (abilityManager) and argv[2] (i18n) and argv[3] (pointer) are not
     * used yet: SDLop's locale and pointer-style work is not in this milestone,
     * and taking references to them without a consumer would only be noise. */
    napi_create_reference(env, argv[4], 1, &ime_controller_ref);

    napi_value insert_cb = ohos_napi_function(env, "SDLopOnInsertText", SDL_JS_OnInsertText, NULL);
    napi_value delete_cb = ohos_napi_function(env, "SDLopOnDeleteLeft", SDL_JS_OnDeleteLeft, NULL);
    napi_create_reference(env, insert_cb, 1, &on_insert_text_ref);
    napi_create_reference(env, delete_cb, 1, &on_delete_left_ref);

    if (napi_create_threadsafe_function(env, NULL, NULL, ohos_napi_string(env, "SDLopShowKeyboard"), 0, 1,
                                        NULL, NULL, NULL, CallJSShowScreenKeyboard,
                                        &show_keyboard_fn.tsfn) != napi_ok) {
        show_keyboard_fn.tsfn = NULL;
    }
    if (napi_create_threadsafe_function(env, NULL, NULL, ohos_napi_string(env, "SDLopHideKeyboard"), 0, 1,
                                        NULL, NULL, NULL, CallJSHideScreenKeyboard,
                                        &hide_keyboard_fn.tsfn) != napi_ok) {
        hide_keyboard_fn.tsfn = NULL;
    }
    arkts_objects_valid = true;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Screen keyboard, application-thread side                            */
/* ------------------------------------------------------------------ */

bool SDLOP_OHOS_ShowScreenKeyboard(int input_type, int cap_type)
{
    if (!show_keyboard_fn.tsfn) {
        return SDL_SetError("ohos: soft keyboard unavailable - provideArkTSObjects() has not run, so the "
                            "ArkTS side has not passed its inputMethod controller");
    }
    int *types = (int *)malloc(2 * sizeof(int));
    if (!types) {
        return SDL_OutOfMemory();
    }
    types[0] = input_type;
    types[1] = cap_type;
    if (napi_call_threadsafe_function(show_keyboard_fn.tsfn, types, napi_tsfn_nonblocking) != napi_ok) {
        free(types);
        return SDL_SetError("ohos: could not queue the keyboard request");
    }
    return true;
}

void SDLOP_OHOS_HideScreenKeyboard(void)
{
    if (hide_keyboard_fn.tsfn) {
        napi_call_threadsafe_function(hide_keyboard_fn.tsfn, NULL, napi_tsfn_nonblocking);
    }
}

/* ------------------------------------------------------------------ */
/* Application thread launch                                          */
/* ------------------------------------------------------------------ */

/* The main module (src/main/ohos) registers the entry point; the video driver
 * must not know what SDL_main looks like. Until that module exists an app starts
 * its own thread and this stays a no-op, which is why it is not a failure. */
static int (*ohos_app_entry)(int argc, char **argv);
static int ohos_app_argc;
static char **ohos_app_argv;

void SDLOP_OHOS_SetAppEntry(int (*fn)(int, char **), int argc, char **argv)
{
    ohos_app_entry = fn;
    ohos_app_argc = argc;
    ohos_app_argv = argv;
}

static void *ohos_app_thread(void *userdata)
{
    int (*fn)(int, char **) = (int (*)(int, char **))userdata;
    (void)fn(ohos_app_argc, ohos_app_argv);
    /* Returning from SDL_main must not return into ArkTS: the runtime has no
     * idea what to do with the value and the process dies badly (PvZ-Portable
     * PR #509). The destroy event / SDLOP_SendQuitEvent path is the clean exit,
     * so park here instead of unwinding through a NAPI frame. */
    for (;;) {
        sleep(3600);
    }
    return NULL;
}

void SDLOP_OHOS_LaunchApp(void)
{
    if (!ohos_app_entry) {
        return;
    }
    if (atomic_exchange_explicit(&sdlop_ohos.main_started, true, memory_order_acq_rel)) {
        return; /* one app thread per process, whatever the page does later */
    }
    pthread_t thread;
    if (pthread_create(&thread, NULL, ohos_app_thread, (void *)ohos_app_entry) != 0) {
        atomic_store_explicit(&sdlop_ohos.main_started, false, memory_order_release);
        SDLOP_OHOS_LOG("could not start the application thread");
        return;
    }
    pthread_detach(thread);
}

/* ------------------------------------------------------------------ */
/* Module registration                                                */
/* ------------------------------------------------------------------ */

static napi_value SDL_Init_Native_Interfaces(napi_env env, napi_value exports)
{
    napi_property_descriptor desc[] = {
        { "provideArkTSObjects", NULL, SDL_JS_ProvideArkTSObjects, NULL, NULL, NULL, napi_default, NULL },
        { "onLifecycle", NULL, SDL_JS_OnLifecycle, NULL, NULL, NULL, napi_default, NULL },
        { "onWindowId", NULL, SDL_JS_OnWindowId, NULL, NULL, NULL, napi_default, NULL },
    };
    napi_define_properties(env, exports, SDL_arraysize(desc), desc);

    /* The XComponent is not a module property of ours to create: ArkTS instantiates
     * it and hands its native handle over as OH_NATIVE_XCOMPONENT_OBJ on the
     * exports object of the call that loads the component. If it is absent the app
     * has no XComponent in its page, and there is nothing to wire. */
    napi_value xcompobj = ohos_napi_get_field(env, exports, OH_NATIVE_XCOMPONENT_OBJ);
    if (!xcompobj) {
        return exports;
    }
    OH_NativeXComponent *component = NULL;
    if (napi_unwrap(env, xcompobj, (void **)&component) != napi_ok || !component) {
        SDLOP_OHOS_LOG("could not unwrap the XComponent (OH_NATIVE_XCOMPONENT_OBJ is not a native handle)");
        return exports;
    }

    /* These structs must outlive the call: RegisterCallback stores the pointer and
     * does not copy it (upstream's comment says the same, and getting it wrong
     * shows up as an app that never receives a surface). */
    static OH_NativeXComponent_Callback callbacks = {
        .OnSurfaceCreated = SDL_OnSurfaceCreated,
        .OnSurfaceChanged = SDL_OnSurfaceChanged,
        .OnSurfaceDestroyed = SDL_OnSurfaceDestroyed,
        .DispatchTouchEvent = SDL_DispatchTouchEvent
    };
    OH_NativeXComponent_RegisterCallback(component, &callbacks);

    static OH_NativeXComponent_MouseEvent_Callback mouse_callbacks = {
        .DispatchMouseEvent = SDL_DispatchMouseEvent,
        .DispatchHoverEvent = SDL_DispatchHoverEvent
    };
    OH_NativeXComponent_RegisterMouseEventCallback(component, &mouse_callbacks);

    OH_NativeXComponent_RegisterFocusEventCallback(component, SDL_DispatchFocus);
    OH_NativeXComponent_RegisterBlurEventCallback(component, SDL_DispatchBlur);
    OH_NativeXComponent_RegisterKeyEventCallback(component, SDL_DispatchKeyEvent);

    /* AXIS is the only UIInputEvent type the XComponent callback delivers, so the
     * wheel has to come this way (touch, mouse and key have their own slots). */
    OH_NativeXComponent_RegisterUIInputEventCallback(component, SDL_DispatchUIInputEvent,
                                                    ARKUI_UIINPUTEVENT_TYPE_AXIS);

    /* Without this the XComponent swallows nothing and the soft keyboard never
     * appears for the component: the flag is what tells ArkUI the node wants text
     * input. Paired with StartTextInput in sdlop_ohos.c. */
    OH_NativeXComponent_SetNeedSoftKeyboard(component, true);
    return exports;
}

/* The module name must match what the ArkTS side imports - libSDL3.so for the
 * drop-in build, which registers as "SDL3" (and is why an application written
 * against upstream SDL3's HarmonyOS template loads SDLop unchanged). */
#ifndef SDLOP_OHOS_NAPI_MODULE_NAME
#define SDLOP_OHOS_NAPI_MODULE_NAME "SDL3"
#endif

__attribute__((constructor)) static void SDL_RegisterNativeInterfaces(void)
{
    static napi_module module = {
        .nm_version = 1,
        .nm_flags = 0,
        .nm_filename = NULL,
        .nm_register_func = SDL_Init_Native_Interfaces,
        .nm_modname = SDLOP_OHOS_NAPI_MODULE_NAME,
        .nm_priv = NULL,
        .reserved = { 0 },
    };
    napi_module_register(&module);
}
