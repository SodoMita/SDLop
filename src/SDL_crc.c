/*
  SDLop - checksums and hashes (SDL_crc16, SDL_crc32, SDL_murmur3_32),
  split from SDL_stdlib.c (SDL3 src/stdlib layout: SDL_crc16.c,
  SDL_crc32.c, SDL_murmur3.c; algorithms bit-identical to SDL3).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "internal/sdlop_internal.h"

/* ------------------------------------------------------------------ */
/* Checksums / hashes (SDL3 algorithms, do not change)                 */
/* ------------------------------------------------------------------ */

static Uint16 crc16_for_byte(Uint8 r)
{
    Uint16 crc = 0;
    for (int i = 0; i < 8; ++i) {
        crc = (Uint16)((((crc ^ r) & 1) ? 0xA001 : 0) ^ (crc >> 1));
        r >>= 1;
    }
    return crc;
}

Uint16 SDL_crc16(Uint16 crc, const void *data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        crc = (Uint16)(crc16_for_byte((Uint8)crc ^ ((const Uint8 *)data)[i]) ^ (crc >> 8));
    }
    return crc;
}

static Uint32 crc32_for_byte(Uint32 r)
{
    for (int i = 0; i < 8; ++i) {
        r = ((r & 1) ? 0 : (Uint32)0xEDB88320L) ^ (r >> 1);
    }
    return r ^ (Uint32)0xFF000000L;
}

Uint32 SDL_crc32(Uint32 crc, const void *data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        crc = crc32_for_byte((Uint8)crc ^ ((const Uint8 *)data)[i]) ^ (crc >> 8);
    }
    return crc;
}

static inline Uint32 murmur_32_scramble(Uint32 k)
{
    k *= 0xcc9e2d51;
    k = (k << 15) | (k >> 17);
    k *= 0x1b873593;
    return k;
}

Uint32 SDL_murmur3_32(const void *data, size_t len, Uint32 seed)
{
    const Uint8 *bytes = (const Uint8 *)data;
    Uint32 hash = seed;
    Uint32 k;
    for (size_t i = len >> 2; i--;) {
        memcpy(&k, bytes, sizeof(Uint32));
        k = SDL_Swap32LE(k);
        bytes += sizeof(Uint32);
        hash ^= murmur_32_scramble(k);
        hash = (hash << 13) | (hash >> 19);
        hash = hash * 5 + 0xe6546b64;
    }
    size_t left = (len & 3);
    if (left) {
        k = 0;
        for (size_t i = left; i--;) {
            k <<= 8;
            k |= bytes[i];
        }
        hash ^= murmur_32_scramble(k);
    }
    hash ^= (Uint32)len;
    hash ^= hash >> 16;
    hash *= 0x85ebca6b;
    hash ^= hash >> 13;
    hash *= 0xc2b2ae35;
    hash ^= hash >> 16;
    return hash;
}

