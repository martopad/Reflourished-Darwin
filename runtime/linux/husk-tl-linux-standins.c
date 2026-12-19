/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The runtime's Android framework pieces that the Darwin build makes from Apple's
 * frameworks (CoreText/ImageIO bitmaps, media, sensors, SQLite, web views) and that
 * PvZ2 does not use: on Linux they answer "not here", the same way Windows'
 * husk-tl-win-standins.c does. The game's Java side is the driver's own
 * (husk-tl-pvz2.c), which reaches none of them; the declarations live in
 * husk-tl-dvm-android.c, which is in the list and calls them.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "husk-tl-dvm-internal.h"
#include "husk-tl-cdn.h"
#include "husk-tl-bionic.h"

dvm_native_fn tl_gfx_native(const char *name, const char *sig) { (void)name; (void)sig; return NULL; }
dvm_native_fn tl_audio_native(const char *name, const char *sig) { (void)name; (void)sig; return NULL; }
dvm_native_fn tl_sensors_native(const char *name, const char *sig) { (void)name; (void)sig; return NULL; }
dvm_native_fn tl_sqlite_native(const char *name, const char *sig) { (void)name; (void)sig; return NULL; }
dvm_native_fn tl_media_native(const char *name, const char *sig) { (void)name; (void)sig; return NULL; }
dvm_native_fn tl_web_native(const char *name, const char *sig) { (void)name; (void)sig; return NULL; }
bool tl_web_any_visible(void) { return false; }
bool tl_ui_frame_take(const uint8_t **px, int *w, int *h, bool *any) { (void)px; (void)w; (void)h; if (any) *any = false; return false; }
void tl_ui_frame_done(void) {}
bool tl_ui_has_frame(void) { return false; }

/* Code memory is writable and executable in one view on Linux (the kernel lets a mapping be
 * RWX, and the port's loader does not split views), so the guest's stores into its own code
 * need no emulation: code-write stays off, and the loader's executable mappings are plain
 * anonymous RWX. Same rationale as Windows'. */
void tl_codewrite_enable(void) {}
bool tl_codewrite_enabled(void) { return false; }
long tl_codewrite_count(void) { return 0; }
void *tl_codewrite_handler(void) { return NULL; }
void tl_codewrite_note_protect(void *addr, size_t len, int prot) { (void)addr; (void)len; (void)prot; }

/* ---------------------------------------------------------------- translation
 *
 * The guest's translation is ScarletNX's recompiler, reached through runtime/linux/husk-tl-x64.c
 * (the Linux port of the Windows build's runtime/win/x64/husk-tl-x64.c): its tl_x64_* and
 * tl_guest_call* entries replaced the Phase 1 stand-ins that answered "not here". */

/* ------------------------------------------------------------- host services
 *
 * The host services the shared sources call that the Linux build has no counterpart for yet
 * (the host, its network and the level check come in a later phase;
 * runtime/linux/README.md "Status"). They answer "not here", the way Windows' own stand-ins
 * do; the game's start-up path reaches none of them before its first frame. Audio has its
 * counterpart now: husk-tl-audio-linux.c's tl_audio_install(). */
void tl_http_install(void) {}
int tl_dns_servers(char out[][64], int max) { (void)out; (void)max; return 0; }
unsigned tl_egl_swap_buffers_pooled(unsigned (*swap)(void *, void *), void *display, void *surface) { return swap(display, surface); }
int tl_pvz2_level_valid(const char *path, char *err, size_t n) { (void)path; if (err && n) snprintf(err, n, "no level check on Linux yet"); return -1; }
bool tl_assetstream_stored(const char *name, int *fd, int64_t *off, int64_t *len)
{
    (void)name; (void)fd; (void)off; (void)len;
    return false;
}

/* The CDN: without an allowed URL the driver's HTTP layer never asks for a fetch, so the
 * fetch stand-in only ever runs if something else calls it -- it logs and completes with
 * nothing. The refcount helpers are real, because the driver's HTTP layer uses them on
 * responses it holds. */
bool tl_cdn_allowed_url(const char *url) { (void)url; return false; }
void tl_cdn_fetch(const char *url, const char *method, const void *body, size_t length,
                  const char *cache_path, uint64_t token, tl_cdn_completion completion)
{
    tl_log_line("standin: tl_cdn_fetch(%s) without a network (Phase 2+)", url ? url : "?");
    (void)method; (void)body; (void)length; (void)cache_path;
    if (completion) completion(token, NULL);
}
/* The header's contract is owned: Windows' stand-in returns a _strdup of the value (or of
 * ""), and the driver's caller frees it (husk-tl-pvz2.c J_http_header), so the empty answer
 * is a strdup like the rest. */
char *tl_cdn_header(const tl_cdn_response *r, const char *key) { (void)r; (void)key; return strdup(""); }
void tl_cdn_response_retain(tl_cdn_response *r) { if (r) r->refs++; }
void tl_cdn_response_free(tl_cdn_response *r)
{
    if (!r || --r->refs) return;
    free(r->body); free(r);
}

/* The NDK's bitmap API: the Darwin build makes it from CoreText (husk-tl-dvm-graphics.c,
 * which the Windows list leaves out); the game's start-up path reaches none of it, so the
 * answer is "not here" -- a failed getInfo, and the sRGB colorspace the real one reports. */
int tl_AndroidBitmap_getInfo(void *env, void *bitmap, void *info) { (void)env; (void)bitmap; (void)info; return -1; }
int tl_AndroidBitmap_lockPixels(void *env, void *bitmap, void **addr) { (void)env; (void)bitmap; (void)addr; return -1; }
int tl_AndroidBitmap_unlockPixels(void *env, void *bitmap) { (void)env; (void)bitmap; return -1; }
int32_t tl_AndroidBitmap_getDataSpace(void *env, void *bitmap) { (void)env; (void)bitmap; return 142671872; /* ADATASPACE_SRGB */ }

/* The JVM table (husk-tl-dvm-jvm.c's, which the Windows list leaves out): empty for now, so
 * the shared bionic lookup finds no JVM_* entry and the loader's unresolved stubs answer
 * instead. Phase 2 gives the guest's JVM surface its real table when the game needs it. */
const tl_bionic_entry tl_tab_jvm[] = { TL_END };