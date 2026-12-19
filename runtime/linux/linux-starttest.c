/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The Linux start-up test (Phase 1 of the port): load the game's libraries from an extracted
 * lib/arm64-v8a directory, run their constructors, in the order the driver uses -- the Linux
 * counterpart of runtime/win/win-starttest.c. No window, no GL, and no guest code runs: the
 * constructors go through the translation layer's guest-call seam, which until Phase 2's
 * recompiler lands answers "no translation here" (husk-tl-linux-standins.c). The deepest point
 * this reaches is mapping, relocation and the loader's bookkeeping; tl_pvz2_started() needs the
 * game actually executing arm64 code.
 *
 * Usage: rfl-linux-starttest <lib dir> [data dir]
 * The lib dir holds the four .so files extracted from the APK's lib/arm64-v8a; each is loaded by
 * full path, which makes the loader register the directory as the app's own search folder, so
 * the libraries' DT_NEEDED dependencies resolve there by soname.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "husk-tl-ld.h"
#include "husk-tl-xmem.h"
#include "husk-tl-jni.h"

void tl_log_line(const char *fmt, ...);
void tl_set_data_dir(const char *dir);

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

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <lib dir> [data dir]\n", argv[0]); return 2; }
    setvbuf(stdout, NULL, _IONBF, 0);
    tl_set_data_dir(argc > 2 ? argv[2] : "/tmp/opencode/rfl-linux-data");
    char err[200] = "";
    if (!tl_xmem_open((size_t)1536 << 20, err, sizeof(err))) { tl_log_line("start: no executable memory: %s", err); return 1; }
    tl_jni_init();
    /* The driver's order: the C++ runtime and Nimble first, then the game, then the mod's lib. */
    tl_lib *cxx = load(argv[1], "libc++_shared.so"), *nimble = load(argv[1], "libNimble.so"), *game = load(argv[1], "libPVZ2.so");
    if (!cxx || !nimble || !game) return 1;
    tl_log_line("start: %zu unresolved imports after loading", tl_ld_unresolved_count());
    /* Each init runs the library's constructors; on Linux they go through tl_guest_call, which
     * Phase 2's recompiler makes real -- the stand-in logs the first call and returns 0, so a
     * "ran" line here means the loader walked the constructor lists, not that guest code ran. */
    if (!tl_ld_init(cxx)) { tl_log_line("start: libc++ constructors failed"); return 1; }
    tl_log_line("start: libc++_shared constructors walked (no guest code executed -- Phase 1)");
    if (!tl_ld_init(nimble)) { tl_log_line("start: libNimble constructors failed"); return 1; }
    tl_log_line("start: libNimble constructors walked");
    if (!tl_ld_init(game)) { tl_log_line("start: libPVZ2 constructors failed"); return 1; }
    tl_log_line("start: libPVZ2 constructors walked");
    /* JNI_OnLoad would be a guest call, so it waits for translation like everything else does. */
    tl_log_line("start: JNI_OnLoad not called (guest call -- Phase 2 boundary)");
    tl_lib *rfl = load(argv[1], "libRFLib.so");
    if (rfl && tl_ld_init(rfl)) tl_log_line("start: libRFLib constructors walked");
    tl_log_line("start: done, %zu unresolved imports (the deepest point Phase 1 reaches; tl_pvz2_started() needs execution -- Phase 2)",
                tl_ld_unresolved_count());
    return 0;
}