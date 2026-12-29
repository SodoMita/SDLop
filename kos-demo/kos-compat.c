/* KolibriOS libc compat stubs (linker satisfiers, never in the happy path). */
#include <stdlib.h>
#include <string.h>
#include <spawn.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>

char *environ[1] = { NULL };

int setenv(const char *n, const char *v, int o) { (void)n; (void)v; (void)o; return 0; }
int unsetenv(const char *n) { (void)n; return 0; }
int poll(struct pollfd *f, nfds_t n, int t) { (void)f; (void)n; (void)t; return 0; }
int pipe(int fds[2]) { (void)fds; return -1; }
int fcntl(int fd, int c, ...) { (void)fd; (void)c; return -1; }
int getpid(void) { return 1; }
int gethostname(char *a, size_t b) { (void)a; (void)b; return -1; }
int fork(void) { return -1; }
int waitpid(int p, int *s, int o) { (void)p; (void)s; (void)o; return -1; }
int setsid(void) { return -1; }
int dup2(int a, int b) { (void)a; (void)b; return -1; }
int execvp(const char *f, char *const av[]) { (void)f; (void)av; return -1; }
int posix_spawn_file_actions_init(posix_spawn_file_actions_t *a) { (void)a; return 0; }
int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *a) { (void)a; return 0; }
int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *a, int fd, const char *p, int of, mode_t m)
{ (void)a; (void)fd; (void)p; (void)of; (void)m; return 0; }
int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *a, int f, int n)
{ (void)a; (void)f; (void)n; return 0; }
int posix_spawnp(int *p, const char *f, const posix_spawn_file_actions_t *a,
                 const posix_spawnattr_t *at, char *const av[], char *const ev[])
{ (void)p; (void)f; (void)a; (void)at; (void)av; (void)ev; return -1; }
