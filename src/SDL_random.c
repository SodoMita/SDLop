/*
  SDLop - pseudo-random numbers (SDL_rand & friends, SDL3's LCG), split
  from SDL_stdlib.c (SDL3 src/stdlib layout: SDL_random.c).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "internal/sdlop_internal.h"

/* ------------------------------------------------------------------ */
/* Pseudo-random numbers (SDL3's LCG: same sequences for same seeds)   */
/* ------------------------------------------------------------------ */

static Uint64 SDL_rand_state;
static bool SDL_rand_initialized;

void SDL_srand(Uint64 seed)
{
    if (!seed) {
        seed = SDL_GetPerformanceCounter();
    }
    SDL_rand_state = seed;
    SDL_rand_initialized = true;
}

Uint32 SDL_rand_bits_r(Uint64 *state)
{
    if (!state) {
        return 0;
    }
    *state = *state * 0xff1cd035ul + 0x05;
    return (Uint32)(*state >> 32);
}

Sint32 SDL_rand_r(Uint64 *state, Sint32 n)
{
    if (n < 0) {
        return 0;
    }
    Uint64 val = (Uint64)SDL_rand_bits_r(state) * (Uint64)n;
    return (Sint32)(val >> 32);
}

float SDL_randf_r(Uint64 *state)
{
    return (float)(SDL_rand_bits_r(state) >> (32 - 24)) * 0x1p-24f;
}

Sint32 SDL_rand(Sint32 n)
{
    if (!SDL_rand_initialized) {
        SDL_srand(0);
    }
    return SDL_rand_r(&SDL_rand_state, n);
}

float SDL_randf(void)
{
    if (!SDL_rand_initialized) {
        SDL_srand(0);
    }
    return SDL_randf_r(&SDL_rand_state);
}

Uint32 SDL_rand_bits(void)
{
    if (!SDL_rand_initialized) {
        SDL_srand(0);
    }
    return SDL_rand_bits_r(&SDL_rand_state);
}

