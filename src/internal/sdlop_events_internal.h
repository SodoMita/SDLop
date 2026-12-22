/* SDLop - event queue internals shared by SDL_events.c and SDL_events_queue.c. Zlib license, see LICENSE. */

#ifndef sdlop_events_internal_h_
#define sdlop_events_internal_h_

#include "internal/sdlop_internal.h"

#define SDLOP_TEXT_SIZE 64

typedef struct TempMem
{
    void *memory;
    struct TempMem *next;
} TempMem;

typedef struct SDLOP_EventSlot
{
    SDL_Event event;
    char textbuf[SDLOP_TEXT_SIZE]; /* backing store for SDL_EVENT_TEXT_INPUT */
    TempMem *memory;               /* temporary memory owned by this event */
} SDLOP_EventSlot;

typedef struct SideEvent
{
    SDL_Event event;
    char text[SDLOP_TEXT_SIZE];
    TempMem *memory;
} SideEvent;

typedef struct EventWatcher
{
    SDL_EventFilter callback;
    void *userdata;
    bool removed;
} EventWatcher;

/* ------------------------------------------------------------------ */

typedef struct
{
    Uint32 bits[8];
} DisabledBlock;
extern DisabledBlock *SDLOP_disabled_events[256];
extern SDLOP_StaticMutex SDLOP_side_lock;
extern int SDLOP_side_count, SDLOP_side_capacity;
bool SDLOP_dispatch_watchers(SDL_Event *event);
bool SDLOP_queue_add(const SDL_Event *event);
bool SDLOP_side_push(const SDL_Event *event);
extern EventWatcher *SDLOP_watchers;
extern EventWatcher SDLOP_event_filter;
extern SDLOP_MUTEX_T SDLOP_watch_lock;
extern SideEvent *SDLOP_side_queue;
extern Uint32 SDLOP_queue_head;
extern Uint32 SDLOP_queue_tail;
extern _Atomic int SDLOP_side_pending;
extern bool SDLOP_watchers_dirty;
extern int SDLOP_num_watchers;
SDLOP_EventSlot *SDLOP_slot_at(Uint32 i);
void SDLOP_free_temp_list(TempMem *list);
void SDLOP_merge_side_queue(void);
void SDLOP_queue_cut(Uint32 i);
void SDLOP_release_slot(SDLOP_EventSlot *slot);
void SDLOP_wake_main_thread(void);
void SDLOP_watch_lock_acquire(void);

#endif /* sdlop_events_internal_h_ */
