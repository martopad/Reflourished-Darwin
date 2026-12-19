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

void tl_log_line(const char *fmt, ...);
void tl_set_data_dir(const char *dir);
void tl_x64_crash_note(void) __attribute__((weak));   /* the glue's guest-call context, if linked in */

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
    if (tl_x64_crash_note) tl_x64_crash_note();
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
    tl_log_line("driver: apk=%s data=%s frames=%s", apk, data, frames);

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
