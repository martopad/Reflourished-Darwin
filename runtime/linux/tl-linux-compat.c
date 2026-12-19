/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The Linux half of the runtime's Darwin compat layer (runtime/linux/compat): the calls the
 * runtime makes that Linux answers differently, implemented natively. Windows carries the same
 * shape in tl-win-compat.c; the difference is that Linux is POSIX, so most of these are one
 * line over a sysconf, a prctl or a pthread call.
 */
/* This file implements the allocator the header below redirects malloc and friends to, so
 * the redirects must be off here (the same guard win-compat.c uses); the #undefs keep the
 * plain names even if another header redefines them. */
#define TL_LINUX_COMPAT_IMPL
#include "compat/linux-compat.h"
#undef malloc
#undef calloc
#undef realloc
#undef free
#undef posix_memalign
#undef memalign
#undef strdup
#undef strndup

#include <errno.h>
#include <mach/mach.h>
#include <sys/prctl.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <malloc.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdarg.h>
#include <pthread.h>
#include <time.h>
#include <sys/random.h>

/* --------------------------------------------------------------------- log
 *
 * The runtime's one logging line, the same shape as Windows' (husk-tl-bionic-win.c): a
 * timestamped line to stderr, and to a file when one is opened. Windows gets its clock from
 * QueryPerformanceCounter; Linux from CLOCK_MONOTONIC, and its lock from a pthread mutex --
 * the log is written from the loader thread and from guest threads alike once the game runs. */
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_log_file;
static struct timespec g_log_t0;
static int g_log_t0_set;

/* Each start begins its own log; a restart to fit the window is the same session and appends to it. */
void tl_linux_log_open_mode(const char *path, int append)
{
    pthread_mutex_lock(&g_log_lock);
    if (g_log_file) fclose(g_log_file);
    g_log_file = path ? fopen(path, append ? "a" : "w") : NULL;
    pthread_mutex_unlock(&g_log_lock);
}

void tl_linux_log_open(const char *path) { tl_linux_log_open_mode(path, 0); }

void tl_log_line(const char *fmt, ...)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    pthread_mutex_lock(&g_log_lock);
    if (!g_log_t0_set) { g_log_t0 = now; g_log_t0_set = 1; }
    double t = (double)(now.tv_sec - g_log_t0.tv_sec) + (double)(now.tv_nsec - g_log_t0.tv_nsec) / 1e9;
    char line[4096];
    int n = snprintf(line, sizeof(line), "[%7.3f] ", t);
    va_list ap; va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
    va_end(ap);
    fputs(line, stderr); fputc('\n', stderr); fflush(stderr);
    if (g_log_file) { fputs(line, g_log_file); fputc('\n', g_log_file); fflush(g_log_file); }
    pthread_mutex_unlock(&g_log_lock);
}

/* Darwin's funopen: a stdio stream over the caller's callbacks. Linux's GNU fopencookie is
 * the same shape; the adapters cast between the two signatures. */
struct funopen_cookie {
    int (*readfn)(void *, char *, int);
    int (*writefn)(void *, const char *, int);
    fpos_t (*seekfn)(void *, fpos_t, int);
    int (*closefn)(void *);
};
static ssize_t funopen_rd(void *c, char *buf, size_t n) { return ((struct funopen_cookie *)c)->readfn(c, buf, (int)n); }
static ssize_t funopen_wr(void *c, const char *buf, size_t n) { return ((struct funopen_cookie *)c)->writefn(c, buf, (int)n); }
static int funopen_seek(void *c, off64_t *pos, int whence)
{
    /* glibc's cookie seek answers an int and the new offset through a pointer; the guest's
     * callback is bionic's funopen shape (an fpos_t in, an fpos_t out). fpos_t and off64_t
     * are both one word on 64-bit, so the offset crosses by its bytes. The guest's callback
     * answers (fpos_t)-1 on failure, which glibc's contract wants as -1 here -- a seek that
     * failed must not report success. */
    fpos_t p, r;
    memcpy(&p, pos, sizeof(p) < sizeof(*pos) ? sizeof(p) : sizeof(*pos));
    r = ((struct funopen_cookie *)c)->seekfn(c, p, whence);
    fpos_t bad = { .__pos = -1 };
    if (memcmp(&r, &bad, sizeof(r)) == 0) return -1;
    memcpy(pos, &r, sizeof(*pos) < sizeof(r) ? sizeof(*pos) : sizeof(r));
    return 0;
}
static int funopen_close(void *c) { return ((struct funopen_cookie *)c)->closefn(c); }
FILE *funopen(const char *path, int (*readfn)(void *, char *, int), int (*writefn)(void *, const char *, int),
              fpos_t (*seekfn)(void *, fpos_t, int), int (*closefn)(void *))
{
    struct funopen_cookie *ck = malloc(sizeof(*ck));
    if (!ck) return NULL;
    ck->readfn = readfn; ck->writefn = writefn; ck->seekfn = seekfn; ck->closefn = closefn;
    cookie_io_functions_t fns = { funopen_rd, funopen_wr, funopen_seek, funopen_close };
    /* Darwin's path argument is a label, not a mode; fopencookie's second argument is a mode,
     * so a fixed read-write mode goes in -- the cookie's callbacks decide what works. */
    (void)path;
    return fopencookie(ck, "r+", fns);
}

int tl_linux_setname(const char *name)
{
    /* prctl(PR_SET_NAME) is what pthread_setname_np does on Linux, and it truncates the name
     * to 15 characters plus the NUL, as Darwin's one-argument form does. */
    return prctl(PR_SET_NAME, name, 0, 0, 0);
}

unsigned long tl_linux_thread_id(void) { return syscall(SYS_gettid); }

int tl_linux_cond_timedwait_relative(pthread_cond_t *cv, pthread_mutex_t *mu, const struct timespec *rel)
{
    /* Darwin's relative wait, as Linux's absolute one: the deadline is now plus the relative
     * time, on the clock pthread_cond_timedwait reads. */
    struct timespec abs, now;
    if (!rel) return EINVAL;
    clock_gettime(CLOCK_REALTIME, &now);
    abs.tv_sec = now.tv_sec + rel->tv_sec;
    abs.tv_nsec = now.tv_nsec + rel->tv_nsec;
    if (abs.tv_nsec >= 1000000000L) { abs.tv_sec += abs.tv_nsec / 1000000000L; abs.tv_nsec %= 1000000000L; }
    return pthread_cond_timedwait(cv, mu, &abs);
}

static int stack_of(pthread_t t, void **base, size_t *size)
{
    pthread_attr_t a;
    if (pthread_getattr_np(t, &a) != 0) return -1;
    int r = pthread_attr_getstack(&a, base, size);
    pthread_attr_destroy(&a);
    return r;
}

/* Darwin's stack top is the highest address of the stack; glibc gives the base (the lowest,
 * the stack grows down), so the top is base + size. */
void *tl_linux_stack_top(pthread_t t)
{
    void *base = NULL; size_t size = 0;
    if (stack_of(t, &base, &size) != 0 || !base) return NULL;
    return (char *)base + size;
}
size_t tl_linux_stack_size(pthread_t t)
{
    void *base = NULL; size_t size = 0;
    if (stack_of(t, &base, &size) != 0) return 0;
    return size;
}

/* Darwin's sysctl for the two names the runtime asks; Linux answers them from sysconf. */
int sysctlbyname(const char *name, void *out, size_t *len, void *newp, size_t newlen)
{
    (void)newp; (void)newlen;
    uint64_t v;
    if (!strcmp(name, "hw.memsize")) v = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
    else if (!strcmp(name, "hw.ncpu")) v = (uint64_t)sysconf(_SC_NPROCESSORS_ONLN);
    else return -1;                                  /* only the names the runtime asks */
    if (!out || !len || *len < sizeof(v)) return -1;
    memcpy(out, &v, sizeof(v));
    *len = sizeof(v);
    return 0;
}

/* The one Mach call the driver makes unguarded (its memory diagnostic): the resident size,
 * as the Mac's TASK_VM_INFO gives it, from /proc/self/statm's resident pages. Note this is the
 * resident set, which over-reports against Darwin's phys_footprint (which also counts
 * compressed and internal pages); the driver only prints it, so the over-report is harmless. */
kern_return_t tl_linux_task_info(task_vm_info_data_t *info)
{
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return 1;
    unsigned long size = 0, resident = 0;
    int ok = fscanf(f, "%lu %lu", &size, &resident) == 2;
    fclose(f);
    if (!ok) return 1;
    info->phys_footprint = resident * (uint64_t)sysconf(_SC_PAGESIZE);
    return KERN_SUCCESS;
}

/* --------------------------------------------------------------- allocator
 *
 * The size-class allocator ported from win/tl-win-compat.c, block for block: the same header,
 * the same classes, the same free/realloc discipline. Linux has one C library where Windows has
 * the CRT, so the only substitutions are _msize for malloc_usable_size and the heap's name. */

/* The header in front of every block: the C library block it lives in, its size, and a magic. */
typedef struct { void *raw; uint32_t size_lo, magic; } tl_hdr;
#define TL_MAGIC 0x7e57a11cu
_Static_assert(sizeof(tl_hdr) == 16, "the header keeps blocks 16-byte aligned");

static void *carve(void *raw, size_t align, size_t n)
{
    if (!raw) return NULL;
    uintptr_t p = ((uintptr_t)raw + sizeof(tl_hdr) + align - 1) & ~(uintptr_t)(align - 1);
    tl_hdr *h = (tl_hdr *)p - 1;
    h->raw = raw; h->size_lo = (uint32_t)n; h->magic = TL_MAGIC;
    return (void *)p;
}

static tl_hdr *hdr_of(const void *p) { return p ? (tl_hdr *)p - 1 : NULL; }
static int ours(const void *p) { return p && hdr_of(p)->magic == TL_MAGIC; }

/* A block is as big as Android's allocator would make it: its size classes, four per doubling
 * (664 bytes is a 768-byte block there), and whole pages past 64 KiB. The game writes past the
 * end of some objects -- a 664-byte object, an animated one, takes a byte at +664 as Holiday
 * Mashup's levels start -- which Android's slack (and the Mac's 16-byte rounding) absorb, but
 * an exact-size block on the C library's heap gets its neighbour's header damaged, and a later
 * free closes the game without a word (issue #45, heap corruption). */
static size_t size_class(size_t n)
{
    if (n <= 16) return 16;
    if (n <= 128) return (n + 15) & ~(size_t)15;
    if (n > 65536) return n > SIZE_MAX - 4096 ? n : (n + 4095) & ~(size_t)4095;
    size_t p = 128;
    while (p * 2 < n) p *= 2;
    size_t step = p / 4;
    return (n + step - 1) / step * step;
}

void *tl_malloc(size_t n) { size_t c = size_class(n); return carve(malloc(c + sizeof(tl_hdr)), 16, c); }
void *tl_calloc(size_t n, size_t m)
{
    if (m && n > SIZE_MAX / m) return NULL;
    void *p = tl_malloc(n * m);
    if (p) memset(p, 0, n * m);
    return p;
}
size_t tl_malloc_usable_size(const void *p)
{
    if (!p) return 0;
    if (!ours(p)) return malloc_usable_size((const void *)p);
    tl_hdr *h = hdr_of(p);
    return malloc_usable_size(h->raw) - (size_t)((const uint8_t *)p - (const uint8_t *)h->raw);
}
void tl_free(void *p)
{
    if (!p) return;
    if (!ours(p)) { free(p); return; }
    tl_hdr *h = hdr_of(p);
    void *raw = h->raw;
    h->magic = 0;
    free(raw);
}
void *tl_realloc(void *p, size_t n)
{
    if (!p) return tl_malloc(n);
    if (!n) { tl_free(p); return NULL; }
    size_t have = tl_malloc_usable_size(p);
    if (n <= have && ours(p) && (const uint8_t *)p - (const uint8_t *)hdr_of(p)->raw == sizeof(tl_hdr)) return p;
    void *q = tl_malloc(n);
    if (!q) return NULL;
    memcpy(q, p, have < n ? have : n);
    tl_free(p);
    return q;
}
int tl_posix_memalign(void **out, size_t align, size_t n)
{
    if (align < 16) align = 16;
    if (align & (align - 1)) return 22; /* EINVAL */
    n = size_class(n);
    void *p = carve(malloc(n + sizeof(tl_hdr) + align), align, n);
    if (!p) return 12; /* ENOMEM */
    *out = p;
    return 0;
}
void *tl_memalign(size_t align, size_t n) { void *p = NULL; return tl_posix_memalign(&p, align, n) ? NULL : p; }
char *tl_strdup(const char *s) { size_t n = strlen(s) + 1; char *d = tl_malloc(n); if (d) memcpy(d, s, n); return d; }
char *tl_strndup(const char *s, size_t n)
{
    size_t l = 0; while (l < n && s[l]) l++;
    char *d = tl_malloc(l + 1);
    if (d) { memcpy(d, s, l); d[l] = 0; }
    return d;
}

/* UUIDs, the way Windows' tl-win-compat.c carries them: the driver's device id asks for a
 * random v4, and libuuid is not part of the base system on every distro, so both are made
 * here -- the randomness from getrandom(), the unparse a snprintf. */
typedef unsigned char uuid_t[16];
void uuid_generate_random(uuid_t out)
{
    /* getrandom is the source; when it fails the device id becomes predictable, so the fallback
     * says so once instead of answering silently, and seeds itself from pid and time rather
     * than from rand()'s fixed default seed. */
    if (getrandom(out, 16, 0) != 16) {
        static int said;
        if (!said) { said = 1; tl_log_line("uuid: getrandom failed; the device id will be predictable"); }
        srandom((unsigned)(getpid() ^ (unsigned)time(NULL)));
        for (int i = 0; i < 16; i++) out[i] = (unsigned char)(rand() & 0xff);
    }
    out[6] = (unsigned char)((out[6] & 0x0F) | 0x40);
    out[8] = (unsigned char)((out[8] & 0x3F) | 0x80);
}
void uuid_unparse_lower(const uuid_t u, char *o)
{
    snprintf(o, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}