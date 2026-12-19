/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The game's start-up on Linux x86-64, without a window: the four libraries loaded from an
 * extracted lib/arm64-v8a directory, translated by ScarletNX's recompiler into one module (kept in
 * a cache folder), then their constructors and JNI_OnLoad run as translated code. The Linux
 * counterpart of runtime/win/x64/x64-starttest.c -- and the Phase 2 gate of the port: the JNI_OnLoad
 * line below is the moment arm64 game code first runs under translation.
 *
 * Usage: rfl-linux-starttest <lib dir> [data dir] [cache dir]
 * The lib dir holds the four .so files extracted from the APK's lib/arm64-v8a; each is loaded by
 * full path, which makes the loader register the directory as the app's own search folder, so
 * the libraries' DT_NEEDED dependencies resolve there by soname.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <signal.h>
#include <ucontext.h>
#include <execinfo.h>

#include "husk-tl-jni.h"
#include "husk-tl-ld.h"
#include "husk-tl-xmem.h"
#include "husk-tl-x64.h"

void tl_log_line(const char *fmt, ...);
void tl_set_data_dir(const char *dir);
void tl_x64_crash_note(void) __attribute__((weak));   /* the glue's guest-call context, if it is linked in */

/* Where a faulting instruction was and what the host stack looks like: the harness's only
 * diagnostic, since a core dump needs root to read. The top frames name the glue or the JIT. */
static void crash_handler(int sig, siginfo_t *si, void *uc)
{
    ucontext_t *u = uc;
    void *bt[24];
    int n = backtrace(bt, 24);
    tl_log_line("CRASH: signal %d (%s), rip %p, fault address %p",
                sig, strsignal(sig), (void *)(uintptr_t)u->uc_mcontext.gregs[REG_RIP], si->si_addr);
    backtrace_symbols_fd(bt, n < 0 ? 0 : n, 2);
    if (tl_x64_crash_note) tl_x64_crash_note();   /* the guest's registers and call stack, as Windows' VEH does */
    _exit(128 + sig);
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

static tl_lib *load(const char *dir, const char *name)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    uint64_t t0 = now_ms();
    tl_lib *L = tl_ld_load(path);
    tl_log_line("start: load %s -> %s (%llu ms)", name, L ? "ok" : "FAILED", (unsigned long long)(now_ms() - t0));
    return L;
}

static int onload(tl_lib *L)
{
    void *fn = tl_ld_sym(L, "JNI_OnLoad");
    if (!fn) return -1;
    /* cycle-4 diagnostic: the JavaVM the guest receives, whether it is the layer's own, and the
     * GetEnv slot the guest's JNI_OnLoad will branch through. */
    void *vm = tl_jni_vm();
    const void *fns = vm ? *(const void *const *)vm : NULL;
    tl_log_line("start: diag: %s JNI_OnLoad vm=%p (is tl_jni_vm: %d) functions[6]=%p",
                tl_ld_lib_name(L), vm, vm == tl_jni_vm(), fns ? ((const void *const *)fns)[6] : NULL);
    int v = (int)tl_guest_call((uint64_t)(uintptr_t)fn, "ill", (uint64_t)(uintptr_t)vm, 0);
    tl_log_line("start: %s JNI_OnLoad -> %#x", tl_ld_lib_name(L), v);
    return v;
}

static bool init(tl_lib *L, const char *what)
{
    uint64_t t0 = now_ms();
    bool ok = tl_ld_init(L);
    tl_log_line("start: %s constructors %s (%llu ms)", what, ok ? "ran" : "FAILED", (unsigned long long)(now_ms() - t0));
    return ok;
}

/* The reverse path, which the constructors and JNI_OnLoad above never exercise: they call guest code
 * through tl_guest_call, but a host->guest callback goes through a 32-byte thunk and tl_x64_reverse.
 * Wrap a guest function and call the wrapper as a host function; libNimble's JNI_OnLoad is a trivial
 * version return, so re-running it is safe, and answering 0x10006 again is the round-trip evidence
 * that the thunk path (and its stack alignment) works. */
static void callback_smoke(tl_lib *L)
{
    void *fn = tl_ld_sym(L, "JNI_OnLoad");
    if (!fn) { tl_log_line("start: callback smoke: no JNI_OnLoad"); return; }
    int (*wrapper)(void *, void *) = (int (*)(void *, void *))(uintptr_t)tl_x64_host_fn((uint64_t)(uintptr_t)fn, "ill");
    if (!wrapper) { tl_log_line("start: callback smoke: cannot wrap %s JNI_OnLoad", tl_ld_lib_name(L)); return; }
    int v = wrapper(tl_jni_vm(), 0);
    tl_log_line("start: callback smoke: %s JNI_OnLoad via host thunk -> %#x", tl_ld_lib_name(L), v);
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <lib dir> [data dir] [cache dir]\n", argv[0]); return 2; }
    setvbuf(stdout, NULL, _IONBF, 0);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    static const int faults[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (unsigned i = 0; i < sizeof(faults) / sizeof(faults[0]); i++) sigaction(faults[i], &sa, NULL);
    tl_set_data_dir(argc > 2 ? argv[2] : "out/linux/rfl-data");
    const char *cache = argc > 3 ? argv[3] : "out/linux/x64-cache";
    char err[300] = "";
    if (!tl_xmem_open((size_t)1536 << 20, err, sizeof(err))) { tl_log_line("start: no executable memory: %s", err); return 1; }
    tl_log_line("start: region at %p", tl_xmem_base());
    /* The stub page goes into the region, before the libraries are loaded: the code range that
     * covers it is part of the translation (husk-tl-x64.c, add_lib). */
    if (!tl_x64_open(err, sizeof(err))) { tl_log_line("start: %s", err); return 1; }
    tl_jni_init();
    /* The driver's order: the C++ runtime and Nimble first, then the game, then the mod's lib. */
    tl_lib *cxx = load(argv[1], "libc++_shared.so"), *nimble = load(argv[1], "libNimble.so"),
           *game = load(argv[1], "libPVZ2.so"), *rfl = load(argv[1], "libRFLib.so");
    if (!cxx || !nimble || !game) return 1;
    tl_log_line("start: %zu unresolved imports after loading", tl_ld_unresolved_count());
    /* One module for all four, cached under the data dir: the next start with the same libraries
     * loads it instead of translating again. */
    if (!tl_x64_translate(cache, err, sizeof(err))) { tl_log_line("start: translation failed: %s", err); return 1; }
    if (!init(cxx, "libc++_shared")) return 1;
    if (!init(nimble, "libNimble")) return 1;
    if (!init(game, "libPVZ2")) return 1;
    /* The gate: these calls run translated arm64 code. JNI_OnLoad answering a version is the
     * moment the port's guest executes. */
    onload(nimble);
    if (onload(game) < 0) tl_log_line("start: libPVZ2 has no JNI_OnLoad");
    if (rfl) init(rfl, "libRFLib");
    callback_smoke(nimble);   /* the host->guest reverse path: a thunk call, not tl_guest_call */
    tl_log_line("start: done, %zu unresolved imports", tl_ld_unresolved_count());
    return 0;
}
