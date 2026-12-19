/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Linux: the visible host. The counterpart of runtime/tools/pvz2-windows.c, on SDL2:
 * a real window the game renders into, mouse as touch, keyboard through pvz2-keys.h.
 *
 * The window target is Wayland-preferred + X11 fallback (user decision, locked): SDL2
 * picks the backend under the session, the EGL display is made on the window's own
 * platform (husk-tl-egl.c: tl_egl_set_window_platform), and a Wayland EGL that cannot
 * initialize falls back to X11 by re-executing with SDL_VIDEODRIVER=x11. The rationale
 * is this box's drivers: NVIDIA X11 EGL is the battle-tested path; Mesa is swrast-only;
 * NVIDIA-Wayland-EGL is not bet on -- if it fails, X11 takes over cleanly.
 *
 * The surface is the game's own 1748x804 and is NEVER resized: the guest reads its size
 * once at start-up and a new size before tl_pvz2_started() crashes it seconds later
 * (GAME-NOTES.md, "Start-up"), so the host holds the size by simply not offering one.
 * No frame dump here: a window surface replaces the headless pbuffer's dump role -- the
 * window IS the evidence. (linux-driver.c keeps the headless gate.)
 *
 * Usage: rfl-linux-window [APK] [data-dir]
 *   data-dir defaults to out/linux/rfl-driver-data (where the OBB and config live).
 * Environment (the TESTING.md pattern):
 *   TL_PVZ2_TAP="x,y;drag:x1,y1,x2,y2;wait:N;key:N;escape;press:<chars>;quit"
 *   TL_PVZ2_TAP_DELAY (seconds after the game started, default 3)
 *   TL_WINDOW_DEADLINE (seconds to first frame before falling back to X11, default 240)
 *   SDL_VIDEODRIVER (respect the user's choice: no backend probing, no fallback)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <ucontext.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <pthread.h>

#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <EGL/egl.h>
#include <wayland-egl.h>

#include "husk-tl-pvz2.h"
#include "husk-tl-egl.h"
#include "husk-tl-jni.h"
#include "pvz2-keys.h"

void tl_log_line(const char *fmt, ...);
void tl_set_data_dir(const char *dir);

/* The game's own surface, in pixels: the geometry every touch maps into and the size
 * the window is created at (and kept at -- see the header). */
#define GAME_W 1748
#define GAME_H 804

static atomic_int g_ready, g_failed;      /* the game thread: start returned; ok? */
static volatile int g_quit;               /* the main thread asks everyone to stop */

static void sleep_ms(long ms) { struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&ts, NULL); }
static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9; }

void tl_x64_crash_note(void) __attribute__((weak));   /* the glue's guest-call context, if linked in */
void tl_x64_crash_fn(uint64_t host_rip) __attribute__((weak));   /* the guest function at a host code address */

/* The crash report, as rich as linux-driver.c's and for the same reason: a window that
 * dies leaves nothing but the log line that names where -- and the Deck's log is all a
 * remote player has. The guest's registers and the faulting guest function are what say
 * which converted call dereferenced; the host rip alone lands in the recompiler's arena
 * and names nothing. */
static void crash_handler(int sig, siginfo_t *si, void *uc)
{
    ucontext_t *u = uc;
    tl_log_line("CRASH: signal %d (%s), rip %p, fault address %p", sig, strsignal(sig),
                (void *)(uintptr_t)u->uc_mcontext.gregs[REG_RIP], si->si_addr);
    /* The host registers at the fault: the fault address is usually a NULL register read, and which
     * register was NULL says which guest value the translated code dereferenced */
    static const int gr[] = { REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };
    for (int i = 0; i < 8; i++)
        tl_log_line("CRASH: host r%-2d %016llx", 8 + i, (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[gr[i]]);
    tl_log_line("CRASH: host rax %016llx rbx %016llx rcx %016llx rdx %016llx rsi %016llx rdi %016llx rbp %016llx rsp %016llx",
                (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RAX], (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RBX],
                (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RCX], (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RDX],
                (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RSI], (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RDI],
                (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RBP], (unsigned long long)(uintptr_t)u->uc_mcontext.gregs[REG_RSP]);
    /* The mapping the faulting instruction lives in (anonymous = the recompiler's JIT arena or a thunk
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

/* ---------------------------------------------------- the backend decision */

/* Can EGL make a Wayland display and initialize it? The host probes before committing,
 * so a Wayland session whose NVIDIA EGL cannot initialize falls back to X11 at once,
 * instead of dying after the guest has already been told the display is there. */
static int wayland_egl_ok(void *wl_display)
{
    void *egl = dlopen("libEGL.so.1", RTLD_NOW);
    if (!egl) { tl_log_line("linux: wayland probe: no libEGL.so.1 (%s)", dlerror()); return 0; }
    EGLDisplay (*gpd)(EGLenum, void *, const int *) = dlsym(egl, "eglGetPlatformDisplay");
    EGLBoolean (*init)(EGLDisplay, int *, int *) = dlsym(egl, "eglInitialize");
    EGLBoolean (*term)(EGLDisplay) = dlsym(egl, "eglTerminate");
    int ok = 0;
    if (gpd && init) {
        EGLDisplay d = gpd(0x31D8 /* EGL_PLATFORM_WAYLAND_KHR */, wl_display, NULL);
        if (!d) tl_log_line("linux: wayland probe: eglGetPlatformDisplay -> NULL (0x%x)", 0);
        else if (!init(d, NULL, NULL)) tl_log_line("linux: wayland probe: eglInitialize failed");
        else { ok = 1; tl_log_line("linux: wayland probe: EGL initializes on the Wayland display"); }
        if (term && d) term(d);
    } else tl_log_line("linux: wayland probe: libEGL has no eglGetPlatformDisplay");
    dlclose(egl);
    return ok;
}

/* Re-execute under X11: the guest runtime's state (loader, translator, EGL) is global and
 * cannot be reset in-process, so a backend change is a new process. RFL_LINUX_NO_RETRY
 * keeps the loop one round: X11 either works or the host fails. */
static void retry_on_x11(char **argv, const char *why)
{
    tl_log_line("linux: %s -- falling back to X11", why);
    if (getenv("RFL_LINUX_NO_RETRY") || getenv("SDL_VIDEODRIVER")) {
        tl_log_line("linux: no second fallback (retry already spent or backend pinned); exiting");
        exit(1);
    }
    setenv("SDL_VIDEODRIVER", "x11", 1);
    setenv("RFL_LINUX_NO_RETRY", "1", 1);
    execv("/proc/self/exe", argv);
    tl_log_line("linux: execv failed: %s", strerror(errno));
    exit(1);
}

/* ------------------------------------------------------------- the tap script */

/* The TESTING.md tap language, the subset a window needs: taps in surface pixels, waits,
 * Android key codes, Escape, typed characters, quit. Taps go through the same tl_pvz2_touch
 * a mouse does, in the surface's own coordinates, and the script proves interactivity: the
 * game answers what a finger would. */
static void do_tap(float x, float y)
{
    /* A press ends the previous edit, as dismissing Android's keyboard does -- the
     * Mac and Windows hosts do the same (pvz2-macos.m, pvz2-windows.c). The name
     * field validates and enables ACCEPT only once its edit has ended, so without
     * this the Welcome dialog's ACCEPT stays greyed for ever on a touch-only host.
     * The guest may start another edit if this press lands in a field. */
    tl_pvz2_keyboard_dismissed();
    tl_pvz2_touch(0, 1, x, y);
    sleep_ms(120);
    tl_pvz2_touch(3, 1, x, y);
    tl_log_line("linux: tap script: tap at (%.0f,%.0f)", x, y);
}

static void *tap_thread(void *arg)
{
    (void)arg;
    const char *script = getenv("TL_PVZ2_TAP");
    if (!script || !*script) return NULL;
    double delay = getenv("TL_PVZ2_TAP_DELAY") ? atof(getenv("TL_PVZ2_TAP_DELAY")) : 3.0;
    /* The guest's UI must exist before a tap means anything. tl_pvz2_started() is not
     * that point on a first launch: the Welcome dialog sits *over* the state the gate
     * reads, so the gate waits for a tap that only comes after it. Frames flowing at
     * a steady rate is the UI being live (the dialog is on screen by then), so the
     * wait is frames and time, with started as the early-out when it does fire. */
    /* Live UI means frames flowing: the wait is frames and time only. An early tl_pvz2_started()
     * is not liveness (the draw loop can report started before a frame has been presented), and
     * breaking on it here made the re-check below skip the script on fast startups. */
    double t0 = now_s();
    for (int i = 0; i < 600; i++) {
        if (atomic_load(&g_ready) && tl_pvz2_frames() > 600 && now_s() - t0 > 20) break;
        sleep_ms(500);
    }
    if (!atomic_load(&g_ready) || !(tl_pvz2_frames() > 600 && now_s() - t0 > 20)) {
        tl_log_line("linux: tap script: the game never reached a live UI; skipping");
        return NULL;
    }
    tl_log_line("linux: tap script: waiting %.1fs, then %s", delay, script);
    sleep_ms((long)(delay * 1000));
    char *copy = strdup(script), *save = NULL;
    for (char *cmd = strtok_r(copy, ";", &save); cmd; cmd = strtok_r(NULL, ";", &save)) {
        while (*cmd == ' ') cmd++;
        if (!*cmd) continue;
        if (!strcmp(cmd, "escape")) {
            tl_pvz2_request_escape();
        } else if (!strncmp(cmd, "key:", 4)) {
            int k = atoi(cmd + 4);
            tl_pvz2_key(k, 1); tl_pvz2_key(k, 0);
            tl_log_line("linux: tap script: key %d", k);
        } else if (!strncmp(cmd, "press:", 6)) {
            /* Typed text: the IME's commit, as a keyboard would send it. */
            tl_pvz2_text_action(0, cmd + 6);
            tl_log_line("linux: tap script: press %s", cmd + 6);
        } else if (!strncmp(cmd, "drag:", 5)) {
            float x1, y1, x2, y2;
            if (sscanf(cmd + 5, "%f,%f,%f,%f", &x1, &y1, &x2, &y2) == 4) {
                tl_pvz2_keyboard_dismissed();   /* a press ends the previous edit (see do_tap) */
                tl_pvz2_touch(0, 1, x1, y1);
                for (int i = 1; i <= 5; i++) {
                    sleep_ms(40);
                    tl_pvz2_touch(1, 1, x1 + (x2 - x1) * i / 5.0, y1 + (y2 - y1) * i / 5.0);
                }
                tl_pvz2_touch(3, 1, x2, y2);
                tl_log_line("linux: tap script: drag (%.0f,%.0f)->(%.0f,%.0f)", x1, y1, x2, y2);
            }
        } else if (!strncmp(cmd, "wait:", 5)) {
            sleep_ms((long)(atof(cmd + 5) * 1000));
        } else if (!strcmp(cmd, "quit")) {
            g_quit = 1;
            break;
        } else {
            float x, y;
            if (sscanf(cmd, "%f,%f", &x, &y) == 2) do_tap(x, y);
            else tl_log_line("linux: tap script: unknown command '%s'", cmd);
        }
        sleep_ms(200);
    }
    free(copy);
    return NULL;
}

/* --------------------------------------------------------------- the game thread */

static void *game_thread(void *arg)
{
    tl_ga_config *cfg = arg;
    /* TL_AUDIO=0 means silent, the knob the Windows and Mac hosts gate with before they call
     * tl_audio_install() (pvz2-windows.c's launch_game, pvz2-macos.m); the Linux install
     * honours TL_AUDIO_MUTE itself (paced silence), husk-tl-audio-linux.c. */
    void tl_audio_install(void);
    if (!getenv("TL_AUDIO") || atoi(getenv("TL_AUDIO"))) tl_audio_install();
    bool ok = tl_pvz2_start(cfg) && tl_pvz2_run();
    atomic_store(&g_ready, 1);
    atomic_store(&g_failed, !ok);
    tl_log_line("linux: driver startup %s", ok ? "complete" : "FAILED");
    return NULL;
}

/* ------------------------------------------------------------------ the window */

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <apk> [data-dir]\n", argv[0]); return 2; }
    const char *apk = argv[1];
    const char *data = argc > 2 ? argv[2] : "out/linux/rfl-driver-data";
    struct sigaction sa = { .sa_sigaction = crash_handler, .sa_flags = SA_SIGINFO };
    sigemptyset(&sa.sa_mask);
    static const int faults[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (unsigned i = 0; i < sizeof(faults) / sizeof(faults[0]); i++) sigaction(faults[i], &sa, NULL);
    tl_set_data_dir(data);
    tl_jni_set_trace(getenv("TL_JNI_TRACE") ? atoi(getenv("TL_JNI_TRACE")) : 1);
    tl_log_line("linux: window host: apk=%s data=%s (surface %dx%d, never resized)", apk, data, GAME_W, GAME_H);

    /* The game's data (1.3 GB of OBB) on first launch: downloaded and checked before
     * anything starts, so a slim install never boots into a game without its assets. */
    int tl_obb_ensure(const char *, const char *);
    if (tl_obb_ensure(data, apk) != 0) {
        fprintf(stderr, "linux: no game data and the download failed: place %s/main.675.com.ea.game.pvz2_rfl.obb under %s/sdcard/Android/obb/com.ea.game.pvz2_rfl/ or point TL_PVZ2_OBB_URLS at a link\n", data, data);
        return 1;
    }

    /* The backend, decided before SDL_Init: the user's SDL_VIDEODRIVER wins outright;
     * otherwise Wayland where a session offers it and its EGL initializes, else X11. SDL
     * picks its video driver at init and prefers X11 whenever DISPLAY is set, so on a
     * Wayland session the choice must reach SDL first -- through the hint, not the
     * environment, so the watchdog's SDL_VIDEODRIVER check still reads an unpinned backend. */
    const char *want = getenv("SDL_VIDEODRIVER");
    int is_wayland = 0;
    void *wl_display = NULL;
    if (want && !strcmp(want, "wayland")) is_wayland = 1;
    else if (!want && getenv("WAYLAND_DISPLAY")) {
        /* The probe needs a display connection: open one just to ask EGL about it. SDL
         * reopens its own later; this connection is only for the probe. */
        void *wc = dlopen("libwayland-client.so.0", RTLD_NOW);
        void *(*connect)(const char *) = wc ? dlsym(wc, "wl_display_connect") : NULL;
        if (connect) {
            wl_display = connect(NULL);
            if (!wl_display) tl_log_line("linux: cannot connect to %s", getenv("WAYLAND_DISPLAY"));
            else if (!wayland_egl_ok(wl_display)) {
                tl_log_line("linux: Wayland EGL is not usable here");
                retry_on_x11(argv, "the Wayland EGL probe failed");   /* execs or exits; never returns */
            }
        }
        if (wc) dlclose(wc);
        if (wl_display) {
            /* The probe's connection is closed before SDL takes over; is_wayland says which
             * backend to ask for, and the hint makes SDL open a Wayland window to match. */
            is_wayland = 1;
            SDL_SetHint(SDL_HINT_VIDEODRIVER, "wayland");
        }
    }

    if (SDL_Init(SDL_INIT_VIDEO) != 0) { fprintf(stderr, "linux: SDL_Init: %s\n", SDL_GetError()); return 1; }

    SDL_Window *win = SDL_CreateWindow("PvZ2 Reflourished (Linux x64)",
                                       SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       GAME_W, GAME_H, SDL_WINDOW_SHOWN);
    if (!win) { fprintf(stderr, "linux: no window: %s\n", SDL_GetError()); return 1; }

    /* The native handle the EGL layer presents into: Wayland's wl_egl_window, X11's
     * Window. SDL's Wayland backend hands out the wl_display and wl_surface; the
     * wl_egl_window is the surface wrapper eglCreateWindowSurface wants (husk-tl-egl.c
     * takes it from tl_nwindow_get(), so nothing guest-facing changes). */
    SDL_SysWMinfo wm; SDL_VERSION(&wm.version);
    void *native = NULL;
    if (!SDL_GetWindowWMInfo(win, &wm)) { fprintf(stderr, "linux: no WM info: %s\n", SDL_GetError()); return 1; }
    if (is_wayland && wm.subsystem == SDL_SYSWM_WAYLAND) {
        native = wl_egl_window_create(wm.info.wl.surface, GAME_W, GAME_H);
        tl_egl_set_window_platform(wm.info.wl.display);
        tl_log_line("linux: window is Wayland (wl_display %p, native %p)", (void *)wm.info.wl.display, native);
    } else {
        tl_egl_set_window_platform(NULL);
        native = (void *)(uintptr_t)(wm.subsystem == SDL_SYSWM_X11 ? (unsigned long)wm.info.x11.window : 0);
        tl_log_line("linux: window is X11 (Window %lu, native %p)",
                    wm.subsystem == SDL_SYSWM_X11 ? (unsigned long)wm.info.x11.window : 0, native);
    }
    if (!native) { fprintf(stderr, "linux: the window has no native handle\n"); return 1; }

    tl_ga_config cfg = {
        .apk_path = apk,
        .data_dir = data,
        .package_name = "com.ea.game.pvz2_rfl",
        .width = GAME_W,
        .height = GAME_H,
        .metal_layer = native,            /* the window surface: what tl_nwindow_get returns */
        .angle_egl = "libEGL.so.1",       /* the system EGL: NVIDIA here, the window's own platform */
        .angle_gles = "libGLESv2.so.2",
        /* A window surface replaces the frame dump's role in a normal run, but an input
         * test needs the surface's own pixels to aim at: TL_FRAME_DIR turns the dump back
         * on so a tap can be measured in the same coordinates it is sent in. */
        .frame_dir = getenv("TL_FRAME_DIR"),
        .frame_every = getenv("TL_FRAME_DIR") ? (getenv("TL_FRAME_EVERY") ? atoi(getenv("TL_FRAME_EVERY")) : 60) : 0,
    };
    pthread_t gt, tt;
    pthread_attr_t attr; pthread_attr_init(&attr); pthread_attr_setstacksize(&attr, 64u << 20);
    if (pthread_create(&gt, &attr, game_thread, &cfg) != 0) { fprintf(stderr, "linux: no game thread\n"); return 1; }
    pthread_attr_setstacksize(&attr, 256u << 20);
    pthread_create(&tt, &attr, tap_thread, NULL);

    /* The main thread: the event loop, and the watchdog that falls back to X11 when the
     * game has not drawn within the deadline. The guest renders on its own GL thread;
     * this only moves input and keeps the window alive. */
    double t0 = now_s(), deadline = getenv("TL_WINDOW_DEADLINE") ? atof(getenv("TL_WINDOW_DEADLINE")) : 240.0;
    int last_report = -1;
    while (!g_quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_QUIT:
            case SDL_WINDOWEVENT_CLOSE:
                g_quit = 1;
                break;
            case SDL_MOUSEBUTTONDOWN:
                /* 1:1: the window is the surface's own size and never changes (the
                 * start-up rule), so window pixels are surface pixels. */
                tl_pvz2_keyboard_dismissed();   /* a press ends the previous edit (see do_tap) */
                tl_pvz2_touch(0, 1, (float)e.button.x, (float)e.button.y);
                break;
            case SDL_MOUSEMOTION:
                if (e.motion.state & SDL_BUTTON_LMASK)
                    tl_pvz2_touch(1, 1, (float)e.motion.x, (float)e.motion.y);
                break;
            case SDL_MOUSEBUTTONUP:
                tl_pvz2_touch(3, 1, (float)e.button.x, (float)e.button.y);
                break;
            case SDL_TEXTINPUT:
                /* Typed characters: the IME's commit while the game's field has the
                 * keyboard (the same numbers a device sends); without a keyboard up they
                 * are nothing, and the shortcuts below are the keys' real work. */
                if (tl_pvz2_keyboard_showing()) tl_pvz2_text_action(0, e.text.text);
                break;
            case SDL_KEYDOWN: {
                int sym = e.key.keysym.sym;
                if (sym == SDLK_ESCAPE) { tl_pvz2_request_escape(); break; }       /* Android's Back */
                if (sym == SDLK_RETURN) { tl_pvz2_key(66, 1); tl_pvz2_key(66, 0); break; }
                if (sym == SDLK_BACKSPACE) {
                    if (tl_pvz2_keyboard_showing()) tl_pvz2_text_action(3, "");
                    break;
                }
                if (sym == SDLK_LCTRL || sym == SDLK_RCTRL || sym == SDLK_LALT || sym == SDLK_RALT ||
                    sym == SDLK_LGUI || sym == SDLK_RGUI) break;
                /* The reusable mapping (pvz2-keys.h): the seed packets, the shovel, the
                 * shortcuts. The scancode name is the key's own letter ("1", "Q", "Tab"). */
                const char *name = SDL_GetScancodeName(e.key.keysym.scancode);
                int slot = pvz2_slot_for_key(name, pvz2_default_slot_keys, PVZ2_DEFAULT_SHOVEL_KEY);
                if (slot >= 0 && slot < PVZ2_SLOT_COUNT) { tl_pvz2_request_seed_pick(slot); break; }
                if (slot == PVZ2_SLOT_COUNT) { tl_pvz2_request_native_shovel(); break; }
                if (!strcasecmp(name, PVZ2_DEFAULT_FAST_FORWARD_KEY)) { tl_pvz2_request_fast_forward(); break; }
                /* Space collects: the mapping this repo's hosts use (the Mac's shortcut);
                 * pvz2-keys.h carries no collect-sun key, so the letter is the host's own. */
                if (!strcasecmp(name, "Space")) { tl_pvz2_request_collect_sun(); break; }
                if (!strcasecmp(name, PVZ2_DEFAULT_PLANT_FOOD_KEY)) { tl_pvz2_request_plant_food(); break; }
                for (int i = 0; i < PVZ2_POWERUP_COUNT; i++)
                    if (!strcasecmp(name, pvz2_default_powerup_keys[i])) { tl_pvz2_request_powerup(i); break; }
                break;
            }
            default: break;
            }
        }
        int t = (int)(now_s() - t0);
        if (t != last_report && t % 10 == 0) {
            last_report = t;
            tl_log_line("linux: t=%ds started=%d frames=%lu", t, tl_pvz2_started(), tl_pvz2_frames());
        }
        /* The watchdog: a backend whose EGL cannot draw must not hold the player at a
         * dead window for minutes. X11 after Wayland is one retry; after that, fail. */
        if (!atomic_load(&g_failed) && !tl_pvz2_started() && t > (int)deadline) {
            if (is_wayland && !getenv("SDL_VIDEODRIVER") && !getenv("RFL_LINUX_NO_RETRY"))
                retry_on_x11(argv, "the game has not drawn within the deadline on Wayland");
            tl_log_line("linux: FAIL: the game has not drawn within %ds", t);
            g_quit = 1;
        }
        if (atomic_load(&g_failed)) { tl_log_line("linux: FAIL: the driver could not start"); g_quit = 1; }
        sleep_ms(50);
    }

    /* The guest saves when it is told the app is going away; then the process ends and
     * the window goes with it -- destroying the window under a live EGL surface would
     * fault the GL thread that is still drawing into it. */
    tl_log_line("linux: quitting (frames=%lu, started=%d)", tl_pvz2_frames(), tl_pvz2_started());
    tl_pvz2_lifecycle_background();
    sleep_ms(500);
    return atomic_load(&g_failed) ? 1 : 0;
}