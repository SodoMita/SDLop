/*
  SDLop - event queue internals shared by SDL_events.c and
  SDL_events_queue.c.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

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
extern DisabledBlock *disabled_events[256];
extern SDLOP_StaticMutex side_lock;
extern int side_count, side_capacity;
bool dispatch_watchers(SDL_Event *event);
bool queue_add(const SDL_Event *event);
bool side_push(const SDL_Event *event);
extern EventWatcher *watchers;
extern EventWatcher event_filter;
extern SDLOP_MUTEX_T watch_lock;
extern SideEvent *side_queue;
extern Uint32 queue_head;
extern Uint32 queue_tail;
extern _Atomic int side_pending;
extern bool watchers_dirty;
extern int num_watchers;
SDLOP_EventSlot *slot_at(Uint32 i);
void free_temp_list(TempMem *list);
void merge_side_queue(void);
void queue_cut(Uint32 i);
void release_slot(SDLOP_EventSlot *slot);
void wake_main_thread(void);
void watch_lock_acquire(void);

#endif /* sdlop_events_internal_h_ */
