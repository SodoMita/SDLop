/*
  SDLop - Android libc compatibility shims.

  Bionic has no qsort_r() at any API level DriftKeys targets (it only grew
  one much later, with a different argument order than glibc/BSD), so
  SDL_stdlib.c's direct call to the GNU-signature qsort_r() needs a stand-in.
  Implemented with plain libc qsort() plus a thread-local trampoline context,
  which is fine: SDLop only calls SDL_qsort_r() from a handful of one-shot,
  single-threaded sorts (never concurrently from two threads at once).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifdef __ANDROID__

#include <stddef.h>
#include <stdlib.h>
#include <threads.h>

typedef int (*SDLOP_QsortRCompare)(const void *, const void *, void *);

static thread_local SDLOP_QsortRCompare tls_compare;
static thread_local void *tls_userdata;

static int qsort_r_trampoline(const void *a, const void *b)
{
    return tls_compare(a, b, tls_userdata);
}

/* GNU-style signature, matching what SDL_stdlib.c's SDL_qsort_r() expects. */
int qsort_r(void *base, size_t nmemb, size_t size, SDLOP_QsortRCompare compare, void *userdata)
{
    SDLOP_QsortRCompare saved_compare = tls_compare;
    void *saved_userdata = tls_userdata;
    tls_compare = compare;
    tls_userdata = userdata;
    qsort(base, nmemb, size, qsort_r_trampoline);
    tls_compare = saved_compare;
    tls_userdata = saved_userdata;
    return 0;
}

#endif /* __ANDROID__ */
