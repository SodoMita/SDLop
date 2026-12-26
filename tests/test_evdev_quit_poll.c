/*
  Verifies that unread raw polling events remain available after shutdown,
  including when per-device rings contain more than one ring's capacity.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include <SDL3/SDLop.h>
#include <linux/input-event-codes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "uinput_synth.h"

#define RECORDS_PER_DEVICE 16000
#define RECORDS_PER_CHUNK 16
#define CHUNKS (RECORDS_PER_DEVICE / RECORDS_PER_CHUNK)

static atomic_int reports_seen;

static void on_raw(const SDLop_RawEvent *event, void *userdata)
{
    (void)userdata;
    if (event->type == EV_SYN && event->code == SYN_REPORT) {
        atomic_fetch_add_explicit(&reports_seen, 1, memory_order_release);
    }
}

static bool wait_for_reports(int expected)
{
    const Uint64 deadline = SDL_GetTicksNS() + 5000000000ull;
    while (atomic_load_explicit(&reports_seen, memory_order_acquire) < expected) {
        if (SDL_GetTicksNS() >= deadline) {
            return false;
        }
        SDL_PumpEvents();
        SDL_Delay(1);
    }
    return true;
}

int main(void)
{
    setenv("SDL_VIDEODRIVER", "dummy", 1);
    setenv("SDLOP_RAW_INPUT", "1", 1);
    setenv("SDLOP_DISABLE_RAW_INPUT", "0", 1);

    UInputDevice *first = uinput_synth_create("quit-poll-a");
    UInputDevice *second = uinput_synth_create("quit-poll-b");
    if (!first || !second) {
        uinput_synth_destroy(first);
        uinput_synth_destroy(second);
        puts("test_evdev_quit_poll: SKIP (/dev/uinput unavailable)");
        return 77;
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        uinput_synth_destroy(first);
        uinput_synth_destroy(second);
        return 1;
    }
    if (!SDLop_RawInputAvailable()) {
        printf("test_evdev_quit_poll: SKIP (raw input unavailable: %s)\n", SDL_GetError());
        SDL_Quit();
        uinput_synth_destroy(first);
        uinput_synth_destroy(second);
        return 77;
    }
    if (!SDLop_RegisterRawEventCallback(on_raw, NULL)) {
        fprintf(stderr, "callback registration failed: %s\n", SDL_GetError());
        SDL_Quit();
        uinput_synth_destroy(first);
        uinput_synth_destroy(second);
        return 1;
    }

    SDLop_RawEvent events[256];
    while (SDLop_PollRawEvents(events, 256) > 0) {
    }
    SDL_Delay(20);
    while (SDLop_PollRawEvents(events, 256) > 0) {
    }

    SDLop_RawInputStats before, after;
    if (!SDLop_GetRawInputStats(&before)) {
        fprintf(stderr, "initial stats query failed: %s\n", SDL_GetError());
        SDL_Quit();
        uinput_synth_destroy(first);
        uinput_synth_destroy(second);
        return 1;
    }
    int initial_reports = atomic_load_explicit(&reports_seen, memory_order_acquire);

    for (int chunk = 0; chunk < CHUNKS; ++chunk) {
        for (int i = 0; i < RECORDS_PER_CHUNK; ++i) {
            int key_state = ((chunk * RECORDS_PER_CHUNK + i) & 1) ? 0 : 1;
            if (!uinput_synth_key(first, KEY_A, key_state) ||
                !uinput_synth_syn(first) ||
                !uinput_synth_key(second, KEY_A, key_state) ||
                !uinput_synth_syn(second)) {
                fprintf(stderr, "uinput injection failed\n");
                SDL_Quit();
                uinput_synth_destroy(first);
                uinput_synth_destroy(second);
                return 1;
            }
        }
        int expected_reports = initial_reports + (chunk + 1) * RECORDS_PER_CHUNK * 2;
        if (!wait_for_reports(expected_reports)) {
            fprintf(stderr, "worker did not reach chunk %d (reports=%d/%d)\n",
                    chunk + 1, atomic_load(&reports_seen), expected_reports);
            SDL_Quit();
            uinput_synth_destroy(first);
            uinput_synth_destroy(second);
            return 1;
        }
    }

    SDL_Quit();
    if (!SDLop_GetRawInputStats(&after)) {
        fprintf(stderr, "final stats query failed: %s\n", SDL_GetError());
        uinput_synth_destroy(first);
        uinput_synth_destroy(second);
        return 1;
    }
    uint64_t expected = after.events_seen - before.events_seen;
    uint64_t dropped = after.poll_ring_dropped - before.poll_ring_dropped;
    uint64_t polled = 0;
    int count;
    while ((count = SDLop_PollRawEvents(events, 256)) > 0) {
        polled += (uint64_t)count;
    }

    uinput_synth_destroy(first);
    uinput_synth_destroy(second);
    if (expected <= 32768 || polled + dropped != expected) {
        fprintf(stderr,
                "test_evdev_quit_poll: FAIL (events=%llu polled=%llu dropped=%llu)\n",
                (unsigned long long)expected,
                (unsigned long long)polled,
                (unsigned long long)dropped);
        return 1;
    }
    printf("test_evdev_quit_poll: PASS (events=%llu polled=%llu dropped=%llu)\n",
           (unsigned long long)expected,
           (unsigned long long)polled,
           (unsigned long long)dropped);
    return 0;
}
