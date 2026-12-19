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
#include <sys/stat.h>

#include "husk-tl-pvz2.h"

void tl_log_line(const char *fmt, ...);
void tl_set_data_dir(const char *dir);

static void sleep_ms(long ms) { struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&ts, NULL); }

int main(int argc, char **argv)
{
    const char *apk = argc > 1 ? argv[1] : "/home/martin/Coding/pvz2_reflourished_linux/PvZ2 Reflourished 1.5.0.apk";
    const char *data = argc > 2 ? argv[2] : "/tmp/opencode/rfl-driver-data";
    const char *frames = argc > 3 ? argv[3] : "/tmp/opencode/rfl-frames";
    mkdir(data, 0777);
    mkdir(frames, 0777);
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
