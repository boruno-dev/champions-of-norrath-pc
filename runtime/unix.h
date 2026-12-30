/* Linux and macOS: included before every file (build.sh, -include). What the Windows and Vita compilers give by themselves */
#ifndef CON_UNIX_H
#define CON_UNIX_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdlib.h>
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>
#ifdef __APPLE__
static inline void *con_memalign(size_t a, size_t n) { void *p = NULL; return posix_memalign(&p, a < sizeof(void *) ? sizeof(void *) : a, n) ? NULL : p; }
#define memalign con_memalign
#define fseeko64 fseeko
#endif
#ifdef __aarch64__
#undef __ARM_NEON                /* the hand-written NEON is for the Vita's 32-bit ARM; here the plain C runs, as on every PC */
#endif
/* Windows gives every thread the program's 64 MB of stack, whatever is asked for; macOS 512 KB. Only what is used takes memory */
static inline int con_stacksize(pthread_attr_t *a, size_t n) { return pthread_attr_setstacksize(a, n < (8u << 20) ? 8u << 20 : n); }
static inline int con_thread(pthread_t *t, const pthread_attr_t *a, void *(*f)(void *), void *x) {
    if (a) return pthread_create(t, a, f, x);
    pthread_attr_t b; pthread_attr_init(&b); pthread_attr_setstacksize(&b, 8u << 20); int r = pthread_create(t, &b, f, x); pthread_attr_destroy(&b); return r;
}
#define pthread_attr_setstacksize con_stacksize
#define pthread_create con_thread
#endif
