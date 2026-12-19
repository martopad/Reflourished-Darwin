/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Linux: drive the game to its first frame, headless.
 *
 * The counterpart of the Windows host's launch_game, stripped to the frame proof: configure
 * tl_ga_config with the APK, the native EGL sonames and a frame directory, call tl_pvz2_start
 * (which spawns the guest's GL thread and runs its activity loop), then poll tl_pvz2_started()
 * and the dumped frames until the game renders or the deadline passes. No window, no input, no
 * audio: the frame dump is the evidence the repo asks for ("nothing works until a frame").
 *
 * Usage: rfl-linux-driver [APK] [data-dir] [frame-dir]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>
#include <signal.h>
#include <ucontext.h>
#include <execinfo.h>
#include <sys/stat.h>

#include "husk-tl-pvz2.h"
#include "husk-tl-jni.h"

void tl_log_line(const char *fmt, ...);
void tl_set_data_dir(const char *dir);
void tl_x64_crash_note(void) __attribute__((weak));   /* the glue's guest-call context, if linked in */
void tl_x64_crash_fn(uint64_t host_rip) __attribute__((weak));   /* the guest function at a host code address */

/* Where a faulting instruction was, the host stack, and the guest's registers and call stack:
 * the driver's only diagnostic, since a core dump needs root to read. */
static void crash_handler(int sig, siginfo_t *si, void *uc)
{
    ucontext_t *u = uc;
    void *bt[24];
    int n = backtrace(bt, 24);
    tl_log_line("CRASH: signal %d (%s), rip %p, fault address %p",
                sig, strsignal(sig), (void *)(uintptr_t)u->uc_mcontext.gregs[REG_RIP], si->si_addr);
    backtrace_symbols_fd(bt, n < 0 ? 0 : n, 2);
    /* the host registers at the fault: the fault address is usually a NULL register read, and which
     * register was NULL says which guest value the translated code dereferenced */
    static const int gr[] = { REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };
    for (int i = 0; i < 8; i++)
        tl_log_line("CRASH: host r%-2d %016llx", 8 + i, (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[gr[i]]);
    tl_log_line("CRASH: host rax %016llx rbx %016llx rcx %016llx rdx %016llx rsi %016llx rdi %016llx rbp %016llx rsp %016llx",
                (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RAX], (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RBX],
                (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RCX], (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RDX],
                (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RSI], (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RDI],
                (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RBP], (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RSP]);
    /* the mapping the faulting instruction lives in (anonymous = the recompiler's JIT arena or a thunk
     * page; a file = host code), and the bytes around it: the faulting instruction itself */
    {
        FILE *maps = fopen("/proc/self/maps", "r");
        char line[512];
        uintptr_t rip = (uintptr_t)u->uc_mcontext.gregs[REG_RIP];
        if (maps) {
            while (fgets(line, sizeof(line), maps)) {
                unsigned long s, e;
                if (sscanf(line, "%lx-%lx", &s, &e) == 2 && s <= rip && rip < e && strchr(line, 'x')) {
                    tl_log_line("CRASH: rip map: %s", line);
                    break;
                }
            }
            fclose(maps);
        }
        const uint8_t *p = (const uint8_t *)(rip - 16);
        tl_log_line("CRASH: rip-16: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x",
                    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15], p[16], p[17], p[18], p[19]);
    }
    if (tl_x64_crash_note) tl_x64_crash_note();
    if (tl_x64_crash_fn) tl_x64_crash_fn((uintptr_t)u->uc_mcontext.gregs[REG_RIP]);
    _exit(128 + sig);
}

static void sleep_ms(long ms) { struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&ts, NULL); }

int main(int argc, char **argv)
{
    /* The APK is required: there is no default that is not a personal path or a game file in
     * the repo. The data and frame directories default under out/, which the repo ignores. */
    if (argc < 2) { fprintf(stderr, "usage: %s <apk> [data-dir] [frames-dir]\n", argv[0]); return 2; }
    const char *apk = argv[1];
    const char *data = argc > 2 ? argv[2] : "out/linux/rfl-driver-data";
    const char *frames = argc > 3 ? argv[3] : "out/linux/rfl-frames";
    mkdir(data, 0777);
    mkdir(frames, 0777);
    struct sigaction sa = { .sa_sigaction = crash_handler, .sa_flags = SA_SIGINFO };
    sigemptyset(&sa.sa_mask);
    static const int faults[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (unsigned i = 0; i < sizeof(faults) / sizeof(faults[0]); i++) sigaction(faults[i], &sa, NULL);
    tl_set_data_dir(data);
    tl_jni_set_trace(getenv("TL_JNI_TRACE") ? atoi(getenv("TL_JNI_TRACE")) : 1);
    tl_log_line("driver: apk=%s data=%s frames=%s", apk, data, frames);

    /* The game's data on first launch, as the window host does it: downloaded and
     * checked before the runtime starts, so a headless run is reproducible too. */
    int tl_obb_ensure(const char *, const char *);
    if (tl_obb_ensure(data, apk) != 0) {
        fprintf(stderr, "driver: no game data and the download failed: place the OBB under %s/sdcard/Android/obb/com.ea.game.pvz2_rfl/ or point TL_PVZ2_OBB_URLS at a link\n", data);
        return 1;
    }

    /* The native EGL sonames: the layer dlopens these and the guest's GL imports resolve
     * through them once a context exists. */
    tl_ga_config cfg = {
        .apk_path = apk,
        .data_dir = data,
        .package_name = "com.ea.game.pvz2_rfl",
        .width = 1748,
        .height = 804,
        .angle_egl = "libEGL.so.1",
        .angle_gles = "libGLESv2.so.2",
        .frame_dir = frames,
        .frame_every = 1,
    };
    tl_log_line("driver: tl_pvz2_start...");
    bool started = tl_pvz2_start(&cfg);
    tl_log_line("driver: tl_pvz2_start -> %s; tl_pvz2_run -> %s", started ? "ok" : "FAILED",
                tl_pvz2_run() ? "started" : "not started");

    /* Poll for the first frame: the GL thread sets tl_pvz2_started() after its first swap. */
    int deadline = 120;   /* seconds; a cold translation of the whole game can take minutes */
    int last_frames = -1;
    for (int t = 0; t < deadline * 2; t++) {
        sleep_ms(500);
        DIR *d = opendir(frames);
        int n = 0;
        long biggest = 0;
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (e->d_name[0] == '.') continue;
                n++;
                char p[1024]; snprintf(p, sizeof p, "%s/%s", frames, e->d_name);
                struct stat st; if (!stat(p, &st) && st.st_size > biggest) biggest = st.st_size;
            }
            closedir(d);
        }
        if (n != last_frames) { tl_log_line("driver: t=%.1fs frames=%d (biggest %ld bytes) started=%d", t * 0.5, n, biggest, tl_pvz2_started()); last_frames = n; }
        if (tl_pvz2_started() && n > 0) { tl_log_line("driver: FIRST FRAME: %d frames, biggest %ld bytes", n, biggest); break; }
    }
    tl_log_line("driver: done. started=%d", tl_pvz2_started());
    return tl_pvz2_started() ? 0 : 1;
}
