// Sound, by a system call of its own: 48 kHz, stereo, floats out and mono in.
// image/hal/audio.cpp is the other side.
#ifndef ANDROID_AUDIO_H
#define ANDROID_AUDIO_H
#include <stdint.h>

#define AUDIO_SYSCALL 0x4c5b               // x0 one of these, x1.. its arguments; results are negative errors or
enum {
    AUDIO_WRITE,                           // const float (*)[2], frames: waits until all are taken
    AUDIO_TIME,                            // struct audio_time *
    AUDIO_READ,                            // float *, frames: waits for them
};
struct audio_time { uint64_t played, when; uint32_t latency, pad; };       // frames, CLOCK_MONOTONIC, frames still to be heard

#ifndef GFX_GUEST
#include <stddef.h>
#include <stdbool.h>
uint64_t audio_call(const uint64_t *regs);
// The app's side, called by its audio thread.
void audio_render(float *stereo, unsigned frames, uint64_t when, unsigned device_latency);
void audio_capture(const float *mono, unsigned frames);
// A device that runs costs a wakeup every few milliseconds, also for silence. So
// the app stops it when audio_idle() and says so with audio_resting(true); wake is
// then called, from any thread and maybe more than once, when there is a sound.
void audio_attach(void (*wake)(void));
bool audio_idle(void);
void audio_resting(bool resting);
#endif
#endif
