/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The Linux port's guest audio: tl_audio_install() for the files the Windows and Apple builds
 * share (the hook contract is documented in husk-tl-opensles.c's header and in
 * husk-tl-audio.c's ring_write): the game's mixer thread writes interleaved 16-bit samples and
 * each write BLOCKS until the output has made room -- that blocking is the pacing the whole
 * audio design runs on, and the OpenSL player thread (husk-tl-opensles.c) depends on it to keep
 * the mixer's clock honest.
 *
 * PulseAudio's simple API does the blocking itself: pa_simple_write() parks the caller while the
 * server-side buffer is full. (The Apple and Windows files need a client ring because AudioQueue
 * and waveOut only hand back finished buffers; PulseAudio's blocking write is the pacing here.)
 * The stream is opened at the guest's own rate and channel count -- no upsampling: PipeWire
 * resamples to the sink's rate, so the 24 kHz hack husk-tl-audio.c carries for AudioQueue (which
 * only opens at 44.1/48 kHz) has nothing to fix here -- and with half a second of explicit
 * server-side headroom (pulse_open), so producer jitter drains the buffer nowhere near empty.
 * The headroom's size is env-tunable (the TL_AUDIO_*_FRAMES knobs in pulse_open) and its defaults
 * are quantum-aligned: the Deck's PipeWire 1.6.8 at clock.quantum 512 spliced the game's stream
 * ~10/s at frame offsets 0 and 448 (mod 512) while speaker-test recorded clean, and the old
 * tlength of 24000 frames is 448 mod 512 -- exactly the second seam offset, so the aligned sizes
 * (tlength 24576 frames, minreq 512) removed that train. The remaining 1024-frame seam train was
 * a race on the guest-side buffer, not a Pulse splice: Wwise's mixer thread rewrites an already
 * enqueued OpenSL buffer asynchronously (on the Deck its late slot, every fourth write, is
 * overwritten just as the pump reaches it), while pa_simple_write() waits for writable space
 * BEFORE copying from the caller's pointer. A copy that landed before the overwrite sent the
 * stale stream (the natural-order seam train); one after it sent the fresh stream (smooth).
 * TL_AUDIO_DUMP's unbuffered fwrite had only masked the race by yielding the CPU often enough,
 * and an immediate snapshot froze the stale side. pulse_write() now parks briefly (default 1 ms,
 * TL_AUDIO_WRITE_DELAY_US; 0 disables for diagnostics) so the mixer finishes that write, then
 * always hands an immutable private copy to the dump, trace, ring and pa_simple_write(). The
 * maxlength default is still TWICE tlength as defensive headroom for pipewire-pulse's ring
 * clamp; with the snapshot fix the old maxlength == tlength is also clean on the Deck. The
 * TL_AUDIO_*_FRAMES knobs still re-cut the buffer attrs, so the next variant is a matter of the
 * environment, not a rebuild.
 *
 * libpulse-simple.so.0 is dlopen'd at install time, never linked: the bookworm compat container
 * that builds the release artifacts has no libpulse-dev, and the flatpak runtime
 * (org.freedesktop.Platform 26.08) ships the library at runtime. If the dlopen fails -- or the
 * stream cannot be opened -- this logs one line and leaves the hook NULL (or paces the silence
 * itself): silent, paced, no crash, exactly like a muted run.
 */
#include "husk-tl-audio.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "husk-tl-bionic.h"
#include "husk-tl-cocos.h"

/* The slice of PulseAudio's simple API this file needs, mirrored from its public headers (the
 * simple API is a stable ABI). The constants are PulseAudio's enum values: pa_stream_direction's
 * PA_STREAM_PLAYBACK = 1, pa_sample_format's PA_SAMPLE_S16LE = 3. */
#define TL_PA_STREAM_PLAYBACK 1
#define TL_PA_SAMPLE_S16LE 3

typedef struct tl_pa_simple tl_pa_simple;
typedef struct { uint32_t format; uint32_t rate; uint8_t channels; } tl_pa_sample_spec;
typedef struct { uint32_t maxlength, tlength, prebuf, minreq, fragsize; } tl_pa_buffer_attr;
/* PulseAudio 17's order: server first, then the client's name -- passing the app name in the
 * server slot makes libpulse resolve it as a host and fail with "Connection refused". */
typedef tl_pa_simple *(*tl_pa_simple_new_fn)(const char *server, const char *name, int dir,
    const char *dev, const char *stream_name, const tl_pa_sample_spec *ss, const void *map,
    const tl_pa_buffer_attr *attr, int *error);
typedef int (*tl_pa_simple_write_fn)(tl_pa_simple *s, const void *data, size_t bytes, int *error);
typedef int (*tl_pa_simple_drain_fn)(tl_pa_simple *s, int *error);
typedef int (*tl_pa_simple_get_latency_fn)(tl_pa_simple *s, uint64_t *usec, int *error);
typedef void (*tl_pa_simple_free_fn)(tl_pa_simple *s);
typedef const char *(*tl_pa_strerror_fn)(int error);

static struct {
    pthread_mutex_t mu;                 /* two writers exist (the OpenSL pump, the sound mixer): pa_simple is not thread-safe */
    tl_pa_simple_new_fn pa_new;
    tl_pa_simple_write_fn pa_write;
    tl_pa_simple_drain_fn pa_drain;     /* resolved per contract; the blocking write is the pacing, nothing here drains */
    tl_pa_simple_get_latency_fn pa_latency;  /* stats only (TL_AUDIO_STATS): the server-side queue depth */
    tl_pa_simple_free_fn pa_free;
    tl_pa_strerror_fn pa_strerror;
    tl_pa_simple *s;
    int rate, channels;
    bool failed;                        /* the output never opened or died: paced silence from here on */
} P = { .mu = PTHREAD_MUTEX_INITIALIZER };

/* The writer's fallback when there is no output: the game's clock keeps running (a device with
 * no speakers still plays), the samples go nowhere. */
static void pace_silence(int frames, int rate)
{
    struct timespec ts = { 0, (long)((double)frames * 1e9 / (rate > 0 ? rate : 48000)) };
    nanosleep(&ts, NULL);
}

/* One env knob's worth of frames: a positive int, else the default. Garbage falls back, never
 * fails open; values past max_frames clamp so frames * channels * 2 stays sane in uint32. */
static uint32_t tl_attr_frames(const char *name, uint32_t dflt, uint32_t max_frames)
{
    const char *v = getenv(name);
    if (!v) return dflt;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end == v || *end != '\0' || n <= 0) return dflt;
    if ((uint64_t)n > max_frames) return max_frames;
    return (uint32_t)n;
}

/*
 * The ring + feeder (TL_AUDIO_RING, OFF by default): an experiment from the audio-splice
 * investigation, kept opt-in. The theory was that pipewire-pulse 1.6.8 at clock.quantum 512
 * splices at the pa_simple_write call boundary, so a client ring + feeder thread decoupled that
 * cadence. Measured on the Deck it did NOT remove the seams (the real cause was the overrun skip
 * at maxlength == tlength, fixed in pulse_open) and with the overrun still present it raised them
 * (193 vs 75 seams). The code stays for experiments: the guest pushes into a 32768-frame ring and
 * blocks only when it is full, and the feeder drains it in TL_AUDIO_FEED_CHUNK units (default
 * 2048). TL_AUDIO_RING=1 turns it on; unset or 0 is the direct write.
 */
#define TL_RING_FRAMES  32768u        /* frames of headroom: 128 KiB stereo s16le, 0.68 s at 48 kHz */
#define TL_FEED_IDLE_DFLT 20          /* flush the tail after this much quiet, so short SFX are not clipped */
/* The idle timeout is env-tunable: it is the flush-the-tail window for short SFX (default 20 ms). The
 * guest pump's 1024-frame cadence (~20.5 ms at 48 kHz) sits right at it, so the feeder's write size
 * was measured rather than assumed -- on both boxes the default still accumulates 2048-frame chunks
 * (TL_AUDIO_STATS reports the feeder's frames min..max). */
static uint32_t tl_feed_idle_ms(void)
{
    static uint32_t cached = 0;
    if (cached) return cached;
    cached = tl_attr_frames("TL_AUDIO_FEED_IDLE_MS", TL_FEED_IDLE_DFLT, 10000u);
    return cached;
}

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;                /* CLOCK_MONOTONIC, set in pulse_open */
    int16_t *ring;                    /* channels * TL_RING_FRAMES samples */
    size_t head, count;               /* frames */
    int channels;
    pthread_t thread;
    bool thread_run, thread_alive, flush_wanted;
    bool failed;                      /* a feeder write died: the guest hook falls back to paced silence */
    unsigned long fw;                 /* TL_AUDIO_STATS diagnostic: feeder pa_simple_write calls so far */
    uint32_t fmin, fmax;              /* and the smallest/largest frame count one of them carried */
} F = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

/* Feeder batch: frames per pa_simple_write the feeder issues. 2048 (two guest chunks) halves the
 * call rate vs 1024 without the burst pattern large minreq proved harmful; 1024 is the most
 * conservative steady cadence. Env-tunable for the Deck A/B. */
static uint32_t tl_feed_chunk(void)
{
    static uint32_t cached = 0;
    if (cached) return cached;
    cached = tl_attr_frames("TL_AUDIO_FEED_CHUNK", 2048u, TL_RING_FRAMES);
    return cached;
}

static bool tl_ring_on(void)
{
    static int cached = -1;
    if (cached >= 0) return cached != 0;
    const char *v = getenv("TL_AUDIO_RING");
    cached = (v && atoi(v)) ? 1 : 0;
    return cached != 0;
}

static void *pulse_feeder(void *arg)
{
    (void)arg;
    int16_t *tmp = NULL;
    size_t tmp_cap = 0;
    const uint32_t chunk = tl_feed_chunk();
    const uint32_t idle_ms = tl_feed_idle_ms();
    while (F.thread_run) {
        pthread_mutex_lock(&F.mu);
        while (F.thread_run && F.count < chunk && !F.flush_wanted) {
            struct timespec dl;
            clock_gettime(CLOCK_MONOTONIC, &dl);
            dl.tv_nsec += (long)idle_ms * 1000000L;
            if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
            if (pthread_cond_timedwait(&F.cv, &F.mu, &dl) == ETIMEDOUT && F.count > 0) break; /* idle flush */
        }
        if (!F.thread_run) { pthread_mutex_unlock(&F.mu); break; }
        size_t n = F.count < chunk ? F.count : chunk;
        if (n == 0) { F.flush_wanted = false; pthread_cond_broadcast(&F.cv); pthread_mutex_unlock(&F.mu); continue; }
        F.fw++;
        if ((uint32_t)n < F.fmin) F.fmin = (uint32_t)n;
        if ((uint32_t)n > F.fmax) F.fmax = (uint32_t)n;
        size_t ch = (size_t)F.channels;
        if (tmp_cap < n * ch) { free(tmp); tmp = malloc(n * ch * sizeof(int16_t)); tmp_cap = n * ch; }
        for (size_t i = 0; i < n; i++) {
            size_t pos = (F.head + i) % TL_RING_FRAMES;
            memcpy(&tmp[i * ch], &F.ring[pos * ch], ch * sizeof(int16_t));
        }
        F.head = (F.head + n) % TL_RING_FRAMES;
        F.count -= n;
        if (F.count < chunk) F.flush_wanted = false;   /* only the last tail flushes on a format change */
        pthread_cond_broadcast(&F.cv);
        pthread_mutex_unlock(&F.mu);
        int e = 0;
        if (P.pa_write(P.s, tmp, n * ch * 2u, &e) != 0) {
            pthread_mutex_lock(&F.mu);
            F.failed = true; F.thread_run = false;
            pthread_cond_broadcast(&F.cv);
            pthread_mutex_unlock(&F.mu);
            tl_log_line("audio: pulse: feeder write failed (%s); paced silence from here on",
                        P.pa_strerror && e ? P.pa_strerror(e) : "unknown");
            break;
        }
    }
    free(tmp);
    return NULL;
}

/* Stop the feeder (format change / shutdown): signal, let it drain-or-abort, join. Safe to call
 * when no feeder is alive. The stale samples of the old format are dropped with the ring, not
 * drained -- they belong to the sound that is being replaced. */
static void pulse_feeder_stop(void)
{
    if (!F.thread_alive) return;
    pthread_mutex_lock(&F.mu);
    F.thread_run = false;
    F.flush_wanted = true;
    pthread_cond_broadcast(&F.cv);
    pthread_mutex_unlock(&F.mu);
    pthread_join(F.thread, NULL);
    F.thread_alive = false;
}

static bool pulse_open(int rate, int channels)
{
    const tl_pa_sample_spec ss = { TL_PA_SAMPLE_S16LE, (uint32_t)rate, (uint8_t)channels };
    /*
     * Half a second of server-side headroom, asked for explicitly. UINT32_MAX means
     * "unlimited" to real PulseAudio, but every server maps it to its own idea of a cap:
     * this box's pipewire-pulse lets the writer run ahead and settles near 1.9 s of
     * buffer, and the Deck's runtime is free to clamp it somewhere smaller -- where a
     * producer hiccup (the translated game sharing its cores with Mesa and gamescope)
     * drains the buffer and the next refill lands mid-waveform: the pop the Deck heard.
     * Explicit attributes are the one thing both servers honour as written: the write
     * still parks while the buffer is at tlength (the pacing is unchanged), and the
     * half second of headroom absorbs producer jitter up to half a second.
     *
     * The env knobs re-cut that headroom; their defaults are quantum-aligned because of a
     * finding, not a hypothesis: the Deck's PipeWire 1.6.8 runs at clock.quantum 512 and spliced
     * the game's stream ~10/s under the old rate/2 defaults, the seams at frame offsets 0 and 448
     * (mod 512) -- and 24000 frames is 448 mod 512, exactly the second seam offset. With aligned
     * sizes (tlength 24576 = 3 * 8192, an exact multiple of every PipeWire quantum power of two up
     * to its 8192 max -- 512: 48, 1024: 24, 2048: 12, 4096: 6, 8192: 3; minreq 512 = one quantum)
     * that 448-offset train disappeared. The remaining 1024-frame seam train was not pipewire-pulse's
     * overrun skip: it was the guest-buffer overwrite race in pulse_write() (see the comment there
     * and the header; Wwise rewrites a queued OpenSL buffer while pa_simple_write waits to copy,
     * and the 1 ms delay + immutable snapshot fixed it). maxlength still defaults to TWICE tlength
     * (49152 frames = 1.024 s at 48 kHz) as defensive headroom under the server's 4 MB MAXLENGTH
     * clamp; with the snapshot fix the old maxlength == tlength is clean as well. The defaults
     * are fixed frame counts, not rate-scaled, so the
     * alignment holds at any rate: tlength 24576 frames (0.512 s at 48 kHz, 0.557 s at 44.1 kHz),
     * maxlength 49152, prebuf half of tlength (12288), minreq 512 frames (10.67 ms at 48 kHz).
     * Bytes = frames * channels * 2; a knob value past 2^28 frames clamps, and bytes are
     * additionally capped so channels cannot overflow uint32 (the game is stereo, so neither cap
     * is reachable in practice).
     */
    const uint32_t bytes_per_frame = (uint32_t)channels * 2u;
    uint32_t max_frames = UINT32_MAX / bytes_per_frame;   /* the byte cap; 2^28 the sanity cap */
    if (max_frames > (1u << 28)) max_frames = 1u << 28;
    uint32_t tlength_frames = 24576;   /* fixed frames, not rate/2: 3 * 8192, aligned to every PipeWire quantum */
    tlength_frames = tl_attr_frames("TL_AUDIO_TLENGTH_FRAMES", tlength_frames, max_frames);
    /* maxlength defaults to TWICE the (possibly overridden) tlength as defensive headroom for
     * pipewire-pulse's ring clamp (it drops samples when the ring exceeds attr.maxlength); it is
     * not the cause of the Deck seam train -- that was the guest-buffer overwrite race fixed by
     * the delayed immutable snapshot in pulse_write(). */
    uint32_t maxlength_frames = tl_attr_frames("TL_AUDIO_MAXLENGTH_FRAMES", 2u * tlength_frames, max_frames);
    uint32_t prebuf_frames = tl_attr_frames("TL_AUDIO_PREBUF_FRAMES", tlength_frames / 2u, max_frames);
    uint32_t minreq_frames = tl_attr_frames("TL_AUDIO_MINREQ_FRAMES", 512u, max_frames);  /* one 512-frame quantum */

    int err = 0;
    tl_pa_buffer_attr a;
    const tl_pa_buffer_attr *attr = NULL;
    if (!getenv("TL_AUDIO_ATTR_DEFAULT")) {
        a = (tl_pa_buffer_attr) {
            maxlength_frames * bytes_per_frame,            /* maxlength: hard cap, 2x the headroom so an overshoot never skips */
            tlength_frames * bytes_per_frame,              /* tlength: the write parks while the buffer is at it */
            prebuf_frames * bytes_per_frame,               /* prebuf: playback starts this far in */
            minreq_frames * bytes_per_frame,               /* minreq: the write's wake granularity */
            0                                              /* fragsize: playback does not fragment */
        };
        attr = &a;
    }
    P.s = P.pa_new(NULL, "PvZ2 Reflourished", TL_PA_STREAM_PLAYBACK, NULL, "PvZ2", &ss, NULL, attr, &err);
    if (!P.s) {
        tl_log_line("audio: pulse: no output (%s); the game runs on paced silence",
                    P.pa_strerror && err ? P.pa_strerror(err) : "unknown");
        return false;
    }
    /* The prefix is what the dev-box gates grep for; the attr tail is what proves on the
     * Deck's log which variant ran. */
    if (attr)
        tl_log_line("audio: pulse: output open, %d Hz, %d channel(s), attr tlength %u maxlength %u prebuf %u minreq %u frames",
                    rate, channels, tlength_frames, maxlength_frames, prebuf_frames, minreq_frames);
    else
        tl_log_line("audio: pulse: output open, %d Hz, %d channel(s), attr server-default", rate, channels);

    /* Ring + feeder (TL_AUDIO_RING, on by default): the guest pushes into the ring and blocks only
     * when it is full (that is the pacing); the feeder drains it in small steady units, so the
     * pa_simple_write call boundary no longer coincides with the guest pump's entry. */
    pulse_feeder_stop();              /* defensive: never leak a previous feeder across a reopen */
    if (tl_ring_on()) {
        static bool cv_init = false;
        if (!cv_init) {
            pthread_condattr_t ca;
            pthread_condattr_init(&ca);
            pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
            pthread_cond_init(&F.cv, &ca);
            pthread_condattr_destroy(&ca);
            cv_init = true;
        }
        free(F.ring);
        F.ring = calloc((size_t)TL_RING_FRAMES * (size_t)channels, sizeof(int16_t));
        F.channels = channels; F.head = F.count = 0; F.failed = false; F.flush_wanted = false;
        F.fw = 0; F.fmin = UINT32_MAX; F.fmax = 0;
        if (F.ring) {
            F.thread_run = true;
            if (pthread_create(&F.thread, NULL, pulse_feeder, NULL) == 0) {
                F.thread_alive = true;
                tl_log_line("audio: pulse: ring feeder started (%u frames, feed chunk %u, idle %u ms)",
                            TL_RING_FRAMES, tl_feed_chunk(), tl_feed_idle_ms());
            } else {
                F.thread_run = false;
                tl_log_line("audio: pulse: ring feeder failed to start; falling back to direct write");
            }
        } else {
            tl_log_line("audio: pulse: ring alloc failed; falling back to direct write");
        }
    }
    return true;
}

/*
 * TL_AUDIO_STATS=1 (the same knob husk-tl-audio.c's muted_write honours): the writer-topology
 * diagnostic, for the run where the output pops and the question is WHO writes and how. The
 * guest has several producers that can be live at once (the OpenSL pump, the FMOD thread, the
 * AAudio pump, the SoundPool mixer -- each names its thread), and a second one writing into this
 * single stream interleaves two independent sample streams and garbles the output; the per-second
 * line says how many distinct pthread ids reach the hook, and the first writes are dumped one per
 * line so the burst pattern is visible. Release logs stay clean: nothing here runs unless
 * TL_AUDIO_STATS is set.
 */
#define TL_MAX_WRITERS 8
#define TL_STAT_DUMP 20

typedef struct { unsigned long tid; char name[24]; long writes; } tl_writer;

static struct {
    int on;                           /* -1 unresolved; 0/1 from TL_AUDIO_STATS */
    int n;
    tl_writer w[TL_MAX_WRITERS];
    long total;
    int lo, hi;                       /* frames-per-write range, every writer */
    int last_rate;                    /* a format change mid-run is worth a line of its own */
    long long tlast;                  /* CLOCK_MONOTONIC ns of the last summary line, -1 before the first */
    int dumped;
    bool no_latency;                  /* the symbol is missing from the library: report once */
} ST = { .on = -1, .lo = INT_MAX, .hi = 0, .last_rate = -1, .tlast = -1 };

/* Called with P.mu held, on every hook call, before anything can bail out: a write that is
 * paced as silence is still a write the topology needs to count. */
static void pulse_stats(int frames, int channels, int rate)
{
    if (ST.on < 0) ST.on = getenv("TL_AUDIO_STATS") != NULL;
    if (!ST.on) return;
    ST.total++;
    if (frames < ST.lo) ST.lo = frames;
    if (frames > ST.hi) ST.hi = frames;
    if (ST.last_rate >= 0 && rate != ST.last_rate)
        tl_log_line("audio stats: the rate changed %d -> %d Hz", ST.last_rate, rate);
    ST.last_rate = rate;
    if (ST.dumped < TL_STAT_DUMP) {
        char name[24] = "?";
        pthread_getname_np(pthread_self(), name, sizeof(name));
        tl_log_line("audio stats: write #%d by '%s' (0x%lx): %d frames, %d Hz, %d ch",
                    ST.dumped + 1, name, (unsigned long)pthread_self(), frames, rate, channels);
        ST.dumped++;
    }
    unsigned long tid = (unsigned long)pthread_self();
    int slot = -1;
    for (int i = 0; i < ST.n; i++) if (ST.w[i].tid == tid) { slot = i; break; }
    if (slot < 0 && ST.n < TL_MAX_WRITERS) {
        slot = ST.n++;
        char name[24] = "?";
        pthread_getname_np(pthread_self(), name, sizeof(name));
        snprintf(ST.w[slot].name, sizeof(ST.w[slot].name), "%s", name);
        ST.w[slot].tid = tid;
    }
    if (slot >= 0) ST.w[slot].writes++;          /* past TL_MAX_WRITERS writers: fold into the last slot */
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long ns = (long long)now.tv_sec * 1000000000LL + now.tv_nsec;
    if (ST.tlast < 0) { ST.tlast = ns; return; }
    if (ns - ST.tlast < 1000000000LL) return;
    ST.tlast = ns;
    char who[256] = "";
    size_t used = 0;
    for (int i = 0; i < ST.n && used + 1 < sizeof(who); i++)
        used += (size_t)snprintf(who + used, sizeof(who) - used, "%s'%s'x%ld", i ? " " : "", ST.w[i].name, ST.w[i].writes);
    uint64_t usec = 0;
    bool have_lat = false;
    if (P.s && P.pa_latency) {
        int e = 0;
        int r = P.pa_latency(P.s, &usec, &e);
        /* PulseAudio's contract is 0 on success with the latency in *usec; this box's
         * pipewire-pulse answers with the latency as the return value and leaves *usec
         * at 0, so a positive return IS the observable here. */
        usec = r > 0 ? (uint64_t)r : usec;
        have_lat = usec > 0;
    } else if (!P.pa_latency && !ST.no_latency) {
        ST.no_latency = true;
        tl_log_line("audio stats: libpulse-simple has no pa_simple_get_latency; the latency stays unobservable");
    }
    char lat[24];
    if (have_lat) snprintf(lat, sizeof(lat), "%llu usec", (unsigned long long)usec);
    else snprintf(lat, sizeof(lat), "n/a");
    unsigned long fw = 0; uint32_t fmin = 0, fmax = 0;
    pthread_mutex_lock(&F.mu);
    fw = F.fw; fmin = F.fmin == UINT32_MAX ? 0 : F.fmin; fmax = F.fmax;
    pthread_mutex_unlock(&F.mu);
    tl_log_line("audio stats: %ld writes, %d thread(s) %s, frames %d..%d, %d Hz, latency %s, feeder %lu writes frames %u..%u",
                ST.total, ST.n, who, ST.lo == INT_MAX ? 0 : ST.lo, ST.hi, rate, lat, fw, fmin, fmax);
}

/*
 * TL_AUDIO_WRITE_CHUNK: split each guest write into chunks of this many frames before handing them
 * to pa_simple_write. The guest's OpenSL pump writes a fixed 1024-frame buffer; the Deck's PipeWire
 * (clock.quantum 512) splices the stream at a write boundary when a write spans more than one
 * quantum, so chunking to the quantum size aligns every write with the server's processing block.
 * Default (unset) = one write per guest callback, unchanged. Caching the value: it is a constant for
 * the process, and writes arrive ~47/s.
 */
static int tl_write_chunk(void)
{
    static int cached = -1;
    if (cached >= 0) return cached;
    const char *v = getenv("TL_AUDIO_WRITE_CHUNK");
    long n = v ? strtol(v, NULL, 10) : 0;
    cached = (n > 0 && n <= 65536) ? (int)n : 0;
    return cached;
}

/*
 * TL_AUDIO_DUMP=<path>: write every guest-side write's samples (interleaved s16le, exactly what
 * pulse_write receives from the OpenSL pump) to <path>, unbuffered so a killed run loses nothing.
 * The capture answers one question in the Deck splice investigation: are the seam samples already
 * in what the GAME produced, or only after libpulse/pipewire-pulse/the sink touched them? Paired
 * with a sink-monitor capture of the same run, the two files settle which side of the client
 * boundary the splice lives on. Off (one getenv) unless the knob is set; diagnostic only.
 */
static FILE *tl_dump_file(void)
{
    static FILE *fp;
    static int tried;
    if (tried) return fp;
    tried = 1;
    const char *path = getenv("TL_AUDIO_DUMP");
    if (!path || !*path) return NULL;
    fp = fopen(path, "wb");
    if (!fp) { tl_log_line("audio: pcm dump: cannot open %s (%s)", path, strerror(errno)); return NULL; }
    setvbuf(fp, NULL, _IONBF, 0);
    tl_log_line("audio: pcm dump -> %s (guest-side samples as pulse_write receives them)", path);
    return fp;
}

/* TL_AUDIO_TRACE=<path>: diagnostic hash/pointer trace of each guest->PulseAudio write and OpenSL
 * queue event, to see whether the buffer the dump sees is the same content pa_simple_write sends.
 * Writes to its own 4 KB-buffered file (not the flushed game log), so the trace barely perturbs
 * timing; silent chunks (all zero) are skipped. Off unless the knob is set; diagnostic only. */
static FILE *tl_trace_fp; static int tl_trace_tried;
int tl_audio_trace_on(void)
{
    if (!tl_trace_tried) {
        tl_trace_tried = 1;
        const char *path = getenv("TL_AUDIO_TRACE");
        if (path && *path) tl_trace_fp = fopen(path, "wb");
        if (tl_trace_fp) setvbuf(tl_trace_fp, NULL, _IOFBF, 4096);
    }
    return tl_trace_fp != NULL;
}
void tl_audio_trace(const char *fmt, ...)
{
    if (!tl_trace_fp) return;
    va_list ap; va_start(ap, fmt);
    vfprintf(tl_trace_fp, fmt, ap);
    va_end(ap);
    fputc('\n', tl_trace_fp);
}
static uint64_t tl_trace_hash(const void *p, size_t bytes)
{
    const unsigned char *b = p;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < bytes; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    return h;
}
#define TL_SILENCE_HASH 0xb43a063055adc383ULL  /* FNV-1a of 4096 zero bytes (all chunks of silence) */

static void pulse_write(const int16_t *samples, int frames, int channels, int rate)
{
    if (frames <= 0 || channels <= 0 || rate <= 0) return;
    pthread_mutex_lock(&P.mu);
    pulse_stats(frames, channels, rate);
    const size_t bf = (size_t)channels * 2u;   /* bytes per frame */
    const size_t ns = (size_t)frames * (size_t)channels;

    /* The guest's Wwise mixer mutates an already-enqueued OpenSL buffer asynchronously -- on the
     * Deck its late slot (every fourth write) is rewritten right as the pump reaches it.  The
     * pump used to hand the bare guest pointer to pa_simple_write(), which waits for Pulse to
     * make room BEFORE copying; whether that copy landed before or after the mixer's overwrite
     * decided whether the sink got the stale stream (the audible 1024-frame seam train) or the
     * fresh one (clean).  TL_AUDIO_DUMP's unbuffered fwrite only masked it by yielding the CPU
     * often enough.  Park briefly so the mixer finishes that write, then freeze a private copy:
     * everything downstream (dump, trace, ring, pa_simple_write) sees the same immutable data. */
    static long delay_us = -1;
    if (delay_us < 0) {
        const char *v = getenv("TL_AUDIO_WRITE_DELAY_US");
        long n = v ? strtol(v, NULL, 10) : 1000;
        delay_us = (n >= 0 && n <= 1000000) ? n : 1000;
    }
    if (delay_us > 0 && !P.failed) {
        struct timespec ts = { 0, delay_us * 1000L };
        nanosleep(&ts, NULL);
    }
    static int16_t *snap_buf; static size_t snap_cap;
    if (snap_cap < ns) {
        free(snap_buf);
        snap_buf = (int16_t *)malloc(ns * sizeof(int16_t));
        snap_cap = snap_buf ? ns : 0;
    }
    const int16_t *src = samples;
    if (snap_buf) { memcpy(snap_buf, samples, ns * sizeof(int16_t)); src = snap_buf; }

    FILE *d = tl_dump_file();
    if (d) fwrite(src, bf, (size_t)frames, d);
    static unsigned long tr_pw;
    uint64_t tr_h0 = 0; int tr_log = 0;
    if (tl_audio_trace_on()) {
        tr_h0 = tl_trace_hash(src, ns * 2u);
        if (tr_h0 != TL_SILENCE_HASH) {
            ++tr_pw; tr_log = 1;
            tl_audio_trace("pw #%lu ptr %p h %016llx f0 %d", tr_pw, (const void *)samples,
                           (unsigned long long)tr_h0, src[0]);
        }
    }
    if (P.failed) { pthread_mutex_unlock(&P.mu); pace_silence(frames, rate); return; }
    if (!P.s) {
        if (!pulse_open(rate, channels)) {
            P.failed = true;            /* logged once in pulse_open; no retry storm against a server that is not there */
            pthread_mutex_unlock(&P.mu); pace_silence(frames, rate); return;
        }
        P.rate = rate; P.channels = channels;
    } else if (rate != P.rate || channels != P.channels) {
        /* The guest's mixer came back at a different format: reopen at it (the stale samples of
         * the old format are dropped, not drained -- they belong to the old sound). Stop the feeder
         * first so it never writes into a freed stream. */
        pulse_feeder_stop();
        P.pa_free(P.s);
        if (!pulse_open(rate, channels)) {
            P.s = NULL; P.failed = true;
            pthread_mutex_unlock(&P.mu); pace_silence(frames, rate); return;
        }
        P.rate = rate; P.channels = channels;
    }

    if (tl_ring_on() && F.ring && F.thread_run) {
        /* Ring push: the guest only fills the client ring (blocking only when it is full -- that
         * is the pacing); the feeder thread issues the pa_simple_write calls, so the server-visible
         * call boundary no longer coincides with the guest pump's entry. */
        size_t done = 0;
        pthread_mutex_lock(&F.mu);
        while (done < (size_t)frames) {
            while (F.thread_run && !F.failed && F.count >= TL_RING_FRAMES)
                pthread_cond_wait(&F.cv, &F.mu);
            if (F.failed || !F.thread_run) {
                pthread_mutex_unlock(&F.mu);
                P.failed = true;
                pthread_mutex_unlock(&P.mu);
                pace_silence((int)((size_t)frames - done), rate);
                return;
            }
            const size_t room = TL_RING_FRAMES - F.count;
            const size_t n = ((size_t)frames - done < room) ? ((size_t)frames - done) : room;
            for (size_t i = 0; i < n; i++) {
                const size_t pos = (F.head + F.count + i) % TL_RING_FRAMES;
                memcpy(&F.ring[pos * (size_t)channels], &src[(done + i) * (size_t)channels], bf);
            }
            F.count += n;
            done += n;
            pthread_cond_broadcast(&F.cv);
        }
        pthread_mutex_unlock(&F.mu);
        pthread_mutex_unlock(&P.mu);
        return;
    }

    /* Direct write (TL_AUDIO_RING off, or the feeder is not running): one pa_simple_write per guest
     * callback, optionally split by TL_AUDIO_WRITE_CHUNK. */
    int err = 0;
    const int chunk = tl_write_chunk();
    int done = 0;
    while (done < frames) {
        const int n = (chunk > 0 && frames - done > chunk) ? chunk : frames - done;
        if (P.pa_write(P.s, src + (size_t)done * bf, (size_t)n * bf, &err) != 0) {
            /* The stream is dead (the sink went away under us): log once and pace silence from here
             * on, the way Apple's ring_write gives up on a queue the system stopped draining. */
            tl_log_line("audio: pulse: the write failed (%s); paced silence from here on",
                        P.pa_strerror && err ? P.pa_strerror(err) : "unknown");
            P.pa_free(P.s); P.s = NULL; P.failed = true;
            pthread_mutex_unlock(&P.mu); pace_silence(frames, rate); return;
        }
        done += n;
    }
    if (tr_log) {
        uint64_t h1 = tl_trace_hash(src, (size_t)frames * (size_t)channels * 2u);
        if (h1 != tr_h0) tl_audio_trace("pw #%lu AFTER h %016llx CHANGED", tr_pw, (unsigned long long)h1);
    }
    pthread_mutex_unlock(&P.mu);
}

/* TL_AUDIO_MUTE (the knob husk-tl-audio.c and husk-tl-audio-win.c honour): pace like a device
 * but make no sound. The hook stays NULL and the OpenSL player's sleep path (husk-tl-opensles.c)
 * paces the silence -- the same answer Apple's muted_write gives, with one less moving part.
 * TL_AUDIO=0 is a different, host-side knob (the Windows and Mac hosts gate the install call
 * with it, pvz2-windows.c's launch_game); the Linux hosts do the same where they install. */
void tl_audio_install(void)
{
    if (getenv("TL_AUDIO_MUTE")) return;
    void *h = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!h) { tl_log_line("audio: pulse: dlopen failed (%s); the game runs on paced silence", dlerror() ? dlerror() : "?"); return; }
    P.pa_new = (tl_pa_simple_new_fn)dlsym(h, "pa_simple_new");
    P.pa_write = (tl_pa_simple_write_fn)dlsym(h, "pa_simple_write");
    P.pa_drain = (tl_pa_simple_drain_fn)dlsym(h, "pa_simple_drain");
    P.pa_latency = (tl_pa_simple_get_latency_fn)dlsym(h, "pa_simple_get_latency");
    P.pa_free = (tl_pa_simple_free_fn)dlsym(h, "pa_simple_free");
    P.pa_strerror = (tl_pa_strerror_fn)dlsym(h, "pa_strerror");
    if (!P.pa_new || !P.pa_write || !P.pa_free) {
        tl_log_line("audio: pulse: libpulse-simple is missing entries; the game runs on paced silence");
        return;
    }
    tl_cocos_audio_hook = pulse_write;
}