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
 * server-side buffer is full, so there is no ring and no feeder thread here (the Apple and
 * Windows files need those because AudioQueue and waveOut only hand back finished buffers).
 * The stream is opened at the guest's own rate and channel count -- no upsampling: PipeWire
 * resamples to the sink's rate, so the 24 kHz hack husk-tl-audio.c carries for AudioQueue (which
 * only opens at 44.1/48 kHz) has nothing to fix here.
 *
 * libpulse-simple.so.0 is dlopen'd at install time, never linked: the bookworm compat container
 * that builds the release artifacts has no libpulse-dev, and the flatpak runtime
 * (org.freedesktop.Platform 24.08) ships the library at runtime. If the dlopen fails -- or the
 * stream cannot be opened -- this logs one line and leaves the hook NULL (or paces the silence
 * itself): silent, paced, no crash, exactly like a muted run.
 */
#include "husk-tl-audio.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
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
typedef void (*tl_pa_simple_free_fn)(tl_pa_simple *s);
typedef const char *(*tl_pa_strerror_fn)(int error);

static struct {
    pthread_mutex_t mu;                 /* two writers exist (the OpenSL pump, the sound mixer): pa_simple is not thread-safe */
    tl_pa_simple_new_fn pa_new;
    tl_pa_simple_write_fn pa_write;
    tl_pa_simple_drain_fn pa_drain;     /* resolved per contract; the blocking write is the pacing, nothing here drains */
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

static bool pulse_open(int rate, int channels)
{
    const tl_pa_sample_spec ss = { TL_PA_SAMPLE_S16LE, (uint32_t)rate, (uint8_t)channels };
    const tl_pa_buffer_attr attr = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
    int err = 0;
    P.s = P.pa_new(NULL, "PvZ2 Reflourished", TL_PA_STREAM_PLAYBACK, NULL, "PvZ2", &ss, NULL, &attr, &err);
    if (!P.s) {
        tl_log_line("audio: pulse: no output (%s); the game runs on paced silence",
                    P.pa_strerror && err ? P.pa_strerror(err) : "unknown");
        return false;
    }
    tl_log_line("audio: pulse: output open, %d Hz, %d channel(s)", rate, channels);
    return true;
}

static void pulse_write(const int16_t *samples, int frames, int channels, int rate)
{
    if (frames <= 0 || channels <= 0 || rate <= 0) return;
    pthread_mutex_lock(&P.mu);
    if (P.failed) { pthread_mutex_unlock(&P.mu); pace_silence(frames, rate); return; }
    if (!P.s) {
        if (!pulse_open(rate, channels)) {
            P.failed = true;            /* logged once in pulse_open; no retry storm against a server that is not there */
            pthread_mutex_unlock(&P.mu); pace_silence(frames, rate); return;
        }
        P.rate = rate; P.channels = channels;
    } else if (rate != P.rate || channels != P.channels) {
        /* The guest's mixer came back at a different format: reopen at it (the stale samples of
         * the old format are dropped, not drained -- they belong to the old sound). */
        P.pa_free(P.s);
        if (!pulse_open(rate, channels)) {
            P.s = NULL; P.failed = true;
            pthread_mutex_unlock(&P.mu); pace_silence(frames, rate); return;
        }
        P.rate = rate; P.channels = channels;
    }
    int err = 0;
    if (P.pa_write(P.s, samples, (size_t)frames * (size_t)channels * 2u, &err) != 0) {
        /* The stream is dead (the sink went away under us): log once and pace silence from here
         * on, the way Apple's ring_write gives up on a queue the system stopped draining. */
        tl_log_line("audio: pulse: the write failed (%s); paced silence from here on",
                    P.pa_strerror && err ? P.pa_strerror(err) : "unknown");
        P.pa_free(P.s); P.s = NULL; P.failed = true;
        pthread_mutex_unlock(&P.mu); pace_silence(frames, rate); return;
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
    P.pa_free = (tl_pa_simple_free_fn)dlsym(h, "pa_simple_free");
    P.pa_strerror = (tl_pa_strerror_fn)dlsym(h, "pa_strerror");
    if (!P.pa_new || !P.pa_write || !P.pa_free) {
        tl_log_line("audio: pulse: libpulse-simple is missing entries; the game runs on paced silence");
        return;
    }
    tl_cocos_audio_hook = pulse_write;
}