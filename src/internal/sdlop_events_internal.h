/* SDLop - shared event-queue state across the split TUs
 * (SDL_events.c, SDL_events_push.c, SDL_events_api.c). */
#ifndef sdlop_events_internal_h_
#define sdlop_events_internal_h_

#include "internal/sdlop_internal.h"
#include "internal/sdlop_joystick_internal.h"
#ifndef _WIN32
#include <poll.h>
#include <unistd.h>
#endif

typedef struct TempMem
{
    void *memory;
    struct TempMem *next;
} TempMem;

#define SDLOP_EVENT_QUEUE_SIZE 8192 /* power of two */
#define SDLOP_TEXT_SIZE 64

typedef struct SDLOP_EventSlot
{
    SDL_Event event;
    char textbuf[SDLOP_TEXT_SIZE]; /* backing store for SDL_EVENT_TEXT_INPUT */
    TempMem *memory;               /* temporary memory owned by this event */
} SDLOP_EventSlot;
extern SDLOP_EventSlot event_queue[];
extern Uint32 queue_head, queue_tail;

static inline SDLOP_EventSlot *slot_at(Uint32 i)
{
    return &event_queue[i & (SDLOP_EVENT_QUEUE_SIZE - 1)];
}

#define SDLOP_SIDE_QUEUE_MAX 4096
typedef struct SideEvent
{
    SDL_Event event;
    char text[SDLOP_TEXT_SIZE];
    TempMem *memory;
} SideEvent;
extern SDLOP_StaticMutex side_lock;
extern SideEvent *side_queue;
extern int side_count, side_capacity;
extern _Atomic int side_pending;

typedef struct EventWatcher
{
    SDL_EventFilter callback;
    void *userdata;
    bool removed;
} EventWatcher;
extern SDLOP_MUTEX_T watch_lock;
extern SDLOP_ONCE_T watch_once;
extern EventWatcher event_filter;
extern EventWatcher *watchers;
extern int num_watchers;
extern bool watchers_dirty;

typedef struct
{
    Uint32 bits[8];
} DisabledBlock;
extern DisabledBlock *disabled_events[256];

void free_temp_list(TempMem *list);
bool queue_add(const SDL_Event *event);
void release_slot(SDLOP_EventSlot *slot);
void queue_cut(Uint32 i);
void wake_main_thread(void);
bool side_push(const SDL_Event *event);
void merge_side_queue(void);
void watch_lock_acquire(void);
bool dispatch_watchers(SDL_Event *event);
void run_main_callbacks(bool cancel);

#endif /* sdlop_events_internal_h_ */
