/*
  SDLop - single-producer / single-consumer lock-free ring buffer.

  The hot path (worker thread publishing raw input events, main thread
  draining them) never takes a lock and never allocates:

    - one writer thread: only touches head (relaxed) + publishes with
      release store
    - one reader thread: only touches tail (relaxed) + reads with acquire
      load
    - cache-line padded indices to avoid false sharing
    - power-of-two capacity, wrap with a mask

  On overflow the producer drops the incoming event and counts it.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef sdlop_ring_h_
#define sdlop_ring_h_

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SDLOP_CACHELINE 64

typedef struct SDLOP_Ring
{
    _Alignas(SDLOP_CACHELINE) atomic_uint_least64_t head; /* producer writes */
    _Alignas(SDLOP_CACHELINE) atomic_uint_least64_t tail; /* consumer writes */
    uint64_t cached_head; /* consumer-only acquired publication limit */
    _Alignas(SDLOP_CACHELINE) _Atomic uint64_t dropped;   /* producer-side stats */
    uint64_t cached_tail; /* producer-only acquired reclamation limit */
    uint32_t mask;
    uint32_t elem_size;
    unsigned char *data; /* capacity elements, capacity = mask + 1 */
} SDLOP_Ring;

static inline void SDLOP_RingInit(SDLOP_Ring *ring, void *storage, uint32_t capacity, uint32_t elem_size)
{
    /* capacity must be a power of two */
    atomic_store(&ring->head, 0);
    atomic_store(&ring->tail, 0);
    atomic_store(&ring->dropped, 0);
    ring->cached_head = ring->cached_tail = 0;
    ring->mask = capacity - 1;
    ring->elem_size = elem_size;
    ring->data = (unsigned char *)storage;
}

static inline bool SDLOP_RingPush(SDLOP_Ring *ring, const void *elem)
{
    uint64_t head = atomic_load_explicit(&ring->head, memory_order_relaxed);
    /* A stale tail only underestimates free space. Refresh before rejecting
     * a write, never overwrite a slot the consumer has not released. */
    if (head - ring->cached_tail > ring->mask) {
        ring->cached_tail = atomic_load_explicit(&ring->tail, memory_order_acquire);
        if (head - ring->cached_tail > ring->mask) {
            atomic_fetch_add_explicit(&ring->dropped, 1, memory_order_relaxed);
            return false;
        }
    }
    memcpy(ring->data + (uint32_t)(head & ring->mask) * ring->elem_size, elem, ring->elem_size);
    atomic_store_explicit(&ring->head, head + 1, memory_order_release);
    return true;
}

/* Producer-only bulk push: one release store for the entire batch.
 * Pushes as many elements as fit; counts any overflow in dropped. */
static inline uint32_t SDLOP_RingPushBatch(SDLOP_Ring *ring, const void *elems, uint32_t count)
{
    if (!count) {
        return 0;
    }
    uint64_t head = atomic_load_explicit(&ring->head, memory_order_relaxed);
    uint64_t capacity = (uint64_t)ring->mask + 1;
    uint64_t free_space = capacity - (head - ring->cached_tail);
    if (free_space < count) {
        ring->cached_tail = atomic_load_explicit(&ring->tail, memory_order_acquire);
        free_space = capacity - (head - ring->cached_tail);
    }
    uint32_t push = count <= free_space ? count : (uint32_t)free_space;
    if (push < count) {
        atomic_fetch_add_explicit(&ring->dropped, (uint64_t)(count - push), memory_order_relaxed);
    }
    if (!push) {
        return 0;
    }
    uint32_t index = (uint32_t)head & ring->mask;
    uint32_t first = ring->mask + 1 - index;
    if (first > push) {
        first = push;
    }
    size_t first_bytes = (size_t)first * ring->elem_size;
    memcpy(ring->data + (size_t)index * ring->elem_size, elems, first_bytes);
    if (first < push) {
        memcpy(ring->data, (const unsigned char *)elems + first_bytes,
               (size_t)(push - first) * ring->elem_size);
    }
    atomic_store_explicit(&ring->head, head + push, memory_order_release);
    return push;
}

static inline bool SDLOP_RingPop(SDLOP_Ring *ring, void *elem)
{
    uint64_t tail = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    /* A cached head only hides newer records. Refresh at its boundary before
     * reporting empty. The acquire protects all entries up to this head. */
    if (tail == ring->cached_head) {
        ring->cached_head = atomic_load_explicit(&ring->head, memory_order_acquire);
        if (tail == ring->cached_head) {
            return false;
        }
    }
    memcpy(elem, ring->data + (uint32_t)(tail & ring->mask) * ring->elem_size, ring->elem_size);
    atomic_store_explicit(&ring->tail, tail + 1, memory_order_release);
    return true;
}

static inline bool SDLOP_RingPeek(SDLOP_Ring *ring, void *elem)
{
    uint64_t tail = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    if (tail == ring->cached_head) {
        ring->cached_head = atomic_load_explicit(&ring->head, memory_order_acquire);
        if (tail == ring->cached_head) {
            return false;
        }
    }
    memcpy(elem, ring->data + (uint32_t)(tail & ring->mask) * ring->elem_size, ring->elem_size);
    return true;
}

static inline void SDLOP_RingConsume(SDLOP_Ring *ring)
{
    uint64_t tail = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    atomic_store_explicit(&ring->tail, tail + 1, memory_order_release);
}

/* Consumer-only bulk pop: one acquire/release pair for the entire batch.
 * The producer cannot reuse any copied slot until tail is published below.
 * A snapshot of head bounds the read; newly arriving events wait for the
 * next call. No allocation and no modification of published entries. */
static inline uint32_t SDLOP_RingPopBatch(SDLOP_Ring *ring, void *elems, uint32_t max_elems)
{
    uint64_t tail = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    uint64_t head = atomic_load_explicit(&ring->head, memory_order_acquire);
    /* Single and bulk pops may be mixed by the one consumer. Keep its cache
     * at least as new as the batch, including zero-length calls. */
    ring->cached_head = head;
    uint64_t available = head - tail;
    uint32_t count = available < max_elems ? (uint32_t)available : max_elems;
    if (!count) {
        return 0;
    }
    uint32_t index = (uint32_t)tail & ring->mask;
    uint32_t first = ring->mask + 1 - index;
    if (first > count) {
        first = count;
    }
    size_t first_bytes = (size_t)first * ring->elem_size;
    memcpy(elems, ring->data + (size_t)index * ring->elem_size, first_bytes);
    if (first < count) {
        memcpy((unsigned char *)elems + first_bytes, ring->data,
               (size_t)(count - first) * ring->elem_size);
    }
    atomic_store_explicit(&ring->tail, tail + count, memory_order_release);
    return count;
}

static inline bool SDLOP_RingEmpty(SDLOP_Ring *ring)
{
    return atomic_load_explicit(&ring->head, memory_order_acquire) ==
           atomic_load_explicit(&ring->tail, memory_order_acquire);
}

static inline uint64_t SDLOP_RingCount(SDLOP_Ring *ring)
{
    uint64_t head = atomic_load_explicit(&ring->head, memory_order_acquire);
    uint64_t tail = atomic_load_explicit(&ring->tail, memory_order_acquire);
    return head - tail;
}

static inline uint64_t SDLOP_RingDropped(SDLOP_Ring *ring)
{
    return atomic_load_explicit(&ring->dropped, memory_order_relaxed);
}

#endif /* sdlop_ring.h_ */
