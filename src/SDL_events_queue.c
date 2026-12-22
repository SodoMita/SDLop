/* SDLop - event queue storage (temporary memory, side queue, filters/watchers, enabled types), split from SDL_events.c (SDL3 layout). Zlib license, see LICENSE. */

/*
  SDLop - event queue.

  Fixed-capacity ring of SDL_Event structures owned by the main thread: no
  allocation and no locking on the hot path. Input arrives through the
  lock-free raw ring / window system fd and is translated in
  SDL_PumpEvents().

  SDL3 semantics on top of that:
    - SDL_PushEvent() is thread-safe: other threads (timer callbacks, worker
      threads) append to a small locked side queue and wake the main thread
      through the eventfd; the main thread merges it in on the next pump /
      poll / peep, preserving order per producer.
    - the event filter and watchers run on the pushing thread, before the
      event is queued (SDL3 order: filter first, then watchers);
    - SDL_SetEventEnabled() drops internally generated events of disabled
      types and flushes pending ones;
    - SDL_PollEvent() pumps when the queue is empty, SDL_PeepEvents() never
      pumps;
    - SDL_RunOnMainThread() callbacks run inside SDL_PumpEvents().

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_events_internal.h"
#include "internal/sdlop_joystick_internal.h"
#ifndef _WIN32
#include <poll.h>
#include <unistd.h>
#endif

/* ------------------------------------------------------------------ */
/* Temporary memory (SDL3): pointers carried by events (clipboard mime  */
/* type arrays) live on a per-thread list, move into the queue entry   */
/* when the event is pushed, move to the reader's list when it is      */
/* polled, and are freed at the next SDL_PumpEvents().                  */
/* ------------------------------------------------------------------ */

static _Thread_local TempMem *thread_temp;

void *SDLOP_AllocateTemporaryMemory(size_t size)
{
    void *mem = SDL_malloc(size);
    if (!mem) {
        return NULL;
    }
    TempMem *e = (TempMem *)SDL_malloc(sizeof(*e));
    if (!e) {
        return mem; /* leak rather than crash */
    }
    e->memory = mem;
    e->next = thread_temp;
    thread_temp = e;
    return mem;
}

 void SDLOP_free_temp_list(TempMem *list)
{
    while (list) {
        TempMem *e = list;
        list = e->next;
        SDL_free(e->memory);
        SDL_free(e);
    }
}

void SDLOP_FreeTemporaryMemory(void)
{
    TempMem *list = thread_temp;
    thread_temp = NULL;
    SDLOP_free_temp_list(list);
}

static TempMem *claim_pointer(const void *ptr, TempMem *list)
{
    if (!ptr) {
        return list;
    }
    for (TempMem **link = &thread_temp; *link; link = &(*link)->next) {
        if ((*link)->memory == ptr) {
            TempMem *e = *link;
            *link = e->next;
            e->next = list;
            return e;
        }
    }
    return list;
}

/* unlink the pushing thread's entries for the event's pointers, if any */
static TempMem *claim_event_memory(const SDL_Event *event)
{
    switch (event->type) {
    case SDL_EVENT_CLIPBOARD_UPDATE:
        return claim_pointer(event->clipboard.mime_types, NULL);
    case SDL_EVENT_DROP_FILE:
    case SDL_EVENT_DROP_TEXT:
    case SDL_EVENT_DROP_BEGIN:
    case SDL_EVENT_DROP_COMPLETE:
    case SDL_EVENT_DROP_POSITION:
        return claim_pointer(event->drop.data, claim_pointer(event->drop.source, NULL));
    case SDL_EVENT_TEXT_EDITING:
        return claim_pointer(event->edit.text, NULL);
    case SDL_EVENT_TEXT_EDITING_CANDIDATES:
        return claim_pointer(event->edit_candidates.candidates, NULL);
    default:
        return NULL;
    }
}

static void give_memory_to_thread(TempMem *list)
{
    while (list) {
        TempMem *e = list;
        list = e->next;
        e->next = thread_temp;
        thread_temp = e;
    }
}

/* ------------------------------------------------------------------ */
/* Queue storage                                                       */
/* ------------------------------------------------------------------ */

/* Enough room for high-rate input accumulated between application frames.
 * Still bounded; input state translation continues when full, while input
 * notifications that cannot fit are dropped. */
#define SDLOP_EVENT_QUEUE_SIZE 8192 /* power of two */

static SDLOP_EventSlot event_queue[SDLOP_EVENT_QUEUE_SIZE];
 Uint32 SDLOP_queue_head; /* next write index */
 Uint32 SDLOP_queue_tail; /* next read index */

static inline Uint32 queue_count(void)
{
    return SDLOP_queue_head - SDLOP_queue_tail;
}

Uint32 SDLOP_EventQueueFree(void)
{
    return SDLOP_EVENT_QUEUE_SIZE - queue_count();
}

 inline SDLOP_EventSlot *SDLOP_slot_at(Uint32 i)
{
    return &event_queue[i & (SDLOP_EVENT_QUEUE_SIZE - 1)];
}

/* copy an event into a slot, taking a private copy of TEXT_INPUT text
 * (SDL3: the text pointer is owned by SDL and valid until the next poll) */
static void store_event(SDLOP_EventSlot *slot, const SDL_Event *event)
{
    slot->event = *event;
    if (event->type == SDL_EVENT_TEXT_INPUT && event->text.text && event->text.text != slot->textbuf) {
        size_t len = strlen(event->text.text);
        if (len >= SDLOP_TEXT_SIZE) {
            len = SDLOP_TEXT_SIZE - 1;
        }
        memmove(slot->textbuf, event->text.text, len);
        slot->textbuf[len] = '\0';
        slot->event.text.text = slot->textbuf;
    }
}

static bool queue_add_with_memory(const SDL_Event *event, TempMem *memory)
{
    if (queue_count() >= SDLOP_EVENT_QUEUE_SIZE) {
        give_memory_to_thread(memory); /* freed at the next pump */
        return SDL_SetError("Event queue is full (%d events)", SDLOP_EVENT_QUEUE_SIZE);
    }
    SDLOP_EventSlot *slot = SDLOP_slot_at(SDLOP_queue_head);
    store_event(slot, event);
    slot->memory = memory;
    SDLOP_queue_head++;
    return true;
}

 bool SDLOP_queue_add(const SDL_Event *event)
{
    return queue_add_with_memory(event, claim_event_memory(event));
}

/* an event leaves the queue: its memory goes to the reading thread */
 void SDLOP_release_slot(SDLOP_EventSlot *slot)
{
    give_memory_to_thread(slot->memory);
    slot->memory = NULL;
}

/* remove entry i (absolute index) keeping order */
 void SDLOP_queue_cut(Uint32 i)
{
    for (Uint32 j = i; j + 1 != SDLOP_queue_head; j++) {
        SDLOP_EventSlot *dst = SDLOP_slot_at(j);
        SDLOP_EventSlot *src = SDLOP_slot_at(j + 1);
        *dst = *src;
        if (dst->event.type == SDL_EVENT_TEXT_INPUT && src->event.text.text == src->textbuf) {
            dst->event.text.text = dst->textbuf;
        }
    }
    SDLOP_queue_head--;
}

/* ------------------------------------------------------------------ */
/* Cross-thread side queue                                             */
/* ------------------------------------------------------------------ */

#define SDLOP_SIDE_QUEUE_MAX 4096

SDLOP_STATIC_MUTEX(SDLOP_side_lock);
 SideEvent *SDLOP_side_queue;
int SDLOP_side_count, SDLOP_side_capacity;
 _Atomic int SDLOP_side_pending;

 void SDLOP_wake_main_thread(void)
{
    if (sdlop.wake_fd >= 0) {
        uint64_t one = 1;
        (void)!write(sdlop.wake_fd, &one, sizeof(one));
    }
#ifdef _WIN32
    if (sdlop.wake_handle) {
        SetEvent((HANDLE)sdlop.wake_handle);
    }
#endif
}

 bool SDLOP_side_push(const SDL_Event *event)
{
    SDLOP_MUTEX_LOCK(SDLOP_SM(&SDLOP_side_lock));
    if (SDLOP_side_count >= SDLOP_SIDE_QUEUE_MAX) {
        SDLOP_MUTEX_UNLOCK(SDLOP_SM(&SDLOP_side_lock));
        return SDL_SetError("Event queue is full");
    }
    if (SDLOP_side_count == SDLOP_side_capacity) {
        int cap = SDLOP_side_capacity ? SDLOP_side_capacity * 2 : 64;
        SideEvent *q = (SideEvent *)realloc(SDLOP_side_queue, sizeof(SideEvent) * (size_t)cap);
        if (!q) {
            SDLOP_MUTEX_UNLOCK(SDLOP_SM(&SDLOP_side_lock));
            return SDL_OutOfMemory();
        }
        SDLOP_side_queue = q;
        SDLOP_side_capacity = cap;
    }
    SideEvent *se = &SDLOP_side_queue[SDLOP_side_count++];
    se->event = *event;
    se->memory = claim_event_memory(event);
    if (event->type == SDL_EVENT_TEXT_INPUT && event->text.text) {
        SDL_strlcpy(se->text, event->text.text, sizeof(se->text));
        se->event.text.text = se->text;
    }
    SDLOP_side_pending = SDLOP_side_count;
    SDLOP_MUTEX_UNLOCK(SDLOP_SM(&SDLOP_side_lock));
    SDLOP_wake_main_thread();
    return true;
}

/* main thread: move side-queued events into the ring */
 void SDLOP_merge_side_queue(void)
{
    if (!SDLOP_side_pending) {
        return;
    }
    SDLOP_MUTEX_LOCK(SDLOP_SM(&SDLOP_side_lock));
    int i = 0;
    for (; i < SDLOP_side_count; i++) {
        if (queue_count() >= SDLOP_EVENT_QUEUE_SIZE) {
            break; /* keep the rest for later */
        }
        queue_add_with_memory(&SDLOP_side_queue[i].event, SDLOP_side_queue[i].memory);
    }
    if (i > 0) {
        memmove(SDLOP_side_queue, SDLOP_side_queue + i, sizeof(SideEvent) * (size_t)(SDLOP_side_count - i));
        SDLOP_side_count -= i;
        for (int k = 0; k < SDLOP_side_count; k++) {
            if (SDLOP_side_queue[k].event.type == SDL_EVENT_TEXT_INPUT && SDLOP_side_queue[k].event.text.text) {
                SDLOP_side_queue[k].event.text.text = SDLOP_side_queue[k].text;
            }
        }
    }
    SDLOP_side_pending = SDLOP_side_count;
    SDLOP_MUTEX_UNLOCK(SDLOP_SM(&SDLOP_side_lock));
}

/* ------------------------------------------------------------------ */
/* Filter / watchers                                                   */
/* ------------------------------------------------------------------ */

 SDLOP_MUTEX_T SDLOP_watch_lock;
static SDLOP_ONCE_T watch_once = SDLOP_ONCE_INIT;
 EventWatcher SDLOP_event_filter;
 EventWatcher *SDLOP_watchers;
 int SDLOP_num_watchers;
static int dispatch_depth;     /* removal while dispatching is deferred */
 bool SDLOP_watchers_dirty;

static void init_watch_lock(void)
{
    SDLOP_MUTEX_INIT_RECURSIVE(&SDLOP_watch_lock);
}

 void SDLOP_watch_lock_acquire(void)
{
    SDLOP_ONCE(&watch_once, init_watch_lock);
    SDLOP_MUTEX_LOCK(&SDLOP_watch_lock);
}

static void compact_watchers(void)
{
    int n = 0;
    for (int i = 0; i < SDLOP_num_watchers; i++) {
        if (!SDLOP_watchers[i].removed) {
            SDLOP_watchers[n++] = SDLOP_watchers[i];
        }
    }
    SDLOP_num_watchers = n;
    SDLOP_watchers_dirty = false;
}

/* returns false when the filter dropped the event */
 bool SDLOP_dispatch_watchers(SDL_Event *event)
{
    if (!SDLOP_event_filter.callback && !SDLOP_num_watchers) {
        return true; /* lock-free fast path: nothing registered */
    }
    bool keep = true;
    SDLOP_watch_lock_acquire();
    if (SDLOP_event_filter.callback && !SDLOP_event_filter.callback(SDLOP_event_filter.userdata, event)) {
        keep = false;
    } else if (SDLOP_num_watchers) {
        dispatch_depth++;
        for (int i = 0; i < SDLOP_num_watchers; i++) {
            if (!SDLOP_watchers[i].removed) {
                SDLOP_watchers[i].callback(SDLOP_watchers[i].userdata, event);
            }
        }
        if (--dispatch_depth == 0 && SDLOP_watchers_dirty) {
            compact_watchers();
        }
    }
    SDLOP_MUTEX_UNLOCK(&SDLOP_watch_lock);
    return keep;
}

void SDL_SetEventFilter(SDL_EventFilter filter, void *userdata)
{
    SDLOP_watch_lock_acquire();
    SDLOP_event_filter.callback = filter;
    SDLOP_event_filter.userdata = userdata;
    SDLOP_MUTEX_UNLOCK(&SDLOP_watch_lock);
    if (filter) {
        /* SDL3: cut currently queued events the new filter rejects */
        SDL_FilterEvents(filter, userdata);
    }
}

bool SDL_GetEventFilter(SDL_EventFilter *filter, void **userdata)
{
    SDLOP_watch_lock_acquire();
    SDL_EventFilter f = SDLOP_event_filter.callback;
    void *u = SDLOP_event_filter.userdata;
    SDLOP_MUTEX_UNLOCK(&SDLOP_watch_lock);
    if (filter) {
        *filter = f;
    }
    if (userdata) {
        *userdata = u;
    }
    return f != NULL;
}

bool SDL_AddEventWatch(SDL_EventFilter filter, void *userdata)
{
    if (!filter) {
        return SDL_InvalidParamError("filter");
    }
    SDLOP_watch_lock_acquire();
    EventWatcher *w = (EventWatcher *)SDL_realloc(SDLOP_watchers, sizeof(EventWatcher) * (size_t)(SDLOP_num_watchers + 1));
    if (!w) {
        SDLOP_MUTEX_UNLOCK(&SDLOP_watch_lock);
        return false;
    }
    SDLOP_watchers = w;
    SDLOP_watchers[SDLOP_num_watchers].callback = filter;
    SDLOP_watchers[SDLOP_num_watchers].userdata = userdata;
    SDLOP_watchers[SDLOP_num_watchers].removed = false;
    SDLOP_num_watchers++;
    SDLOP_MUTEX_UNLOCK(&SDLOP_watch_lock);
    return true;
}

void SDL_RemoveEventWatch(SDL_EventFilter filter, void *userdata)
{
    SDLOP_watch_lock_acquire();
    for (int i = 0; i < SDLOP_num_watchers; i++) {
        if (!SDLOP_watchers[i].removed && SDLOP_watchers[i].callback == filter && SDLOP_watchers[i].userdata == userdata) {
            SDLOP_watchers[i].removed = true;
            SDLOP_watchers_dirty = true;
            break;
        }
    }
    if (dispatch_depth == 0 && SDLOP_watchers_dirty) {
        compact_watchers();
    }
    SDLOP_MUTEX_UNLOCK(&SDLOP_watch_lock);
}

void SDL_FilterEvents(SDL_EventFilter filter, void *userdata)
{
    if (!filter) {
        return;
    }
    SDLOP_merge_side_queue();
    Uint32 keep = SDLOP_queue_tail;
    for (Uint32 i = SDLOP_queue_tail; i != SDLOP_queue_head; i++) {
        SDLOP_EventSlot *src = SDLOP_slot_at(i);
        if (!filter(userdata, &src->event)) {
            SDLOP_release_slot(src);
            continue;
        }
        if (keep != i) {
            SDLOP_EventSlot *dst = SDLOP_slot_at(keep);
            *dst = *src;
            if (dst->event.type == SDL_EVENT_TEXT_INPUT && src->event.text.text == src->textbuf) {
                dst->event.text.text = dst->textbuf;
            }
        }
        keep++;
    }
    SDLOP_queue_head = keep;
}

/* ------------------------------------------------------------------ */
/* Enabled / disabled event types (SDL3: 256 blocks of 256 bits)       */

DisabledBlock *SDLOP_disabled_events[256];

bool SDL_EventEnabled(Uint32 type)
{
    Uint8 hi = (Uint8)((type >> 8) & 0xff);
    Uint8 lo = (Uint8)(type & 0xff);
    if (SDLOP_disabled_events[hi] && (SDLOP_disabled_events[hi]->bits[lo / 32] & (1u << (lo & 31)))) {
        return false;
    }
    return true;
}

void SDL_SetEventEnabled(Uint32 type, bool enabled)
{
    Uint8 hi = (Uint8)((type >> 8) & 0xff);
    Uint8 lo = (Uint8)(type & 0xff);
    /* SDL_EVENT_SENSOR_UPDATE is enabled by default, so this internal toggle
     * must fire even when the public disabled mask already holds the
     * requested state; the backend keeps its own view of it. */
    if (type == SDL_EVENT_SENSOR_UPDATE) {
        SDLOP_SetSensorEventsEnabled(enabled);
    }
    if (enabled != SDL_EventEnabled(type)) {
        if (enabled) {
            if (SDLOP_disabled_events[hi]) {
                SDLOP_disabled_events[hi]->bits[lo / 32] &= ~(1u << (lo & 31));
            }
        } else {
            if (!SDLOP_disabled_events[hi]) {
                SDLOP_disabled_events[hi] = (DisabledBlock *)calloc(1, sizeof(DisabledBlock));
            }
            if (SDLOP_disabled_events[hi]) {
                SDLOP_disabled_events[hi]->bits[lo / 32] |= (1u << (lo & 31));
                SDL_FlushEvent(type);
            }
        }
        /* The backend mirrors the mask ("accept a drag while either drop
         * event is enabled"), so it has to be told *after* the mask moved:
         * toggling first re-applies the state the call is about to leave. */
        if (type == SDL_EVENT_DROP_FILE || type == SDL_EVENT_DROP_TEXT) {
            SDLOP_ToggleDragAndDropSupport();
        }
    }
}

