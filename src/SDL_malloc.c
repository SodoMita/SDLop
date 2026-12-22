/*
  SDLop - memory allocation (SDL_malloc & friends), split from
  SDL_stdlib.c (SDL3 src/stdlib layout: SDL_malloc.c).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "internal/sdlop_internal.h"

/* SDL_stdinc.h maps these to the libc names; we define the real symbols */
#undef SDL_memcpy
#undef SDL_memmove
#undef SDL_memset

/* ------------------------------------------------------------------ */
/* Memory                                                              */
/* ------------------------------------------------------------------ */

static void *SDLCALL real_malloc(size_t size) { return malloc(size); }
static void *SDLCALL real_calloc(size_t n, size_t size) { return calloc(n, size); }
static void *SDLCALL real_realloc(void *mem, size_t size) { return realloc(mem, size); }
static void SDLCALL real_free(void *mem) { free(mem); }

static struct
{
    SDL_malloc_func malloc_func;
    SDL_calloc_func calloc_func;
    SDL_realloc_func realloc_func;
    SDL_free_func free_func;
} s_mem = { real_malloc, real_calloc, real_realloc, real_free };

void *SDL_malloc(size_t size)
{
    if (!size) {
        size = 1; /* SDL3: never returns NULL for 0 bytes */
    }
    void *mem = s_mem.malloc_func(size);
    if (!mem) {
        SDL_OutOfMemory();
    }
    return mem;
}

void *SDL_calloc(size_t nmemb, size_t size)
{
    if (!nmemb || !size) {
        nmemb = size = 1;
    }
    void *mem = s_mem.calloc_func(nmemb, size);
    if (!mem) {
        SDL_OutOfMemory();
    }
    return mem;
}

void *SDL_realloc(void *mem, size_t size)
{
    if (!size) {
        size = 1;
    }
    void *r = s_mem.realloc_func(mem, size);
    if (!r) {
        SDL_OutOfMemory();
    }
    return r;
}

void SDL_free(void *mem)
{
    if (mem) {
        s_mem.free_func(mem);
    }
}

void SDL_GetOriginalMemoryFunctions(SDL_malloc_func *malloc_func, SDL_calloc_func *calloc_func,
                                    SDL_realloc_func *realloc_func, SDL_free_func *free_func)
{
    if (malloc_func) *malloc_func = real_malloc;
    if (calloc_func) *calloc_func = real_calloc;
    if (realloc_func) *realloc_func = real_realloc;
    if (free_func) *free_func = real_free;
}

void SDL_GetMemoryFunctions(SDL_malloc_func *malloc_func, SDL_calloc_func *calloc_func,
                            SDL_realloc_func *realloc_func, SDL_free_func *free_func)
{
    if (malloc_func) *malloc_func = s_mem.malloc_func;
    if (calloc_func) *calloc_func = s_mem.calloc_func;
    if (realloc_func) *realloc_func = s_mem.realloc_func;
    if (free_func) *free_func = s_mem.free_func;
}

bool SDL_SetMemoryFunctions(SDL_malloc_func malloc_func, SDL_calloc_func calloc_func,
                            SDL_realloc_func realloc_func, SDL_free_func free_func)
{
    if (!malloc_func) return SDL_InvalidParamError("malloc_func");
    if (!calloc_func) return SDL_InvalidParamError("calloc_func");
    if (!realloc_func) return SDL_InvalidParamError("realloc_func");
    if (!free_func) return SDL_InvalidParamError("free_func");
    s_mem.malloc_func = malloc_func;
    s_mem.calloc_func = calloc_func;
    s_mem.realloc_func = realloc_func;
    s_mem.free_func = free_func;
    return true;
}

int SDL_GetNumAllocations(void)
{
    return -1; /* allocation tracking is not compiled in (same as SDL3 release builds) */
}

void *SDL_aligned_alloc(size_t alignment, size_t size)
{
    /* SDL3 layout: over-allocate through SDL_malloc, store the original
     * pointer just below the aligned block (so SDL_SetMemoryFunctions
     * allocators work and SDL_aligned_free pairs with them). */
    if (alignment < sizeof(void *)) {
        alignment = sizeof(void *);
    }
    if ((alignment & (alignment - 1)) != 0) {
        SDL_SetError("alignment must be a power of two");
        return NULL;
    }
    size_t padding = alignment - (size % alignment);
    if (padding == alignment) {
        padding = 0;
    }
    size_t total;
#ifdef _MSC_VER
    /* MSVC has no __builtin_add_overflow; <intsafe.h> equivalents are not
       usable from C. Both operands are size_t, so the sum wrapped exactly
       when it came out smaller than either addend. */
    total = size + padding;
    if (total < size) {
        SDL_OutOfMemory();
        return NULL;
    }
    {
        const size_t extra = alignment + sizeof(void *);
        const size_t prev = total;
        total += extra;
        if (total < prev) {
            SDL_OutOfMemory();
            return NULL;
        }
    }
#else
    if (__builtin_add_overflow(size, padding, &total) ||
        __builtin_add_overflow(total, alignment + sizeof(void *), &total)) {
        SDL_OutOfMemory();
        return NULL;
    }
#endif
    Uint8 *original = (Uint8 *)SDL_malloc(total);
    if (!original) {
        return NULL;
    }
    uintptr_t addr = ((uintptr_t)original + sizeof(void *) + alignment - 1) & ~(uintptr_t)(alignment - 1);
    ((void **)addr)[-1] = original;
    return (void *)addr;
}

void SDL_aligned_free(void *mem)
{
    if (mem) {
        SDL_free(((void **)mem)[-1]);
    }
}

void *SDL_memcpy(void *dst, const void *src, size_t len)
{
    return memcpy(dst, src, len);
}

void *SDL_memmove(void *dst, const void *src, size_t len)
{
    return memmove(dst, src, len);
}

void *SDL_memset(void *dst, int c, size_t len)
{
    return memset(dst, c, len);
}

void *SDL_memset4(void *dst, Uint32 val, size_t dwords)
{
    Uint32 *p = (Uint32 *)dst;
    for (size_t i = 0; i < dwords; i++) {
        p[i] = val;
    }
    return dst;
}

