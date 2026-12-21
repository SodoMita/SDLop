/* SDLop - public event API (SDL_events.h): pump/peek/poll/wait.
   Split from SDL_events.c at its section banners. */
#include "internal/sdlop_events_internal.h"

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void SDL_PumpEvents(void)
{
    if (!SDLOP_IsMainThread()) {
        return; /* SDL3: only the main thread pumps */
    }
    /* Event watches can call public event APIs. Nested backend/raw pumping
     * would reorder the outer event and can invalidate an in-progress input
     * recovery snapshot. Only the outermost pump advances producers. */
    static bool pumping;
    if (pumping) {
        return;
    }
    pumping = true;
    SDLOP_FreeTemporaryMemory(); /* memory of previously polled events */
    run_main_callbacks(false);

    /* 1. drain raw input ring -> SDL events. The ring is fed by the evdev
     * worker on Linux and by the Raw Input worker on Windows (both opt-in
     * there); with neither running this is a no-op. */
    SDLOP_RawInputPump();
    SDLOP_DBus_Pump(); /* session bus signals (theme changes, portal replies) */

    /* 2. poll evdev joysticks/gamepads for state changes and hotplug */
    SDLOP_JoystickPump();

    /* 3. drain window system (non-blocking) */
    if (sdlop.video) {
        sdlop.video->PumpEvents(sdlop.video, -1);
        SDLOP_UpdateCursorAnimation();
        for (SDL_Window *w = sdlop.windows; w; w = w->next) {
            if (w->gl_resize_pending) {
                w->gl_resize_pending = false;
                SDLOP_GL_NotifyWindowResized(w);
            }
        }
    }

#if SDLOP_WEB
    /* the web build has no timer thread: SDL_AddTimer() callbacks fire here,
     * once per pump (i.e. once per frame in a callback-model app) */
    SDLOP_WebPumpTimers();
#endif

    /* Sensors, at the end like SDL3 (SDL_PumpEventMaintenance runs after the
     * video pump and calls SDL_UpdateSensors unless SDL_HINT_AUTO_UPDATE_SENSORS
     * says otherwise). The web backend is the one that needs it: its driver
     * publishes the reading the page handed over only when Update() is called,
     * exactly like SDL3's emscripten backend. Checked cheaply first, so an app
     * that never initializes sensors does not pay for a hint lookup. */
    if (SDL_WasInit(SDL_INIT_SENSOR) && SDL_GetHintBoolean(SDL_HINT_AUTO_UPDATE_SENSORS, true)) {
        SDL_UpdateSensors();
    }

    /* 4. events pushed by other threads */
    merge_side_queue();
    pumping = false;
}

int SDL_PeepEvents(SDL_Event *events, int numevents, SDL_EventAction action, Uint32 minType, Uint32 maxType)
{
    if (action == SDL_ADDEVENT) {
        if (!events) {
            return SDL_InvalidParamError("events"), -1;
        }
        int used = 0;
        for (int i = 0; i < numevents; i++) {
            SDL_Event *e = &events[i];
            if (!e->common.timestamp) {
                e->common.timestamp = SDL_GetTicksNS();
            }
            bool ok = SDLOP_IsMainThread() ? queue_add(e) : side_push(e);
            if (!ok) {
                break;
            }
            used++;
        }
        return used;
    }

    merge_side_queue();
    int used = 0;
    for (Uint32 i = queue_tail; i != queue_head && (!events || used < numevents);) {
        SDLOP_EventSlot *slot = slot_at(i);
        Uint32 type = slot->event.type;
        if (type >= minType && type <= maxType) {
            if (events) {
                events[used] = slot->event;
                if (action == SDL_GETEVENT) {
                    release_slot(slot);
                    if (i == queue_tail) {
                        queue_tail++;
                        i++;
                    } else {
                        /* SDL3 returns pointers that stay valid until the next
                         * pump; a mid-queue cut moves slots, so give text a
                         * stable home in a small rotating buffer */
                        static char textcopies[8][SDLOP_TEXT_SIZE];
                        static unsigned textidx;
                        if (type == SDL_EVENT_TEXT_INPUT && events[used].text.text) {
                            char *dst = textcopies[textidx++ & 7];
                            SDL_strlcpy(dst, events[used].text.text, SDLOP_TEXT_SIZE);
                            events[used].text.text = dst;
                        }
                        queue_cut(i);
                    }
                    used++;
                    continue;
                }
            }
            used++;
        }
        i++;
    }
    return used;
}

bool SDL_HasEvent(Uint32 type)
{
    return SDL_HasEvents(type, type);
}

bool SDL_HasEvents(Uint32 minType, Uint32 maxType)
{
    merge_side_queue();
    for (Uint32 i = queue_tail; i != queue_head; i++) {
        Uint32 type = slot_at(i)->event.type;
        if (type >= minType && type <= maxType) {
            return true;
        }
    }
    return false;
}

void SDL_FlushEvent(Uint32 type)
{
    SDL_FlushEvents(type, type);
}

void SDL_FlushEvents(Uint32 minType, Uint32 maxType)
{
    merge_side_queue();
    /* compact queue, dropping matching events */
    Uint32 keep = queue_tail;
    for (Uint32 i = queue_tail; i != queue_head; i++) {
        SDLOP_EventSlot *src = slot_at(i);
        if (src->event.type >= minType && src->event.type <= maxType) {
            release_slot(src); /* drop */
            continue;
        }
        if (keep != i) {
            SDLOP_EventSlot *dst = slot_at(keep);
            *dst = *src;
            if (dst->event.type == SDL_EVENT_TEXT_INPUT && src->event.text.text == src->textbuf) {
                dst->event.text.text = dst->textbuf;
            }
        }
        keep++;
    }
    queue_head = keep;
}

static bool poll_queue(SDL_Event *event)
{
    if (queue_tail == queue_head) {
        merge_side_queue();
        if (queue_tail == queue_head) {
            return false;
        }
    }
    if (event) {
        SDLOP_EventSlot *slot = slot_at(queue_tail);
        *event = slot->event;
        release_slot(slot);
        queue_tail++;
    }
    return true;
}

bool SDL_PollEvent(SDL_Event *event)
{
    if (poll_queue(event)) {
        return true;
    }
    /* SDL3 pumps on every poll; pumping once the queue has drained is
     * equivalent for `while (SDL_PollEvent(&e))` loops and keeps the
     * per-event cost of a full queue at a plain ring read */
    SDL_PumpEvents();
    return poll_queue(event);
}

bool SDL_WaitEventTimeout(SDL_Event *event, Sint32 timeoutMS)
{
    const Uint64 deadline = (timeoutMS < 0) ? 0 : SDL_GetTicks() + (Uint64)timeoutMS;

    for (;;) {
        SDL_PumpEvents();
        if (poll_queue(event)) {
            return true;
        }
        if (timeoutMS >= 0 && SDL_GetTicks() >= deadline) {
            return false;
        }

        /* Wait for activity on the raw-input / cross-thread wake fd and/or
         * the window system fd. Small caps keep key-repeat timing accurate. */
        int wait_ms = 10;
        if (timeoutMS >= 0) {
            Sint64 left = (Sint64)(deadline - SDL_GetTicks());
            if (left <= 0) {
                continue; /* re-checks queue, then returns false */
            }
            if (left < wait_ms) {
                wait_ms = (int)left;
            }
        }

        int video_fd = sdlop.video ? sdlop.video->GetEventFD(sdlop.video) : -1;
#ifdef _WIN32
        /* Win32 has no pollable fds, but it does have waitable objects: block
         * on the wake event and on this thread's input queue. Sleep()ing here
         * instead would wake 64-100 times a second while idle and pick input
         * up a whole tick late. MWMO_INPUTAVAILABLE returns for messages
         * already in the queue that PeekMessage would find, so this cannot
         * miss input that arrived before the wait. A cross-thread
         * SDL_PushEvent signals the same event, so it wakes the waiter
         * immediately instead of after the sleep. */
        (void)video_fd;
        const HANDLE wake_handle = (HANDLE)sdlop.wake_handle;
        MsgWaitForMultipleObjectsEx(wake_handle ? 1 : 0, &wake_handle, (DWORD)wait_ms,
                                    QS_ALLINPUT, MWMO_INPUTAVAILABLE);
#else
        const int dbus_fd = SDLOP_DBus_GetFD(); /* theme changes, portal replies */
        /* Device fds plus the evdev backend's inotify hotplug fd. */
        int joy_fds[SDLOP_JOYSTICK_MAX_WAIT_FDS];
        int num_joy = SDLOP_JoystickGetEventFDs(joy_fds, (int)SDL_arraysize(joy_fds));
        struct pollfd pfds[SDLOP_JOYSTICK_MAX_WAIT_FDS + 3]; /* wake + video + dbus + joystick/hotplug fds */
        int nfds = 0;
        int wake_index = -1;
        if (sdlop.wake_fd >= 0) {
            wake_index = nfds;
            pfds[nfds].fd = sdlop.wake_fd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }
        if (video_fd >= 0) {
            pfds[nfds].fd = video_fd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }
        if (dbus_fd >= 0) {
            pfds[nfds].fd = dbus_fd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }
        for (int i = 0; i < num_joy && nfds < (int)SDL_arraysize(pfds); ++i) {
            pfds[nfds].fd = joy_fds[i];
            pfds[nfds].events = POLLIN;
            nfds++;
        }
        if (nfds > 0) {
            poll(pfds, (nfds_t)nfds, wait_ms);
            if (wake_index >= 0 && (pfds[wake_index].revents & POLLIN)) {
                uint64_t val;
                (void)!read(sdlop.wake_fd, &val, sizeof(val)); /* reset */
            }
        } else {
            SDL_Delay((Uint32)wait_ms);
        }
#endif
    }
}

bool SDL_WaitEvent(SDL_Event *event)
{
    return SDL_WaitEventTimeout(event, -1);
}

Uint32 SDL_RegisterEvents(int numevents)
{
    if (numevents <= 0) {
        return 0;
    }
    if (sdlop.next_user_event == 0) {
        sdlop.next_user_event = SDL_EVENT_USER;
    }
    if ((Uint64)sdlop.next_user_event + (Uint64)numevents > SDL_EVENT_LAST + 1ull) {
        return SDL_SetError("No user events remaining"), 0;
    }
    Uint32 base = sdlop.next_user_event;
    sdlop.next_user_event += (Uint32)numevents;
    return base;
}
