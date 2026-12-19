/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The gamepad's logic, tested without a gamepad: this box has no controller, so the
 * test feeds the host's own pad functions (pvz2-linux.c, included here with its main
 * renamed away) synthetic numbers and synthetic SDL controller events, and checks the
 * two things that must hold:
 *
 *   - the mapping maths: deadzone, clamping, and which buttons tap;
 *   - optional safety: with no controller connected, not one touch goes out -- the
 *     host must behave exactly as it did before pads existed.
 *
 * Build and run (the box's own clang and SDL2; the same include set as cc.sh):
 *   clang -std=gnu11 -D_GNU_SOURCE -Wno-unused-function \
 *       -include runtime/linux/compat/linux-compat.h -Iruntime/linux/compat \
 *       -Iruntime/src/translation-layer -Iruntime/src/translation-layer-next \
 *       -Iruntime/win/x64 -Iout/linux/scarletnx/src -Iruntime/tools \
 *       runtime/linux/pad-selftest.c $(pkg-config --cflags --libs sdl2 wayland-egl wayland-client) \
 *       -lm -lpthread -ldl -o out/linux/pad-selftest && ./out/linux/pad-selftest
 *
 * The tl_* stubs below stand in for the runtime: the test never boots the game, it
 * only counts what the pad would have sent.
 */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include <SDL2/SDL.h>

static int g_touch_calls, g_dismiss_calls;
static float g_last_x = -1, g_last_y = -1;
static int g_last_phase = -1;

#define main rfl_window_main_unused
#include "pvz2-linux.c"
#undef main

/* The runtime's surface, stubbed: the test counts calls instead of making them. */
void tl_log_line(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); printf("\n"); va_end(ap); }
void tl_set_data_dir(const char *dir) { (void)dir; }
void tl_jni_set_trace(int t) { (void)t; }
int tl_obb_ensure(const char *a, const char *b) { (void)a; (void)b; return 0; }
void tl_egl_set_window_platform(void *d) { (void)d; }
bool tl_pvz2_start(const tl_ga_config *cfg) { (void)cfg; return true; }
bool tl_pvz2_run(void) { return true; }
unsigned long tl_pvz2_frames(void) { return 0; }
int tl_pvz2_started(void) { return 0; }
void tl_pvz2_keyboard_dismissed(void) { g_dismiss_calls++; }
void tl_pvz2_touch(int phase, int id, float x, float y)
{
    (void)id;
    g_touch_calls++; g_last_phase = phase; g_last_x = x; g_last_y = y;
}
int tl_pvz2_keyboard_showing(void) { return 0; }
void tl_pvz2_text_action(int a, const char *t) { (void)a; (void)t; }
void tl_pvz2_request_escape(void) {}
void tl_pvz2_key(int k, int d) { (void)k; (void)d; }
void tl_pvz2_request_seed_pick(int s) { (void)s; }
void tl_pvz2_request_native_shovel(void) {}
void tl_pvz2_request_fast_forward(void) {}
void tl_pvz2_request_collect_sun(void) {}
void tl_pvz2_request_plant_food(void) {}
void tl_pvz2_request_powerup(int i) { (void)i; }
void tl_pvz2_lifecycle_background(void) {}
void tl_audio_install(void) {}
void tl_free(void *p) { (void)p; }
char *tl_strdup(const char *s) { static char buf[4096]; snprintf(buf, sizeof buf, "%s", s); return buf; }

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); g_fail = 1; } } while (0)

int main(void)
{
    /* The maths: deadzone eats the rest range, the rest rescales to full. */
    CHECK(pad_axis(0.0f) == 0.0f, "axis at rest must be zero");
    CHECK(pad_axis(0.1f) == 0.0f, "axis inside the deadzone must be zero");
    CHECK(fabsf(pad_axis(1.0f) - 1.0f) < 1e-6, "axis at full must be one");
    CHECK(fabsf(pad_axis(-1.0f) + 1.0f) < 1e-6, "axis at full negative must be minus one");
    CHECK(fabsf(pad_axis(0.6f) - 0.5f) < 1e-6, "0.6 past a 0.2 zone is half the rescaled range");

    /* Stick and dpad into one clamped direction. */
    float vx, vy;
    pad_velocity(1.0f, 0.0f, 0, 0, 0, 0, &vx, &vy);
    CHECK(vx == 1.0f && vy == 0.0f, "full stick right is (1,0)");
    pad_velocity(1.0f, 1.0f, 0, 0, 0, 0, &vx, &vy);
    CHECK(vx == 1.0f && vy == 1.0f, "diagonal stick is a straight diagonal");
    pad_velocity(1.0f, 0.0f, 0, 1, 0, 0, &vx, &vy);
    CHECK(vx == 1.0f, "stick plus dpad on the same axis clamps, never doubles");
    pad_velocity(0.0f, 0.0f, 1, 0, 0, 0, &vx, &vy);
    CHECK(vx == -1.0f && vy == 0.0f, "dpad left alone is (-1,0)");
    pad_velocity(0.5f, 0.0f, 0, 0, 0, 0, &vx, &vy);
    CHECK(fabsf(vx - 0.5f) < 1e-6, "pad_velocity passes the rescaled stick through");

    /* Which buttons tap: faces and Start yes; dpad walks; Back/Guide unmapped. */
    CHECK(pad_is_tap_button(SDL_CONTROLLER_BUTTON_A), "A taps");
    CHECK(pad_is_tap_button(SDL_CONTROLLER_BUTTON_B), "B taps");
    CHECK(pad_is_tap_button(SDL_CONTROLLER_BUTTON_START), "Start taps");
    CHECK(!pad_is_tap_button(SDL_CONTROLLER_BUTTON_DPAD_UP), "the dpad walks, it does not tap");
    CHECK(!pad_is_tap_button(SDL_CONTROLLER_BUTTON_BACK), "Back is unmapped on purpose");
    CHECK(!pad_is_tap_button(SDL_CONTROLLER_BUTTON_GUIDE), "Guide is unmapped on purpose");

    /* Optional safety, with events: no controller on this box, so opening one fails
     * and every later event must go out as nothing at all. */
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = SDL_CONTROLLERDEVICEADDED; e.cdevice.which = 99;   /* an index nothing answers */
    pad_event(&e);
    CHECK(g_pad == NULL, "a controller index with no device must not open");
    memset(&e, 0, sizeof(e));
    e.type = SDL_CONTROLLERBUTTONDOWN; e.cbutton.button = SDL_CONTROLLER_BUTTON_A;
    pad_event(&e);
    memset(&e, 0, sizeof(e));
    e.type = SDL_CONTROLLERBUTTONUP; e.cbutton.button = SDL_CONTROLLER_BUTTON_A;
    pad_event(&e);
    pad_tick(0.05f);
    CHECK(g_touch_calls == 0, "with no controller, not one touch may go out");
    CHECK(g_dismiss_calls == 0, "with no controller, not one dismissal may go out");
    CHECK(g_last_phase == -1 && g_last_x < 0 && g_last_y < 0, "no touch went out with any coordinates");

    printf(g_fail ? "pad-selftest: FAIL\n" : "pad-selftest: OK\n");
    return g_fail;
}