/*
  SDLop - Android libc compatibility shims.

  Bionic has no qsort_r() at any API level SDLop's minSdk covers (it only grew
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

/* _Thread_local is the C11 keyword itself; using it directly avoids depending
 * on <threads.h> (whose availability varies across NDK versions). */
typedef int (*SDLOP_QsortRCompare)(const void *, const void *, void *);

static _Thread_local SDLOP_QsortRCompare tls_compare;
static _Thread_local void *tls_userdata;

static int qsort_r_trampoline(const void *a, const void *b)
{
    return tls_compare(a, b, tls_userdata);
}

/* GNU-style signature (void return), matching what SDL_stdlib.c's SDL_qsort_r()
 * expects and glibc's own qsort_r declaration. */
void qsort_r(void *base, size_t nmemb, size_t size, SDLOP_QsortRCompare compare, void *userdata)
{
    SDLOP_QsortRCompare saved_compare = tls_compare;
    void *saved_userdata = tls_userdata;
    tls_compare = compare;
    tls_userdata = userdata;
    qsort(base, nmemb, size, qsort_r_trampoline);
    tls_compare = saved_compare;
    tls_userdata = saved_userdata;
}

#endif /* __ANDROID__ */
