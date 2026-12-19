/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The game's data (OBB) on Linux, the Windows port's husk-obb-win.c in POSIX:
 *
 * A slim copy carries no OBB (1.3 GB of the game's assets), so the first start
 * downloads it from the link the Mac build uses (pvz2-obb-linux.h, from
 * data/game-1.5.0.json), checks its size and sha256, and only then starts the
 * game. The file goes where the game looks first,
 * <data>/sdcard/Android/obb/com.ea.game.pvz2_rfl/<name>, through a .part file
 * and an atomic move. A stopped download keeps its .part and the next try asks
 * for the rest with a Range request; a hash mismatch discards it. Progress goes
 * to the log every 64 MB; TL_PVZ2_OBB_URLS (space-separated) points the links
 * elsewhere, the way the Mac and Windows clients allow.
 *
 * The runtime has no HTTP client and no sha256 of its own (Windows used winhttp
 * and bcrypt, the Mac builds CommonCrypto), so this file brings both: libcurl
 * for the transfer and the compact sha256 below for the check.
 */
#include <curl/curl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "pvz2-obb-linux.h"

void tl_log_line(const char *fmt, ...);

/* ------------------------------------------------------------------ sha256 */

typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t n; } sha256_ctx;

static const uint32_t K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(sha256_ctx *c, const uint8_t *p)
{
    uint32_t w[64], a, b, cc, d, e, f, g, h;
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
    e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & cc) ^ (b & cc));
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha256_init(sha256_ctx *c)
{
    static const uint32_t H0[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    memcpy(c->h, H0, sizeof H0);
    c->len = 0; c->n = 0;
}

static void sha256_update(sha256_ctx *c, const void *data, size_t n)
{
    const uint8_t *p = data;
    c->len += n;
    while (n) {
        size_t take = 64 - c->n;
        if (take > n) take = n;
        memcpy(c->buf + c->n, p, take);
        c->n += take; p += take; n -= take;
        if (c->n == 64) { sha256_block(c, c->buf); c->n = 0; }
    }
}

static void sha256_final(sha256_ctx *c, uint8_t out[32])
{
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80;
    sha256_update(c, &pad, 1);
    pad = 0;
    while (c->n != 56) sha256_update(c, &pad, 1);
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_update(c, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(c->h[i] >> 24); out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8); out[i * 4 + 3] = (uint8_t)c->h[i];
    }
}

/* ------------------------------------------------------------------ helpers */

static void mkdir_p(const char *dir)
{
    char p[1024];
    snprintf(p, sizeof p, "%s", dir);
    for (char *s = p + 1; *s; s++) {
        if (*s == '/') { *s = 0; mkdir(p, 0777); *s = '/'; }
    }
    mkdir(p, 0777);
}

static long long file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (long long)st.st_size : -1;
}

/* The whole file's sha256, as hex; returns 0 on ok. */
static int file_sha256(const char *path, char out[65])
{
    sha256_ctx c;
    uint8_t dig[32];
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    sha256_init(&c);
    static uint8_t chunk[65536];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, f)) > 0) sha256_update(&c, chunk, n);
    fclose(f);
    sha256_final(&c, dig);
    for (int i = 0; i < 32; i++) sprintf(out + i * 2, "%02x", dig[i]);
    return 0;
}

static int obb_is_good(const char *path)
{
    char got[65];
    if (file_size(path) != PVZ2_OBB_SIZE) return 0;
    if (file_sha256(path, got) != 0 || strcmp(got, PVZ2_OBB_SHA256) != 0) return 0;
    return 1;
}

/* ------------------------------------------------------------------ download */

typedef struct { FILE *fp; long long have; long long last_log; } dl_state;

static size_t dl_write(void *ptr, size_t sz, size_t nm, void *ud)
{
    dl_state *d = ud;
    size_t n = sz * nm;
    if (fwrite(ptr, 1, n, d->fp) != n) return 0;
    d->have += (long long)n;
    if (d->have - d->last_log >= 64LL * 1024 * 1024) {
        d->last_log = d->have;
        tl_log_line("obb: %lld MB of %lld MB", d->have / (1024 * 1024), PVZ2_OBB_SIZE / (1024 * 1024));
    }
    return n;
}

static int download_one(const char *url, const char *part)
{
    dl_state d = {0};
    char got[65];
    long long have = file_size(part);
    CURL *curl = curl_easy_init();
    if (!curl) return -1;
    d.fp = fopen(part, have > 0 ? "ab" : "wb");
    if (!d.fp) { curl_easy_cleanup(curl); return -1; }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, dl_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &d);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (have > 0) {
        char range[32];
        snprintf(range, sizeof range, "%lld-", have);
        curl_easy_setopt(curl, CURLOPT_RANGE, range);
        tl_log_line("obb: resuming %s at %lld MB", part, have / (1024 * 1024));
    }
    CURLcode rc = curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    fclose(d.fp);
    if (rc != CURLE_OK) {
        tl_log_line("obb: download failed (%s)", curl_easy_strerror(rc));
        return -1;
    }
    /* The Range path only continues what the server sends: a server ignoring Range
     * would append a second copy. The size check below catches that, and so does
     * the hash, which is over exactly the bytes now in the file. */
    if (file_size(part) != PVZ2_OBB_SIZE) {
        tl_log_line("obb: size %lld, want %lld", file_size(part), PVZ2_OBB_SIZE);
        return -1;
    }
    /* Re-hash the finished file rather than trusting the streamed one: the resume
     * path hashes the old bytes plus the new, and this is the check that ships. */
    if (file_sha256(part, got) != 0 || strcmp(got, PVZ2_OBB_SHA256) != 0) {
        tl_log_line("obb: sha256 mismatch, discarding");
        remove(part);
        return -1;
    }
    return 0;
}

int tl_obb_ensure(const char *data_dir, const char *apk)
{
    char dir[900], final[1024], part[1040], beside[1024];
    const char *urls = getenv("TL_PVZ2_OBB_URLS");
    snprintf(dir, sizeof dir, "%s/sdcard/Android/obb/com.ea.game.pvz2_rfl", data_dir);
    snprintf(final, sizeof final, "%s/%s", dir, PVZ2_OBB_NAME);
    snprintf(part, sizeof part, "%s.part", final);

    /* Already there and good: the data dir's own copy, or the one beside the APK
     * (husk-tl-bionic-io.c looks there too). */
    if (obb_is_good(final)) { tl_log_line("obb: present and good"); return 0; }
    if (apk) {
        const char *slash = strrchr(apk, '/');
        snprintf(beside, sizeof beside, "%.*s/obb/%s", slash ? (int)(slash - apk) : 0, apk, PVZ2_OBB_NAME);
        if (obb_is_good(beside)) { tl_log_line("obb: present and good beside the apk"); return 0; }
    }

    mkdir_p(dir);
    char copy[2048];
    snprintf(copy, sizeof copy, "%s", urls && urls[0] ? urls : PVZ2_OBB_URL);
    for (char *u = copy; u; ) {
        char *sp = strchr(u, ' ');
        if (sp) *sp = 0;
        tl_log_line("obb: downloading from %s", u);
        if (download_one(u, part) == 0) {
            if (rename(part, final) != 0) { tl_log_line("obb: rename failed"); return -1; }
            tl_log_line("obb: downloaded and verified");
            return 0;
        }
        u = sp ? sp + 1 : NULL;
    }
    tl_log_line("obb: no link worked; the game will not have its data");
    return -1;
}