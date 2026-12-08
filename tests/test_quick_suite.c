/*
  One process instead of five, for the cheap tests.

  Under Wine the floor is process creation, not test code: a test that asserts
  nothing and returns still costs ~1.3 s, because a Windows process has to be
  brought up for it. Five such tests cost five startups. This runs the same five
  bodies in one process.

  How it works: each source's `main` is compiled with -Dmain=<name>_main, so
  its symbol becomes test_ring_main etc. instead of main. Nothing else in those
  files changes - their own static CHECK/failures state stays private to their
  translation unit, which is what makes this safe: the tests cannot see each
  other's helpers.

  Exit codes are combined rather than overwritten. 77 means SKIP everywhere in
  this tree (CTest's SKIP_RETURN_CODE), and a failure must not be hidden by a
  later test returning 0, so a failure wins over a skip which wins over success.
  Each section also prints its own name, so a failure in the log still says
  which test it came from.
*/
#include <stdio.h>

int test_ring_main(void);
int test_layouts_main(void);
int test_iconv_main(void);
int test_threads_main(void);
int test_events_main(void);

typedef int (*test_fn)(void);

static int run(const char *name, test_fn fn)
{
    const int rc = fn();
    printf("  [%s] -> %d\n", name, rc);
    return rc;
}

int main(void)
{
    static const struct {
        const char *name;
        test_fn fn;
    } suite[] = {
        { "test_ring", test_ring_main },
        { "test_events", test_events_main },
        { "test_layouts", test_layouts_main },
        { "test_iconv", test_iconv_main },
        { "test_threads", test_threads_main },
    };
    int worst = 0;
    size_t i;

    for (i = 0; i < sizeof(suite) / sizeof(suite[0]); i++) {
        const int rc = run(suite[i].name, suite[i].fn);
        if (rc == 0) {
            continue;
        }
        /* 77 is a skip: remember it, but let a real failure replace it */
        if (worst == 0 || (worst == 77 && rc != 77)) {
            worst = rc;
        }
    }
    if (worst != 0) {
        printf("test_quick_suite: %d\n", worst);
    }
    return worst;
}
