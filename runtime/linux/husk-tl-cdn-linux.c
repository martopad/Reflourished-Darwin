/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The game's live content on Linux (husk-tl-cdn.m on Darwin, husk-tl-cdn-win.c on Windows).
 *
 * A fetch goes to the project's own CDN over libcurl (the client the OBB downloader
 * already uses), with the same rules as the Mac and Windows clients: https to
 * reflourished.ducnguyen.org only, no redirects, 30 s without data and 60 s in
 * total, the server's Date required. Every allowed URL is fetched (the content
 * archive, the title screen's news list and its pictures; PNG banner pictures
 * are refused because the guest crashes taking a delivered one). Only the content
 * archive, /cdn/1.5.0.main.tar, has a local copy: its body must be a complete
 * gzip archive before it replaces that copy, and when the network fails the
 * saved copy answers, dated now. Any other request that fails is a plain
 * failure. TL_PVZ2_CDN=offline skips the network and answers from the copy.
 *
 * The fetches run on one worker thread, one at a time in arrival order --
 * the Mac client's operation queue -- and complete there, which is safe: the
 * driver's http_complete only takes its own table lock, and the GL thread
 * delivers the guest's callbacks between frames (husk-tl-pvz2.c).
 */
#include "husk-tl-cdn.h"

#include <curl/curl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <zlib.h>

void tl_log_line(const char *fmt, ...);

#define CDN_LIMIT (64u * 1024u * 1024u)
#define CDN_HOST "reflourished.ducnguyen.org"

/* ---------------------------------------------------------------- allowlist */

bool tl_cdn_allowed_url(const char *url)
{
    if (!url || strncmp(url, "https://", 8)) return false;
    const char *host = url + 8;
    if (strchr(host, '@')) return false;               /* no user:password */
    size_t n = strcspn(host, ":/?#");
    if (n != strlen(CDN_HOST) || strncasecmp(host, CDN_HOST, n)) return false;
    const char *rest = host + n;
    if (*rest == ':') {
        char *end = NULL;
        long port = strtol(rest + 1, &end, 10);
        if (port != 443 || (end && *end && *end != '/')) return false;
    }
    if (strcasestr(rest, ".png")) return false;   /* guest banner code crashes on delivered PNGs */
    return true;
}

/* ------------------------------------------------------------------ headers */

typedef struct { char key[64]; char value[256]; } hdr;
typedef struct { int n; hdr h[8]; } headers;

static void header_add(headers *h, const char *key, const char *value)
{
    if (!h || h->n >= 8 || !key || !value) return;
    snprintf(h->h[h->n].key, sizeof(h->h[h->n].key), "%s", key);
    snprintf(h->h[h->n].value, sizeof(h->h[h->n].value), "%s", value);
    h->n++;
}

char *tl_cdn_header(const tl_cdn_response *r, const char *key)
{
    const headers *h = r ? r->headers : NULL;
    for (int i = 0; h && i < h->n; i++) if (!strcasecmp(h->h[i].key, key)) return strdup(h->h[i].value);
    return strdup("");
}

static tl_cdn_response *make_response(unsigned char *body, size_t len, int status, headers *h)
{
    tl_cdn_response *r = calloc(1, sizeof(*r));
    if (!r) { free(body); free(h); return NULL; }
    r->refs = 1; r->status = status; r->body = body; r->length = len; r->headers = h;
    return r;
}

void tl_cdn_response_retain(tl_cdn_response *r) { if (r) __atomic_add_fetch(&r->refs, 1, __ATOMIC_RELAXED); }
void tl_cdn_response_free(tl_cdn_response *r)
{
    if (!r || __atomic_sub_fetch(&r->refs, 1, __ATOMIC_ACQ_REL)) return;
    free(r->headers); free(r->body); free(r);
}

/* ------------------------------------------------------------------- checks */

static bool read_file(const char *path, unsigned char **out, size_t *len)
{
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return false;
    fseeko(f, 0, SEEK_END); long long n = ftello(f);
    if (n < 0 || (unsigned long long)n > CDN_LIMIT) { fclose(f); return false; }
    if (fseeko(f, 0, SEEK_SET) != 0) { fclose(f); return false; }
    unsigned char *b = malloc(n > 0 ? (size_t)n : 1);
    size_t got = b ? fread(b, 1, (size_t)n, f) : 0;
    fclose(f);
    if (!b || got != (size_t)n) { free(b); return false; }
    *out = b; *len = (size_t)n;
    return true;
}

/* Reject partial gzip streams before replacing the last usable offline archive. */
static bool valid_archive(const unsigned char *b, size_t n)
{
    if (n < 2 || n > CDN_LIMIT || b[0] != 0x1f || b[1] != 0x8b) return false;
    z_stream z;
    memset(&z, 0, sizeof(z));
    if (inflateInit2(&z, MAX_WBITS + 16) != Z_OK) return false;
    z.next_in = (Bytef *)b; z.avail_in = (uInt)n;
    unsigned char out[32768];
    int result;
    do {
        z.next_out = out; z.avail_out = sizeof(out);
        result = inflate(&z, Z_NO_FLUSH);
    } while (result == Z_OK && z.total_out <= 128u * 1024u * 1024u);
    bool valid = result == Z_STREAM_END && !z.avail_in && z.total_out >= 1024;
    inflateEnd(&z);
    return valid;
}

/* The server's Date has to be RFC 1123 GMT, in the Mac formatter's shape: the
 * weekday's three letters, a known month, and a time of day that exists. */
static bool valid_http_date(const char *s)
{
    char wd[8] = "", mon[8] = "";
    int d = 0, y = 0, h = 0, mi = 0, se = 0;
    if (!s || sscanf(s, "%7s %d %7s %d %d:%d:%d GMT", wd, &d, mon, &y, &h, &mi, &se) != 7) return false;
    /* The weekday is "Wed," with the comma: accept the three letters. */
    if (strlen(wd) < 3) return false;
    static const char *const months[] = { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };
    int m = -1;
    for (int i = 0; i < 12; i++) if (!strncasecmp(mon, months[i], 3)) { m = i; break; }
    if (m < 0 || d < 1 || d > 31 || y < 2020 || y > 2200 || h > 23 || mi > 59 || se > 60) return false;
    return true;
}

/* RFC 1123's own words, so a locale cannot change the Date the guest parses. */
static void rfc1123_now(char *out, size_t n)
{
    static const char *const wd[] = { "Sun","Mon","Tue","Wed","Thu","Fri","Sat" };
    static const char *const mon[] = { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };
    time_t now = time(NULL);
    struct tm g;
    gmtime_r(&now, &g);
    snprintf(out, n, "%s, %02d %s %04d %02d:%02d:%02d GMT",
             wd[g.tm_wday], g.tm_mday, mon[g.tm_mon], g.tm_year + 1900, g.tm_hour, g.tm_min, g.tm_sec);
}

/* The local copy, dated now: the offline answer and the network's fallback. */
static tl_cdn_response *local_answer(const char *cache, const char *why)
{
    unsigned char *body = NULL; size_t len = 0;
    if (!read_file(cache, &body, &len) || !valid_archive(body, len)) {
        free(body);
        tl_log_line("pvz2: CDN fallback (%s) -> no usable local copy", why ? why : "no network");
        return NULL;
    }
    headers *h = calloc(1, sizeof(*h));
    char date[64]; rfc1123_now(date, sizeof(date));
    char length[32]; snprintf(length, sizeof(length), "%zu", len);
    header_add(h, "date", date);
    header_add(h, "content-length", length);
    header_add(h, "content-type", "application/x-tar");
    tl_log_line("pvz2: CDN fallback (%s) -> local copy %s (%zu bytes), Date %s", why ? why : "no network", cache, len, date);
    return make_response(body, len, 200, h);
}

/* The live manifest carries only the title's Draper ad list (plus notes).
 * The guest turns each ad into a DraperAdWidget whose LoadingCarouselWidget
 * spinner stays on the title screen while its PNG is fetched; those PNGs
 * crash the guest (see tl_cdn_allowed_url), so they are refused. Answer the
 * manifest with an ad-free copy instead: the content archive and AppInit are
 * fetched separately, and no ad widget is created. */
static tl_cdn_response *manifest_answer(void)
{
    static const char body[] = "{\"ads\":[],\"notes\":[],\"result\":{\"status\":\"OK\",\"message\":\"\"}}";
    unsigned char *copy = malloc(sizeof(body) - 1);
    if (!copy) return NULL;
    memcpy(copy, body, sizeof(body) - 1);
    headers *h = calloc(1, sizeof(*h));
    char date[64]; rfc1123_now(date, sizeof(date));
    char length[32]; snprintf(length, sizeof(length), "%zu", sizeof(body) - 1);
    header_add(h, "date", date);
    header_add(h, "content-length", length);
    header_add(h, "content-type", "application/json");
    tl_log_line("pvz2: CDN live manifest -> ad-free answer, %zu bytes, Date %s",
                sizeof(body) - 1, date);
    return make_response(copy, sizeof(body) - 1, 200, h);
}

/* ------------------------------------------------------------------ transfer */

/* libcurl's global state, once for the process: the OBB downloader and the CDN
 * workers can both reach curl, and its implicit init from two threads at once
 * is a race. */
static pthread_once_t curl_once = PTHREAD_ONCE_INIT;
static void curl_init_once(void) { curl_global_init(CURL_GLOBAL_DEFAULT); }

typedef struct {
    unsigned char *body; size_t len, cap;
    long status;
    char date[128], ctype[128], clen[64];
    char line[256];
    bool over;
} xfer;

static size_t write_body(void *ptr, size_t sz, size_t nm, void *ud)
{
    xfer *x = ud;
    size_t n = sz * nm;
    if (x->len + n > CDN_LIMIT) { x->over = true; return 0; }   /* the archive is over 64 MB */
    if (x->len + n > x->cap) {
        size_t cap = x->cap ? x->cap * 2 : (1u << 20);
        if (cap > CDN_LIMIT) cap = CDN_LIMIT;
        unsigned char *bigger = realloc(x->body, cap);
        if (!bigger) { x->over = true; return 0; }
        x->body = bigger; x->cap = cap;
    }
    memcpy(x->body + x->len, ptr, n);
    x->len += n;
    return n;
}

/* The Date and the Content-Type have to be the server's own, as the Mac's
 * dictionary of headers gives them; libcurl hands each header line here. A long
 * line (the CDN's Cloudflare report-to runs past this buffer) keeps what fits:
 * the callback must return the full size it was given, or libcurl takes the
 * short return as a failed write and aborts the transfer. */
static size_t header_line(char *buf, size_t sz, size_t nm, void *ud)
{
    xfer *x = ud;
    size_t n = sz * nm;
    size_t kept = n < sizeof(x->line) ? n : sizeof(x->line) - 1;
    memcpy(x->line, buf, kept);
    x->line[kept] = 0;
    char *e = x->line + kept;
    while (e > x->line && (e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    char *colon = strchr(x->line, ':');
    if (colon) {
        *colon = 0;
        char *v = colon + 1;
        while (*v == ' ' || *v == '\t') v++;
        if (!strcasecmp(x->line, "date")) snprintf(x->date, sizeof(x->date), "%s", v);
        else if (!strcasecmp(x->line, "content-type")) snprintf(x->ctype, sizeof(x->ctype), "%s", v);
        else if (!strcasecmp(x->line, "content-length")) snprintf(x->clen, sizeof(x->clen), "%s", v);
    }
    return n;
}

/* The cache's parent directories, made the way the OBB downloader makes them. */
static void mkdir_parent(const char *path)
{
    char p[1200];
    snprintf(p, sizeof p, "%s", path);
    char *slash = strrchr(p, '/');
    if (!slash) return;
    *slash = 0;
    for (char *s = p + 1; *s; s++) {
        if (*s == '/') { *s = 0; mkdir(p, 0777); *s = '/'; }
    }
    mkdir(p, 0777);
}

/* Replace the cache atomically: a sibling temporary, then a rename. */
static bool cache_body(const char *cache, const unsigned char *body, size_t len)
{
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s.part", cache);
    mkdir_parent(cache);
    FILE *f = fopen(tmp, "wb");
    bool wrote = f && fwrite(body, 1, len, f) == len;
    if (f) fclose(f);
    if (!wrote || rename(tmp, cache) != 0) {
        remove(tmp);
        tl_log_line("pvz2: CDN cache write failed for %s", cache);
        return false;
    }
    tl_log_line("pvz2: CDN cache updated local copy %s", cache);
    return true;
}

/* libcurl, on the worker thread: the request is synchronous there, which is
 * what the Mac's delegate queue and the Windows client's thread do. */
static tl_cdn_response *http_fetch(const char *url, const char *method,
                                   const unsigned char *body, size_t length,
                                   const char *cache, char *why, size_t whyn)
{
    tl_cdn_response *result = NULL;
    xfer x = {0};
    pthread_once(&curl_once, curl_init_once);
    CURL *curl = curl_easy_init();
    if (!curl) { snprintf(why, whyn, "curl_easy_init failed"); return NULL; }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    /* The Mac client checks every redirect against the allowlist. Following
     * one here would leave the allowlist, so a redirect is a failure. */
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 0L);
    /* The .tar is itself gzip, and the guest inflates it. Do not request a
     * second HTTP encoding, as the Mac client does not. */
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "identity");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    /* As the Mac and Windows clients: 30 s to connect, 30 s without data (the
     * low-speed abort), and 60 s for the whole exchange. */
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)CDN_LIMIT);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &x);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_line);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &x);
    if (length && body) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)length);
    }
    const char *m = method && *method ? method : "GET";
    if (length || strcmp(m, "GET")) curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, m);
    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK) {
        free(x.body);
        if (x.over) snprintf(why, whyn, "the archive is over 64 MB");
        else snprintf(why, whyn, "%s", curl_easy_strerror(rc));
        return NULL;
    }
    x.status = status;
    if (status < 200 || status >= 300) { free(x.body); snprintf(why, whyn, "HTTP %ld", status); return NULL; }
    if (!valid_http_date(x.date)) {
        if (getenv("TL_CDN_TRACE")) tl_log_line("pvz2: CDN Date header was \"%s\", Content-Type \"%s\"", x.date, x.ctype);
        free(x.body);
        snprintf(why, whyn, "missing or invalid server Date");
        return NULL;
    }
    if (cache && !valid_archive(x.body, x.len)) { free(x.body); snprintf(why, whyn, "invalid gzip archive"); return NULL; }
    if (cache) cache_body(cache, x.body, x.len);
    headers *h = calloc(1, sizeof(*h));
    char length_s[32];
    if (!x.clen[0]) snprintf(length_s, sizeof(length_s), "%zu", x.len);
    header_add(h, "date", x.date);
    header_add(h, "content-length", x.clen[0] ? x.clen : length_s);
    header_add(h, "content-type", x.ctype[0] ? x.ctype : "application/x-tar");
    tl_log_line("pvz2: CDN live %s -> %ld, %zu bytes, Date %s", url, status, x.len, x.date);
    result = make_response(x.body, x.len, (int)status, h);
    return result;
}

/* --------------------------------------------------------------------- jobs
 *
 * One worker, one job at a time -- the Mac client's operation queue runs its
 * fetches with maxConcurrentOperationCount = 1, and the guest handles the
 * responses one at a time: when the title screen's manifest, the content
 * archive and its banner pictures were fetched all at once (as the Windows
 * client does, a thread per fetch), the guest crashed taking the images in
 * quick succession. Fetches queue and run in order. */

typedef struct job { struct job *next;
                     char *url, *method, *cache; unsigned char *body; size_t length;
                     uint64_t token; tl_cdn_completion done; } job;
static job *g_head, *g_tail;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static pthread_once_t g_worker = PTHREAD_ONCE_INIT;
static bool g_worker_ok;

static void do_job(job *j)
{
    tl_cdn_response *r = NULL;
    char why[160] = "";
    /* The content archive alone has a local copy, as on the Mac and Windows:
     * the path must be exactly /cdn/1.5.0.main.tar. Everything else is fetched
     * and passed on. */
    const char *path = strchr(j->url + (strncmp(j->url, "https://", 8) ? 0 : 8), '/');
    size_t path_len = path ? strcspn(path, "?#") : 0;
    bool archive = path && path_len == strlen("/cdn/1.5.0.main.tar") &&
                   !strncmp(path, "/cdn/1.5.0.main.tar", path_len);
    bool manifest = path && path_len == strlen("/cdn/mc_1.5.0.json") &&
                    !strncmp(path, "/cdn/mc_1.5.0.json", path_len);
    const char *cache = archive ? j->cache : NULL;
    if (tl_cdn_allowed_url(j->url)) {
        const char *mode = getenv("TL_PVZ2_CDN");
        if (mode && !strcmp(mode, "offline")) snprintf(why, sizeof why, "forced offline");
        else if (manifest) r = manifest_answer();
        else r = http_fetch(j->url, j->method, j->body, j->length, cache, why, sizeof why);
        if (!r) r = local_answer(cache, why);
    }
    /* A URL outside the allowlist gets no answer at all, as on the Mac: the
     * driver refuses those before it ever asks for a fetch. */
    if (j->done) j->done(j->token, r);
    free(j->url); free(j->method); free(j->body); free(j->cache); free(j);
}

static void *worker(void *unused)
{
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        while (!g_head) pthread_cond_wait(&g_cond, &g_lock);
        job *j = g_head;
        g_head = j->next;
        if (!g_head) g_tail = NULL;
        pthread_mutex_unlock(&g_lock);
        do_job(j);
    }
    return NULL;
}

static void start_worker(void)
{
    pthread_t t;
    if (pthread_create(&t, NULL, worker, NULL) == 0) { pthread_detach(t); g_worker_ok = true; }
    else tl_log_line("pvz2: CDN worker thread failed to start");
}

void tl_cdn_fetch(const char *url, const char *method, const void *body, size_t length,
                  const char *cache_path, uint64_t token, tl_cdn_completion completion)
{
    job *j = calloc(1, sizeof(*j));
    if (!j) { if (completion) completion(token, NULL); return; }
    j->url = strdup(url ? url : "");
    j->method = strdup(method && *method ? method : "GET");
    j->cache = cache_path ? strdup(cache_path) : NULL;
    if (length && body) {
        j->body = malloc(length);
        if (j->body) { memcpy(j->body, body, length); j->length = length; }
    }
    j->token = token; j->done = completion;
    pthread_once(&g_worker, start_worker);
    pthread_mutex_lock(&g_lock);
    if (g_tail) g_tail->next = j; else g_head = j;
    g_tail = j;
    pthread_mutex_unlock(&g_lock);
    if (g_worker_ok) pthread_cond_signal(&g_cond);
}

void tl_cdn_stage(const char *bundled_path, const char *cache_path)
{
    struct stat st;
    if (cache_path && stat(cache_path, &st) == 0) {
        tl_log_line("pvz2: CDN cache kept local copy %s", cache_path);
        return;
    }
    if (!bundled_path || !cache_path) return;
    FILE *in = fopen(bundled_path, "rb");
    FILE *out = in ? fopen(cache_path, "wb") : NULL;
    if (!out) {
        if (in) fclose(in);
        tl_log_line("pvz2: CDN cache: no bundled copy at %s", bundled_path);
        return;
    }
    unsigned char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
    fclose(in);
    fclose(out);
    tl_log_line("pvz2: CDN cache staged bundled copy %s", cache_path);
}