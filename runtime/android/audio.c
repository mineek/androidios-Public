#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "android/audio.h"

#define RING 8192                          // frames, a power of two
static float ring[RING][2], mic[RING];
static _Atomic uint64_t written, played, captured, heard;      // the positions of writers and readers
static _Atomic uint64_t played_when; static _Atomic unsigned device_latency, quantum = 240;
static lock_t audio_lock = LOCK_INITIALIZER;
static cond_t room = COND_INITIALIZER;
static bool have_device, have_mic;
static _Atomic bool resting; static _Atomic uint64_t last_write, last_wake;
static void (*wake_device)(void);

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }
// As much as keeps a device busy that asks for this many frames at a time.
static uint64_t target(void) { const unsigned q = quantum; return q * 2 < 480 ? 480 : q * 2 > RING / 2 ? RING / 2 : q * 2; }

static void render(float *out, unsigned frames, uint64_t when, unsigned latency) {
    const uint64_t at = played, have = written - at;
    const unsigned n = have < frames ? (unsigned) have : frames;
    for (unsigned i = 0; out && i < n; i++) memcpy(out + 2 * i, ring[(at + i) & (RING - 1)], sizeof *ring);
    if (out) memset(out + 2 * n, 0, (frames - n) * sizeof *ring);
    quantum = frames; device_latency = latency; played_when = when; played = at + n;
    notify(&room);                         // without the lock: a sound thread waits for nobody, and writers look again soon
}
void audio_render(float *out, unsigned frames, uint64_t when, unsigned latency) { have_device = true; render(out, frames, when, latency); }
void audio_capture(const float *mono, unsigned frames) {
    have_mic = true;
    const uint64_t at = captured;
    for (unsigned i = 0; i < frames; i++) mic[(at + i) & (RING - 1)] = mono[i];
    captured = at + frames;
    notify(&room);
}
void audio_attach(void (*wake)(void)) { wake_device = wake; resting = true; have_device = true; }
void audio_resting(bool is) { last_wake = 0; resting = is; }
bool audio_idle(void) { return now() - last_write > 2000000000 && written == played; }
// Without a device, time passes all the same.
static void *timer(void *UNUSED(arg)) {
    for (uint64_t next = now(); !have_device; ) {
        next += 5000000;
        const int64_t left = next - now();
        if (left > 0) nanosleep(&(struct timespec) {0, left}, NULL); else next = now();
        render(NULL, 240, now(), 0);
    }
    return NULL;
}
static void start(void) { pthread_t t; if (!pthread_create(&t, NULL, timer, NULL)) pthread_detach(t); }

static int wait_room(void) {
    struct timespec soon = {.tv_nsec = 4000000};
    lock(&audio_lock);
    const int err = wait_for(&room, &audio_lock, &soon);
    unlock(&audio_lock);
    return err == _ETIMEDOUT ? 0 : err;
}

static int64_t play(addr_t from, uint64_t frames) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (!have_device) pthread_once(&once, start);
    uint64_t done = 0;
    while (done < frames) {
        const uint64_t t = now();
        last_write = t;
        // Again after a while: it may not have been possible, as during a call.
        if (resting && t - last_wake > 500000000) { last_wake = t; wake_device(); }
        const uint64_t at = written, full = at - played, most = target();
        if (full >= most) {
            const int err = wait_room();
            if (err) return done ? (int64_t) done : err;
            continue;
        }
        uint64_t n = most - full, end = RING - (at & (RING - 1));
        if (n > frames - done) n = frames - done;
        if (n > end) n = end;
        if (user_read(from + done * sizeof *ring, ring[at & (RING - 1)], n * sizeof *ring)) return _EFAULT;
        written = at + n; done += n;
    }
    return done;
}
static int64_t record(addr_t to, uint64_t frames) {
    if (!have_mic) {                       // silence, as long as it takes
        static const float none[256];
        nanosleep(&(struct timespec) {.tv_nsec = frames * 1000000000ull / 48000 % 1000000000}, NULL);
        for (uint64_t i = 0; i < frames; i += 256) if (user_write(to + i * 4, none, (frames - i < 256 ? frames - i : 256) * 4)) return _EFAULT;
        return frames;
    }
    for (uint64_t done = 0; done < frames; ) {
        if (captured - heard > RING / 2) heard = captured - frames;       // too late for the rest
        const uint64_t at = heard, end = RING - (at & (RING - 1));
        uint64_t n = captured - at;
        if (!n) { const int err = wait_room(); if (err) return done ? (int64_t) done : err; continue; }
        if (n > frames - done) n = frames - done;
        if (n > end) n = end;
        if (user_write(to + done * 4, mic + (at & (RING - 1)), n * 4)) return _EFAULT;
        heard = at + n; done += n;
    }
    return frames;
}

uint64_t audio_call(const uint64_t *x) {
    switch (x[0]) {
        case AUDIO_WRITE: return play(x[1], x[2]);
        case AUDIO_READ: return x[2] > RING / 4 ? (uint64_t) _EINVAL : (uint64_t) record(x[1], x[2]);
        case AUDIO_TIME: {
            struct audio_time t = {.played = played, .when = played_when};
            t.latency = written - t.played + device_latency;
            return (int64_t) (user_put(x[1], t) ? _EFAULT : 0);
        }
    }
    return (int64_t) _EINVAL;
}
