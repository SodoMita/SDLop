/*
  SDLop test: SPSC lock-free ring correctness under producer/consumer
  stress across threads.

  The web build has no threads (a wasm module is a single thread), so there the
  producer and the consumer take turns on the same stack: the ordering and
  overflow contracts are checked without the interleaving.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include "internal/sdlop_ring.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#define CAPACITY 1024
#if SDLOP_WEB
/* no threads: no need for four million items, and the browser should not spin */
#define TOTAL 100000
#else
#define TOTAL 4000000
#endif

static uint64_t storage[CAPACITY];
static SDLOP_Ring ring;

#if !SDLOP_WEB
static int SDLCALL producer(void *arg)
{
    (void)arg;
    for (uint64_t i = 0; i < TOTAL; i++) {
        while (!SDLOP_RingPush(&ring, &i)) {
            /* spin: SPSC contract is that the consumer keeps up */
        }
    }
    return 0;
}
#endif /* !SDLOP_WEB: the web build drains the ring on one thread */

int main(void)
{
    SDLOP_RingInit(&ring, storage, CAPACITY, sizeof(uint64_t));
    assert(SDLOP_RingEmpty(&ring));

#if SDLOP_WEB
    /* single thread: fill what fits, drain, repeat - same ordering and
     * full-ring contract, without the interleaving */
    {
        uint64_t next = 0, expected = 0;
        while (expected < TOTAL) {
            while (next < TOTAL && SDLOP_RingPush(&ring, &next)) {
                next++;
            }
            uint64_t v;
            while (SDLOP_RingPop(&ring, &v)) {
                assert(v == expected); /* ordering + no corruption */
                expected++;
            }
        }
    }
    assert(SDLOP_RingEmpty(&ring));
#else
    SDL_Thread *t = SDL_CreateThread(producer, "ring-producer", NULL);
    assert(t != NULL);

    uint64_t expected = 0;
    while (expected < TOTAL) {
        uint64_t v;
        if (SDLOP_RingPop(&ring, &v)) {
            assert(v == expected); /* ordering + no corruption */
            expected++;
        }
    }
    SDL_WaitThread(t, NULL);
    assert(SDLOP_RingEmpty(&ring));
    assert(expected == TOTAL);
#endif

    /* overflow behavior: push CAPACITY+1 items without consuming */
    SDLOP_RingInit(&ring, storage, CAPACITY, sizeof(uint64_t));
    for (uint64_t i = 0; i < CAPACITY; i++) {
        assert(SDLOP_RingPush(&ring, &i));
    }
    uint64_t overflow_item = 0xDEAD;
    assert(!SDLOP_RingPush(&ring, &overflow_item)); /* full -> drops */
    assert(SDLOP_RingDropped(&ring) == 1);
    assert(SDLOP_RingCount(&ring) == CAPACITY);

    /* drain and verify oldest-first survived */
    uint64_t v;
    assert(SDLOP_RingPop(&ring, &v) && v == 0);
    for (uint64_t i = 1; i < CAPACITY; i++) {
        assert(SDLOP_RingPop(&ring, &v) && v == i);
    }
    assert(!SDLOP_RingPop(&ring, &v));

    printf("test_ring: PASS (%d events transferred, overflow drop OK)\n", TOTAL);
    return 0;
}
