#import <AVFoundation/AVFoundation.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <time.h>
#import "Audio.h"
#include "android/audio.h"

enum { RATE = 48000, MOST = 4096 };
static AVAudioEngine *engine;
static atomic_uint latency;                // frames until the speaker
static bool paused;

static void go(void) {
    if (paused || engine.isRunning) return;
    AVAudioSession *session = AVAudioSession.sharedInstance;
    [session setCategory:AVAudioSessionCategoryPlayback mode:AVAudioSessionModeDefault options:AVAudioSessionCategoryOptionMixWithOthers error:nil];
    [session setPreferredSampleRate:RATE error:nil];
    [session setPreferredIOBufferDuration:0.005 error:nil];
    NSError *error = nil;
    if (![session setActive:YES error:&error] || ![engine startAndReturnError:&error]) dprintf(666, "AUDIO: %s\n", error.localizedDescription.UTF8String);
    atomic_store(&latency, (unsigned) (session.outputLatency * RATE));
}

void audio_start(void) {
    if (engine) return;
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
    // A phone call or other headphones stop the engine.
    for (NSNotificationName name in @[AVAudioSessionInterruptionNotification, AVAudioEngineConfigurationChangeNotification, AVAudioSessionMediaServicesWereResetNotification])
        [NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
            if ([n.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue] != AVAudioSessionInterruptionTypeBegan) go();
        }];
    go();
}

void audio_pause(bool pause) {
    paused = pause;
    if (!engine) return;
    if (pause) { [engine pause]; [AVAudioSession.sharedInstance setActive:NO withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:nil]; }
    else go();
}
