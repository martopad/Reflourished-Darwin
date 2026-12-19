/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The Linux half of the runtime's Darwin compat layer (runtime/linux/compat): the calls the
 * runtime makes that Linux answers differently, implemented natively. Windows carries the same
 * shape in tl-win-compat.c; the difference is that Linux is POSIX, so most of these are one
 * line over a sysconf, a prctl or a pthread call.
 */
#include "compat/linux-compat.h"

#include <errno.h>
#include <mach/mach.h>
#include <sys/prctl.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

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