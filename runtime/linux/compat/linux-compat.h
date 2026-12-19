/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Included first in every runtime file built for Linux (-include in runtime/linux/cc.sh), in
 * the role runtime/win/compat/win-compat.h plays for the Windows build: the Darwin calls the
 * runtime is written against, answered in Linux terms. The headers under this directory
 * (crt_externs.h, sys/sysctl.h, mach/mach.h, libkern/OSCacheControl.h, TargetConditionals.h,
 * xlocale.h, malloc/malloc.h) stand in for the ones Linux does not have; tl-linux-compat.c
 * carries the implementations. Windows needed a whole compat library for this; Linux is
 * POSIX, so most of these are one line over a sysconf, a prctl or a pthread call.
 *
 * Nothing here changes what a file does on a Mac or on Windows: every definition below is
 * guarded on __linux__, and the Darwin code paths are untouched.
 */
#ifndef TL_LINUX_COMPAT_H
#define TL_LINUX_COMPAT_H
#if defined(__linux__)

/* pthread.h comes first so that the one-argument pthread_setname_np below does not clash with
 * glibc's two-argument declaration (the same reason win-compat.h does it). */
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* Darwin's one-argument form: the thread calling it is meant. */
int tl_linux_setname(const char *name);
#undef pthread_setname_np
#define pthread_setname_np(n) tl_linux_setname(n)

/* Darwin hands the calling thread's id out as a uint64_t. */
unsigned long tl_linux_thread_id(void);
#define pthread_threadid_np(t, out) ((void)(t), (*(out) = (uint64_t)tl_linux_thread_id(), 0))

/* Darwin's condvar wait takes a relative time; Linux's takes an absolute deadline on
 * CLOCK_REALTIME. */
int tl_linux_cond_timedwait_relative(pthread_cond_t *cv, pthread_mutex_t *mu, const struct timespec *rel);
#define pthread_cond_timedwait_relative_np(c, m, t) tl_linux_cond_timedwait_relative((c), (m), (t))

/* Darwin's: the calling thread's stack top (its highest address) and size. glibc's
 * pthread_getattr_np gives the base (the lowest address; the stack grows down) and the size,
 * so the top is base + size. When the attribute cannot be read the size comes back 0 and the
 * top NULL, which the callers' arithmetic leaves harmless. */
void *tl_linux_stack_top(pthread_t t);
size_t tl_linux_stack_size(pthread_t t);
#define pthread_get_stackaddr_np(t) tl_linux_stack_top(t)
#define pthread_get_stacksize_np(t) tl_linux_stack_size(t)

/* The monotonic clocks the runtime names after Darwin's. */
#ifndef CLOCK_UPTIME_RAW
#define CLOCK_UPTIME_RAW CLOCK_MONOTONIC
#endif
#ifndef CLOCK_MONOTONIC_RAW
#define CLOCK_MONOTONIC_RAW CLOCK_MONOTONIC
#endif

/* glibc has no PTHREAD_RECURSIVE_MUTEX_INITIALIZER (only the _NP spelling); Darwin's
 * initializer is the one the runtime's tables use. */
#ifndef PTHREAD_RECURSIVE_MUTEX_INITIALIZER
#ifdef PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP
#endif
#endif

/* Darwin's NSIG, the signal count. Linux's signals run to 64 (the real-time ones), so the
 * bound is 65; glibc carries no such macro. */
#ifndef NSIG
#define NSIG 65
#endif

/* The guest's signal 30 (SIGPWR, Boehm's stop-the-world signal) maps to Darwin's SIGINFO in
 * the shim's table; Linux has SIGPWR itself at the same number. */
#ifndef SIGINFO
#define SIGINFO SIGPWR
#endif

/* Darwin's funopen: a stdio stream over the caller's callbacks (tl-linux-compat.c builds it
 * on fopencookie). */
#include <stdio.h>
FILE *funopen(const char *path, int (*readfn)(void *, char *, int), int (*writefn)(void *, const char *, int),
              fpos_t (*seekfn)(void *, fpos_t, int), int (*closefn)(void *));

/* Memory the guest can free: Android code frees with free() what it got from
 * memalign/posix_memalign, and glibc cannot free an aligned block that way. So every
 * allocation the runtime or the guest makes goes through tl_malloc and friends, which keep
 * a header in front of each block sized in Android's size classes (the game writes past the
 * end of some objects -- repo issue #45 -- and the classes' slack absorbs it, as on Windows).
 * tl_free also takes a plain glibc block (one a libc function returned), told apart by the
 * header's magic. Same shape as win-compat.h's block, which this mirrors. */
void *tl_malloc(size_t n);
void *tl_calloc(size_t n, size_t m);
void *tl_realloc(void *p, size_t n);
void  tl_free(void *p);
int   tl_posix_memalign(void **out, size_t align, size_t n);
void *tl_memalign(size_t align, size_t n);
size_t tl_malloc_usable_size(const void *p);
char *tl_strdup(const char *s);
char *tl_strndup(const char *s, size_t n);

/* strlcpy/strlcat entered glibc in 2.38; the bionic stand-in's symbol tables
 * (husk-tl-bionic-str.c) name them on every host, so an older glibc (the bookworm
 * compat build, 2.36) gets them here rather than failing to compile. */
#if defined(__GLIBC__) && (__GLIBC__ < 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ < 38))
#include <string.h>
static inline size_t tl_strlcpy(char *d, const char *s, size_t n)
{ size_t l = strlen(s); if (n) { size_t k = l < n - 1 ? l : n - 1; memcpy(d, s, k); d[k] = 0; } return l; }
static inline size_t tl_strlcat(char *d, const char *s, size_t n)
{ size_t dl = strnlen(d, n), sl = strlen(s); if (dl == n) return n + sl;
  size_t r = sl >= n - dl ? n - dl - 1 : sl; memcpy(d + dl, s, r); d[dl + r] = 0; return dl + r; }
#define strlcpy tl_strlcpy
#define strlcat tl_strlcat
#include <wchar.h>
#include <wctype.h>
static inline size_t tl_wcslcpy(wchar_t *d, const wchar_t *s, size_t n)
{ size_t l = wcslen(s); if (n) { size_t k = l < n - 1 ? l : n - 1; wmemcpy(d, s, k); d[k] = 0; } return l; }
static inline size_t tl_wcslcat(wchar_t *d, const wchar_t *s, size_t n)
{ size_t dl = wcsnlen(d, n), sl = wcslen(s); if (dl == n) return n + sl;
  size_t r = sl >= n - dl ? n - dl - 1 : sl; wmemcpy(d + dl, s, r); d[dl + r] = 0; return dl + r; }
static inline int tl_wcscasecmp(const wchar_t *a, const wchar_t *b)
{ for (;;) { int ca = towlower(*a), cb = towlower(*b);
  if (ca != cb) return ca - cb; if (!*a) return 0; a++; b++; } }
static inline int tl_wcsncasecmp(const wchar_t *a, const wchar_t *b, size_t n)
{ for (size_t i = 0; i < n; i++) { if (a[i] != b[i] && towlower(a[i]) != towlower(b[i])) return towlower(a[i]) - towlower(b[i]);
  if (!a[i]) return 0; } return 0; }
#define wcslcpy tl_wcslcpy
#define wcslcat tl_wcslcat
#define wcscasecmp tl_wcscasecmp
#define wcsncasecmp tl_wcsncasecmp
#endif

#ifndef TL_LINUX_COMPAT_IMPL
#define malloc tl_malloc
#define calloc tl_calloc
#define realloc tl_realloc
#define free tl_free
#define posix_memalign tl_posix_memalign
#define memalign tl_memalign
#define strdup tl_strdup
#define strndup tl_strndup
#endif

#endif /* __linux__ */
#endif