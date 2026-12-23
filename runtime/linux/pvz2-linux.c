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
 * The surface is the game's own 1748x804, capped by the screen's own bounds scaled by
 * TL_WINDOW_SCALE (default 1.0: the window is min(screen * scale, game size) -- a 1280x800
 * Deck panel gets the full 1280x800 window, matching the screen/viewport -- never larger
 * than the screen, never upscaled), and is NEVER resized: the guest reads its size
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
 *   TL_WINDOW_SCALE (display-bounds scale before the min with the game size, default 1.0)
 *   SDL_VIDEODRIVER (respect the user's choice: no backend probing, no fallback)
 *
 * A game controller is a second mouse: the sticks walk a virtual cursor over the
 * surface and its buttons tap where the cursor stands (see the gamepad section).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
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

/* The game's own surface, in pixels: the geometry every touch maps into, the size the
 * window is created at capped by the screen's bounds times TL_WINDOW_SCALE (see main),
 * and kept at (the header). */
#define GAME_W 1748
#define GAME_H 804

/* The display-bounds scale: the window is min(screen * scale, game size), and the default 1.0
 * is the raw bounds -- the window matches the Deck's screen/viewport in both gaming mode
 * (1280x800) and desktop mode (the desktop's scaled logical bounds). TL_WINDOW_SCALE overrides
 * (0.75, the old 25% desktop-mode reduction, remains available as an env knob). */
#define TL_WINDOW_SCALE_DEFAULT 1.0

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

/* --------------------------------------------------------------- the gamepad */

/* A controller is a second mouse, because touch is the only input the game answers:
 * every host here (Mac, Windows, the tap script, the mouse) feeds tl_pvz2_touch, and
 * the guest's whole input path is the engine's touch queue. So the pad drives a
 * virtual cursor over the surface -- the sticks and dpad walk it, emitting the same
 * touch-move the mouse's drag emits -- and its buttons are fingers: press sends
 * touch-down, release sends touch-up, at wherever the cursor stands. A tap is a tap,
 * a hold is a hold, and no level knows or cares that a pad did it (the mapping stays
 * generic: no hotspots, no game-specific geometry).
 *
 * The mapping (Xbox names, which SDL's controller database reports for any pad):
 *   left stick + dpad   walk the cursor (one clamped direction, stick-speed)
 *   A (cross)           the primary tap -- confirm, pick up, plant
 *   B (circle)          the cancel tap -- the same tap; what it cancels is whatever
 *                       is under the cursor, which is the game's own semantics
 *   X, Y, Start         taps like A (Start reaches the pause menu under the cursor)
 *   Left/Right trigger  secondary taps on the squeeze edge (SDL2 gives them as axes
 *                       resting at -1; pad_tick edges them like buttons)
 *   Back/Guide          deliberately not mapped: the keyboard's Escape already is
 *                       the host's Back (SDLK_ESCAPE -> tl_pvz2_request_escape)
 *
 * Optional-safe: with no controller connected -- or a box whose SDL cannot open the
 * gamecontroller subsystem -- g_pad stays NULL and every path below is behind it, so
 * the host runs exactly the code it ran before pads existed. */
static SDL_GameController *g_pad;
static int g_win_w = GAME_W, g_win_h = GAME_H;   /* the window's and the surface's size: min(screen * scale, game size), set in main */
static float g_cur_x, g_cur_y;                   /* the virtual cursor; main starts it mid-surface, once the size is known */

#define PAD_DEADZONE 0.2f        /* SDL's axes rest inside ~0.1; 0.2 is drift-free and still responsive */
#define PAD_SPEED 1100.0f        /* px/s at full deflection: the 1748-wide surface crosses in ~1.6 s */

/* One axis with the deadzone taken out and the rest rescaled to the full range, so
 * past the zone the stick still reaches speed 1. */
static float pad_axis(float v)
{
    float a = fabsf(v);
    if (a <= PAD_DEADZONE) return 0.0f;
    return (v - (v > 0 ? PAD_DEADZONE : -PAD_DEADZONE)) / (1.0f - PAD_DEADZONE);
}

/* Stick and dpad into one clamped direction: the dpad is a digital nudge on top of
 * the analog stick, and a corner of either is a straight diagonal, never faster. */
static void pad_velocity(float lx, float ly, int dleft, int dright, int dup, int ddown, float *vx, float *vy)
{
    float x = lx + (float)(dright - dleft), y = ly + (float)(ddown - dup);
    if (x > 1.0f) x = 1.0f; if (x < -1.0f) x = -1.0f;
    if (y > 1.0f) y = 1.0f; if (y < -1.0f) y = -1.0f;
    *vx = x; *vy = y;
}

/* Which buttons tap at the cursor: the faces and Start. The dpad is not here (it
 * walks, in pad_tick), the triggers are not here (SDL2 reports them as axes that
 * rest at -1, so pad_tick edges them), and Back/Guide are unmapped on purpose. */
static int pad_is_tap_button(int sdl_button)
{
    switch (sdl_button) {
    case SDL_CONTROLLER_BUTTON_A: case SDL_CONTROLLER_BUTTON_B: case SDL_CONTROLLER_BUTTON_X:
    case SDL_CONTROLLER_BUTTON_Y: case SDL_CONTROLLER_BUTTON_START:
        return 1;
    default: return 0;
    }
}

/* One loop tick: walk the cursor and tell the game where it is, and edge the
 * triggers into taps. The move goes out even with no button down -- that is the
 * cursor hovering, what a desktop's mouse sends, and the guest's queue merges
 * consecutive moves, so a walking pad costs the game one record per frame at most. */
static void pad_tick(float dt)
{
    if (!g_pad) return;
    float vx, vy;
    pad_velocity(pad_axis(SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX)),
                 pad_axis(SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY)),
                 SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT),
                 SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT),
                 SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_UP),
                 SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN), &vx, &vy);
    if (vx != 0.0f || vy != 0.0f) {
        g_cur_x += vx * PAD_SPEED * dt;
        g_cur_y += vy * PAD_SPEED * dt;
        if (g_cur_x < 0.0f) g_cur_x = 0.0f; if (g_cur_x > g_win_w - 1.0f) g_cur_x = g_win_w - 1.0f;
        if (g_cur_y < 0.0f) g_cur_y = 0.0f; if (g_cur_y > g_win_h - 1.0f) g_cur_y = g_win_h - 1.0f;
        tl_pvz2_touch(1, 1, g_cur_x, g_cur_y);
    }
    /* SDL2's triggers are axes resting at -1 and pressed at +1 (SDL3 turned them
     * into buttons; this SDL2 does not have those). A squeeze past the halfway mark
     * is the press edge: touch down on it, touch up when the finger lets go, at the
     * cursor -- a trigger tap with the same edges a face button has. */
    static int trig_down[2];
    const int trig_axis[2] = { SDL_CONTROLLER_AXIS_TRIGGERLEFT, SDL_CONTROLLER_AXIS_TRIGGERRIGHT };
    for (int i = 0; i < 2; i++) {
        int down = SDL_GameControllerGetAxis(g_pad, trig_axis[i]) > 0.0f;
        if (down && !trig_down[i]) { tl_pvz2_keyboard_dismissed(); tl_pvz2_touch(0, 1, g_cur_x, g_cur_y); }
        else if (!down && trig_down[i]) tl_pvz2_touch(3, 1, g_cur_x, g_cur_y);
        trig_down[i] = down;
    }
}

/* The controller events, as the window's event loop sees them: one pad at a time
 * (the first to arrive owns the cursor; a second is logged and ignored), buttons on
 * their real edges so a quick press is never missed between polls. */
static void pad_event(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_CONTROLLERDEVICEADDED:
        if (!g_pad) {
            g_pad = SDL_GameControllerOpen(e->cdevice.which);
            if (g_pad) tl_log_line("linux: gamepad connected: %s -- the virtual cursor starts at (%.0f,%.0f)",
                                   SDL_GameControllerName(g_pad), g_cur_x, g_cur_y);
            else tl_log_line("linux: gamepad %d could not be opened: %s", e->cdevice.which, SDL_GetError());
        } else {
            tl_log_line("linux: a second controller (%d) is ignored: the cursor follows one pad", e->cdevice.which);
        }
        break;
    case SDL_CONTROLLERDEVICEREMOVED:
        if (g_pad && e->cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pad))) {
            tl_log_line("linux: gamepad disconnected; the cursor stays at (%.0f,%.0f)", g_cur_x, g_cur_y);
            SDL_GameControllerClose(g_pad);
            g_pad = NULL;
        }
        break;
    case SDL_CONTROLLERBUTTONDOWN:
    case SDL_CONTROLLERBUTTONUP:
        if (!g_pad || !pad_is_tap_button(e->cbutton.button)) break;
        if (e->type == SDL_CONTROLLERBUTTONDOWN) {
            tl_pvz2_keyboard_dismissed();   /* a press ends the previous edit (see do_tap) */
            tl_pvz2_touch(0, 1, g_cur_x, g_cur_y);
        } else {
            tl_pvz2_touch(3, 1, g_cur_x, g_cur_y);
        }
        break;
    default: break;
    }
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
    tl_log_line("linux: window host: apk=%s data=%s (surface up to %dx%d, clamped to the screen, never resized)", apk, data, GAME_W, GAME_H);

    /* The game's data (1.3 GB of OBB) on first launch: downloaded and checked before
     * anything starts, so a slim install never boots into a game without its assets. */
    int tl_obb_ensure(const char *, const char *);
    if (tl_obb_ensure(data, apk) != 0) {
        fprintf(stderr, "linux: no game data and the download failed: place %s/main.675.com.ea.game.pvz2_rfl.obb under %s/sdcard/Android/obb/com.ea.game.pvz2_rfl/ or point TL_PVZ2_OBB_URLS at a link\n", data, data);
        return 1;
    }

    /* A hot-pack file the port corrects before the game starts (the quest-category
     * footer layout; bionic-io keeps its unlink cleanup from removing it). */
    void tl_pvz2_install_overrides(const char *);
    tl_pvz2_install_overrides(data);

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

    /* The gamepad subsystem is asked for alongside video, but it must not be able to
     * take the window down with it: a box with no controller (or no udev access for
     * SDL's joystick layer) still has to run. If the combined init fails and video
     * did not come up with it, that is a real failure; otherwise carry on pad-less --
     * g_pad stays NULL and every pad path is behind it. */
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        if (!SDL_WasInit(SDL_INIT_VIDEO)) { fprintf(stderr, "linux: SDL_Init: %s\n", SDL_GetError()); return 1; }
        tl_log_line("linux: the gamecontroller subsystem failed (%s); running without a gamepad", SDL_GetError());
    }

    /* The screen the window will live on, and the size the window is created at:
     * min(screen * scale, game size). The scale defaults to 1.0 (the raw bounds, so the
     * window matches the Deck's screen/viewport: 1280x800 in gaming mode, the desktop's
     * scaled logical bounds in desktop mode; TL_WINDOW_SCALE=0.75 restores the old 25%
     * reduction): a 1280x800 panel gets the full 1280x800, and a panel narrower than the
     * game's own 1748x804
     * never pushes the window's edges off it -- kwin centers the too-big window, so taps at
     * window-x 0..233 land beyond the panel and the seed tray is clipped away (the Deck's
     * dead in-level input). Display 0 is the one SDL_WINDOWPOS_CENTERED centers on; a query
     * that fails leaves the window at the game's own size, and a scale that is not a positive
     * number falls back to the default. The game's pixels stay 1:1 -- never upscaled -- and
     * window == surface == the size cfg carries below, so touch keeps mapping straight
     * through. */
    double scale = getenv("TL_WINDOW_SCALE") ? atof(getenv("TL_WINDOW_SCALE")) : TL_WINDOW_SCALE_DEFAULT;
    if (!(scale > 0.0) || !(scale <= 10.0)) scale = TL_WINDOW_SCALE_DEFAULT;   /* unset, garbage, NaN, inf -> the default */
    SDL_Rect bounds = { 0, 0, GAME_W, GAME_H };
    int have_bounds = SDL_GetDisplayBounds(0, &bounds) == 0;
    int scaled_w = (int)(bounds.w * scale), scaled_h = (int)(bounds.h * scale);
    int win_w = (have_bounds && scaled_w > 0 && scaled_w < GAME_W) ? scaled_w : GAME_W;
    int win_h = (have_bounds && scaled_h > 0 && scaled_h < GAME_H) ? scaled_h : GAME_H;
    g_win_w = win_w; g_win_h = win_h;
    g_cur_x = win_w * 0.5f; g_cur_y = win_h * 0.5f;

    SDL_Window *win = SDL_CreateWindow("PvZ2 Reflourished (Linux x64)",
                                       SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       win_w, win_h, SDL_WINDOW_SHOWN);
    if (!win) { fprintf(stderr, "linux: no window: %s\n", SDL_GetError()); return 1; }

    /* The native handle the EGL layer presents into: Wayland's wl_egl_window, X11's
     * Window. SDL's Wayland backend hands out the wl_display and wl_surface; the
     * wl_egl_window is the surface wrapper eglCreateWindowSurface wants (husk-tl-egl.c
     * takes it from tl_nwindow_get(), so nothing guest-facing changes). */
    SDL_SysWMinfo wm; SDL_VERSION(&wm.version);
    void *native = NULL;
    if (!SDL_GetWindowWMInfo(win, &wm)) { fprintf(stderr, "linux: no WM info: %s\n", SDL_GetError()); return 1; }
    if (is_wayland && wm.subsystem == SDL_SYSWM_WAYLAND) {
        native = wl_egl_window_create(wm.info.wl.surface, win_w, win_h);
        tl_egl_set_window_platform(wm.info.wl.display);
        tl_log_line("linux: window is Wayland (wl_display %p, native %p)", (void *)wm.info.wl.display, native);
    } else {
        tl_egl_set_window_platform(NULL);
        native = (void *)(uintptr_t)(wm.subsystem == SDL_SYSWM_X11 ? (unsigned long)wm.info.x11.window : 0);
        tl_log_line("linux: window is X11 (Window %lu, native %p)",
                    wm.subsystem == SDL_SYSWM_X11 ? (unsigned long)wm.info.x11.window : 0, native);
    }
    if (!native) { fprintf(stderr, "linux: the window has no native handle\n"); return 1; }

    /* The geometry the session actually gave the window, the screen's raw bounds the window was
     * capped by (times the scale, printed alongside it), and the surface's: a compositor that
     * scales the window (gamescope, Steam's own scaling) shows up here as a window size that is
     * not the surface's, and a screen smaller than the game's own size shows up as the window at
     * the scaled bounds -- the first thing a remote log needs to see when taps land in the wrong
     * place or part of the UI is clipped away. */
    {
        int ww = 0, wh = 0;
        SDL_GetWindowSize(win, &ww, &wh);
        tl_log_line("linux: window geometry %dx%d (display %dx%d+%d+%d, scale %.2f, driver %s) vs surface %dx%d",
                    ww, wh, bounds.w, bounds.h, bounds.x, bounds.y, scale,
                    SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "?", win_w, win_h);
    }

    tl_ga_config cfg = {
        .apk_path = apk,
        .data_dir = data,
        .package_name = "com.ea.game.pvz2_rfl",
        .width = win_w,
        .height = win_h,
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
    double last_tick = now_s();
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
                 * start-up rule), so window pixels are surface pixels. The line is the
                 * evidence a remote log needs: what the session handed the host, before
                 * any mapping of ours could hide it. */
                tl_log_line("linux: input: mouse down at (%d,%d)", e.button.x, e.button.y);
                tl_pvz2_keyboard_dismissed();   /* a press ends the previous edit (see do_tap) */
                tl_pvz2_touch(0, 1, (float)e.button.x, (float)e.button.y);
                break;
            case SDL_MOUSEMOTION:
                if (e.motion.state & SDL_BUTTON_LMASK)
                    tl_pvz2_touch(1, 1, (float)e.motion.x, (float)e.motion.y);
                break;
            case SDL_MOUSEBUTTONUP:
                tl_log_line("linux: input: mouse up at (%d,%d)", e.button.x, e.button.y);
                tl_pvz2_touch(3, 1, (float)e.button.x, (float)e.button.y);
                break;
            case SDL_FINGERDOWN:
            case SDL_FINGERUP:
            case SDL_FINGERMOTION:
                /* SDL2 carries touch as its own events on some backends (X11/XInput2,
                 * Cocoa) and as mouse events on others. This host maps the mouse ones;
                 * a backend that delivers touch here would otherwise drop every tap in
                 * silence, so the ignored ones are logged with their coordinates (SDL2's
                 * are normalized 0..1): a Deck log then says whether the taps arrived
                 * in a form we do not read. */
                tl_log_line("linux: input: SDL touch event %d at (%.3f,%.3f) finger %llu -- unhandled by this host",
                            e.type, e.tfinger.x, e.tfinger.y, (unsigned long long)e.tfinger.fingerId);
                break;
            case SDL_CONTROLLERDEVICEADDED:
            case SDL_CONTROLLERDEVICEREMOVED:
            case SDL_CONTROLLERBUTTONDOWN:
            case SDL_CONTROLLERBUTTONUP:
                pad_event(&e);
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
        /* The pad's walk integrates on real elapsed time, clamped: a stall (a frame
         * dump, a translation hitch) must not teleport the cursor across the lawn. */
        double dt = now_s() - last_tick; last_tick = now_s();
        if (dt > 0.1) dt = 0.1;
        pad_tick((float)dt);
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