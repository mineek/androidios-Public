#import <AVFoundation/AVFoundation.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <time.h>
#import "Audio.h"
#include "android/audio.h"

enum { RATE = 48000, MOST = 4096 };
static AVAudioEngine *engine;
static atomic_uint latency;                // frames until the speaker
static bool paused, wanted;                // like the engine, only used on the queue
static dispatch_queue_t queue;

// Stops the engine when Android has been silent for a while.
static void rest_later(void) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), queue, ^{
        if (!engine.isRunning) return;
        if (!audio_idle()) { rest_later(); return; }
        wanted = false;
        audio_resting(true);               // before it stops: a sound from here on wakes it again
        [engine pause];
    });
}

static void go(void) {
    if (paused || !wanted || engine.isRunning) return;
#if TARGET_OS_OSX
    NSError *error = nil;
    if (![engine startAndReturnError:&error]) dprintf(666, "AUDIO: %s\n", error.localizedDescription.UTF8String);
    atomic_store(&latency, (unsigned) (engine.outputNode.presentationLatency * RATE));
#else
    AVAudioSession *session = AVAudioSession.sharedInstance;
    static bool configured;
    if (!configured) {
        configured = true;
        [session setCategory:AVAudioSessionCategoryPlayback mode:AVAudioSessionModeDefault options:AVAudioSessionCategoryOptionMixWithOthers error:nil];
        [session setPreferredSampleRate:RATE error:nil];
        [session setPreferredIOBufferDuration:0.005 error:nil];
    }
    NSError *error = nil;
    if (![session setActive:YES error:&error] || ![engine startAndReturnError:&error]) dprintf(666, "AUDIO: %s\n", error.localizedDescription.UTF8String);
    atomic_store(&latency, (unsigned) (session.outputLatency * RATE));
#endif
    if (engine.isRunning) { audio_resting(false); rest_later(); }
}
static void wake(void) { dispatch_async(queue, ^{ wanted = true; go(); }); }

static void prepare(void);
void audio_start(void) {
    if (queue) return;
    queue = dispatch_queue_create("audio", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    dispatch_async(queue, ^{ prepare(); });
}
static void prepare(void) {
    engine = [AVAudioEngine new];
    AVAudioFormat *format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:RATE channels:2];
    AVAudioSourceNode *source = [[AVAudioSourceNode alloc] initWithFormat:format renderBlock:
        ^OSStatus(BOOL *silence, const AudioTimeStamp *time, AVAudioFrameCount count, AudioBufferList *out) {
            static float stereo[MOST * 2];
            float *left = out->mBuffers[0].mData, *right = out->mBuffers[1].mData;
            static mach_timebase_info_data_t base;
            if (!base.denom) mach_timebase_info(&base);
            // Android's clock also counts the time that the device slept.
            const uint64_t ahead = clock_gettime_nsec_np(CLOCK_MONOTONIC) - clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            uint64_t when = time->mHostTime * base.numer / base.denom + ahead;
            for (unsigned done = 0; done < count; ) {
                const unsigned n = MIN(count - done, MOST);
                audio_render(stereo, n, when, atomic_load_explicit(&latency, memory_order_relaxed));
                for (unsigned i = 0; i < n; i++) { left[done + i] = stereo[2 * i]; right[done + i] = stereo[2 * i + 1]; }
                done += n; when += n * 1000000000ull / RATE;
            }
            return noErr;
        }];
    [engine attachNode:source];
    [engine connect:source to:engine.mainMixerNode format:format];
#if TARGET_OS_OSX
    [NSNotificationCenter.defaultCenter addObserverForName:AVAudioEngineConfigurationChangeNotification
        object:engine queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) { dispatch_async(queue, ^{ go(); }); }];
#else
    // A phone call or other headphones stop the engine.
    for (NSNotificationName name in @[AVAudioSessionInterruptionNotification, AVAudioEngineConfigurationChangeNotification, AVAudioSessionMediaServicesWereResetNotification])
        [NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
            if ([n.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue] != AVAudioSessionInterruptionTypeBegan) dispatch_async(queue, ^{ go(); });
        }];
#endif
    audio_attach(wake);
}

void audio_pause(bool pause) {
    if (queue) dispatch_async(queue, ^{
        paused = pause;
        if (!engine) return;
        if (!pause) { go(); return; }
        [engine pause];
#if !TARGET_OS_OSX
        [AVAudioSession.sharedInstance setActive:NO withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:nil];
#endif
    });
}
