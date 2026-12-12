/*
  SDLop: the allocator for threaded web builds (SDLOP_WEB_THREADS).

  Why this file exists (measured, docs/web-threads-feasibility.md):

  1. wasi-libc's malloc is not multi-instance-safe. It is built on sbrk(),
     whose heap *is* the memory-growth frontier: sbrk(0) returns the current
     memory size and every allocation grows linear memory. With several wasm
     instances (threads) sharing one WebAssembly.Memory there is no
     synchronisation anywhere in that path - a 4-agent stress run in Phase 0
     crashed nondeterministically with a memory-access-out-of-bounds.

  2. The loader pre-grows shared memory to its maximum at load time so the
     per-worker stack and TLS bands at the top of linear memory have real
     addresses (a typed array cannot be built past the buffer's length). That
     growth makes sbrk()'s model permanently fail - the frontier is already
     at the top - so the stock allocator would return NULL for every
     allocation, which is exactly what a probe showed: malloc() == NULL with
     1024 pages of memory available.

  So this build interposes malloc/free/calloc/realloc (linking user
  definitions over wasi's is verified in Phase 0) with a locked first-fit
  allocator over a fixed region:

      [__heap_base, heap_limit)

  heap_limit is the bottom of the TLS band, itself below the stack band at
  the very top; the loader passes both bounds through sdlop_web_set_heap()
  after instantiation and before _initialize(). The heap never grows, so
  nothing here races with the stack/TLS placement, and one futex-backed
  mutex makes it safe for every instance.

  This is an opt-in experimental build; the allocator is intentionally simple
  (first-fit free list, no coalescing) - correctness over fragmentation. The
  default threadless web build does not compile any of this and keeps wasi's
  allocator unchanged.
*/

#include "internal/sdlop_internal.h"

#if defined(SDLOP_WEB_THREADS)

#include <stddef.h>
#include <string.h>

/* 16-byte header keeps payloads 16-aligned when every block starts 16-aligned
 * (the wasm max alignment): size of the block, next free block, padding. */
typedef struct SDLOP_FreeBlock
{
    size_t size;                 /* whole block, header included */
    struct SDLOP_FreeBlock *next;
    unsigned char pad[16 - sizeof(size_t) - sizeof(void *)];
} SDLOP_FreeBlock;

#define SDLOP_ALLOC_ALIGN 16u
#define SDLOP_ALLOC_MIN_BLOCK 32u /* header + room for a free-list node */

static SDLOP_MUTEX_T alloc_lock = { 0, 0 };
static size_t heap_cur;   /* bump pointer; absolute linear address */
static size_t heap_limit; /* exclusive */
static SDLOP_FreeBlock *free_list;

/* The loader calls this once per instance (they share these globals, which
 * live in linear memory): before it runs, every allocation fails rather than
 * handing out address 0. */
__attribute__((export_name("sdlop_web_set_heap")))
void sdlop_web_set_heap(size_t base, size_t limit)
{
    heap_cur = base;
    heap_limit = limit;
}

static size_t round_up(size_t n)
{
    return (n + (SDLOP_ALLOC_ALIGN - 1)) & ~(size_t)(SDLOP_ALLOC_ALIGN - 1);
}

void *malloc(size_t size)
{
    if (size == 0) {
        size = 1;
    }
    /* header + payload, 16-aligned */
    const size_t need = round_up(size + sizeof(SDLOP_FreeBlock));

    if (!SDLOP_MUTEX_LOCK(&alloc_lock)) {
        return NULL; /* cannot block: report honestly, never spin */
    }

    /* first fit */
    SDLOP_FreeBlock **link = &free_list;
    for (SDLOP_FreeBlock *block = free_list; block; block = block->next) {
        if (block->size >= need) {
            *link = block->next;
            if (block->size >= need + SDLOP_ALLOC_MIN_BLOCK) {
                /* split: the tail becomes a free block */
                SDLOP_FreeBlock *tail = (SDLOP_FreeBlock *)((unsigned char *)block + need);
                tail->size = block->size - need;
                tail->next = free_list;
                free_list = tail;
                block->size = need;
            }
            SDLOP_MUTEX_UNLOCK(&alloc_lock);
            return (unsigned char *)block + sizeof(SDLOP_FreeBlock);
        }
        link = &block->next;
    }

    /* bump */
    if (heap_cur != 0 && heap_cur <= heap_limit && need <= heap_limit - heap_cur) {
        unsigned char *p = (unsigned char *)heap_cur;
        heap_cur += need;
        SDLOP_MUTEX_UNLOCK(&alloc_lock);
        return p + sizeof(SDLOP_FreeBlock);
    }

    SDLOP_MUTEX_UNLOCK(&alloc_lock);
    return NULL;
}

void free(void *ptr)
{
    if (!ptr) {
        return;
    }
    SDLOP_FreeBlock *block = (SDLOP_FreeBlock *)((unsigned char *)ptr - sizeof(SDLOP_FreeBlock));
    if (!SDLOP_MUTEX_LOCK(&alloc_lock)) {
        return; /* leaked rather than corrupted: the block is still valid */
    }
    block->next = free_list;
    free_list = block;
    SDLOP_MUTEX_UNLOCK(&alloc_lock);
}

void *calloc(size_t count, size_t size)
{
    size_t total;
    if (count && size > (size_t)-1 / count) {
        return NULL;
    }
    total = count * size;
    void *p = malloc(total);
    if (p) {
        memset(p, 0, total);
    }
    return p;
}

void *realloc(void *ptr, size_t size)
{
    if (!ptr) {
        return malloc(size);
    }
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    SDLOP_FreeBlock *block = (SDLOP_FreeBlock *)((unsigned char *)ptr - sizeof(SDLOP_FreeBlock));
    const size_t old_payload = block->size - sizeof(SDLOP_FreeBlock);
    if (size <= old_payload) {
        return ptr; /* shrinking in place is always allowed */
    }
    void *fresh = malloc(size);
    if (!fresh) {
        return NULL;
    }
    memcpy(fresh, ptr, old_payload);
    free(ptr);
    return fresh;
}

#endif /* SDLOP_WEB_THREADS */
