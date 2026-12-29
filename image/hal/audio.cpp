// Sound: one speaker and one microphone, 48 kHz. The app mixes them with whatever
// else plays on the device (runtime/android/audio.c).
#define LOG_TAG "ios-audio"
#include "hal.h"
#define GFX_GUEST
#include "../../runtime/android/audio.h"
#include <aidl/android/hardware/audio/core/BnConfig.h>
#include <aidl/android/hardware/audio/core/BnModule.h>
#include <aidl/android/hardware/audio/core/BnStreamCommon.h>
#include <aidl/android/hardware/audio/core/BnStreamIn.h>
#include <aidl/android/hardware/audio/core/BnStreamOut.h>
#include <aidl/android/hardware/audio/effect/BnFactory.h>
#include <aidl/android/media/audio/common/AudioOutputFlags.h>
#include <fmq/AidlMessageQueue.h>
#include <sys/resource.h>
#include <pthread.h>
#include <algorithm>
#include <mutex>
#include <thread>
#include <vector>

using namespace aidl::android::hardware::audio::core;
using namespace aidl::android::media::audio::common;
using namespace aidl::android::hardware::audio::common;
namespace effect = aidl::android::hardware::audio::effect;
using aidl::android::hardware::common::fmq::SynchronizedReadWrite;
using ::android::AidlMessageQueue;
using S = ndk::ScopedAStatus;
using std::string, std::vector, std::shared_ptr;

static S ok() { return S::ok(); }
static S no() { return S::fromExceptionCode(EX_UNSUPPORTED_OPERATION); }
static S bad() { return S::fromExceptionCode(EX_ILLEGAL_ARGUMENT); }

static int64_t audio(uint64_t op, uint64_t a, uint64_t b) {
    register uint64_t x8 __asm__("x8") = AUDIO_SYSCALL, x0 __asm__("x0") = op, x1 __asm__("x1") = a, x2 __asm__("x2") = b;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory", "cc");
    return (int64_t) x0;
}

static constexpr int RATE = 48000, BURST = 240;
enum { OUT_MIX = 1, SPEAKER, IN_MIX, MICROPHONE };

// ---- streams -------------------------------------------------------------------------

class Stream : public BnStreamCommon {
    using D = StreamDescriptor;
    using State = D::State;
    using Tag = D::Command::Tag;
    AidlMessageQueue<D::Command, SynchronizedReadWrite> commands{1, true};
    AidlMessageQueue<D::Reply, SynchronizedReadWrite> replies{1, true};
    AidlMessageQueue<int8_t, SynchronizedReadWrite> data;
    const bool out; const int frame, cookie; const long size;
    State state = State::STANDBY;
    int64_t frames = 0;
    std::thread thread;
    std::mutex lock;

    void run() {
        pthread_setname_np(pthread_self(), out ? "speaker" : "microphone");
        setpriority(PRIO_PROCESS, 0, -19);
        vector<int8_t> buffer(size * frame);
        D::Command c;
        while (commands.readBlocking(&c, 1)) {
            D::Reply r;
            r.status = STATUS_OK;
            const bool active = state == State::ACTIVE, standby = state == State::STANDBY, paused = state == State::PAUSED;
            bool allowed = true;
            switch (c.getTag()) {
                case Tag::halReservedExit: if (c.get<Tag::halReservedExit>() == cookie) return; allowed = false; break;
                case Tag::getStatus: break;
                case Tag::start:
                    if (standby || state == State::DRAINING) state = State::IDLE; else if (paused) state = State::ACTIVE; else if (!active) allowed = false;
                    break;
                case Tag::burst: {
                    const int bytes = c.get<Tag::burst>();
                    if (standby || bytes < 0 || bytes % frame) { allowed = false; break; }
                    if (out) {
                        const size_t n = std::min({(size_t) bytes, data.availableToRead(), buffer.size()});
                        if (n && !data.read(buffer.data(), n)) { allowed = false; break; }
                        if (n) audio(AUDIO_WRITE, (uint64_t) buffer.data(), n / frame);
                        r.fmqByteCount = n;
                    } else {
                        const size_t n = std::min({(size_t) bytes, data.availableToWrite(), buffer.size()});
                        if (n) audio(AUDIO_READ, (uint64_t) buffer.data(), n / frame);
                        if (n && !data.write(buffer.data(), n)) { allowed = false; break; }
                        r.fmqByteCount = n;
                    }
                    frames += r.fmqByteCount / frame;
                    if (!paused) state = State::ACTIVE;
                    break;
                }
                case Tag::drain: if (active || state == State::IDLE || state == State::DRAINING) state = out ? State::IDLE : State::STANDBY; else allowed = false; break;
                case Tag::standby: if (state == State::IDLE || standby || paused) state = State::STANDBY; else allowed = false; break;
                case Tag::pause: if (active) state = State::PAUSED; else if (!paused) allowed = false; break;
                case Tag::flush: if (paused) state = State::IDLE; else if (state != State::IDLE) allowed = false; break;
            }
            if (!allowed) r.status = STATUS_INVALID_OPERATION;
            audio_time t = {};
            if (out) audio(AUDIO_TIME, (uint64_t) &t, 0);
            timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
            r.observable = {std::max<int64_t>(0, frames - t.latency), now.tv_sec * 1000000000ll + now.tv_nsec};
            r.hardware = r.observable;
            r.latencyMs = out ? t.latency * 1000 / RATE : 5;
            r.state = state;
            if (!replies.writeBlocking(&r, 1)) return;
        }
    }

  public:
    Stream(bool out, int channels, long size) : data(std::max(size, (long) BURST) * channels * 4, true), out(out), frame(channels * 4),
        cookie(std::hash<Stream *>{}(this) & 0x7fffffff), size(std::max(size, (long) BURST)) { thread = std::thread([this] { run(); }); }
    void end() {
        std::lock_guard g(lock);
        if (!thread.joinable()) return;
        D::Command c = D::Command::make<Tag::halReservedExit>(cookie);
        commands.writeBlocking(&c, 1);
        thread.join();
    }
    ~Stream() { end(); }
    void describe(D *d) {
        d->command = commands.dupeDesc(); d->reply = replies.dupeDesc();
        d->frameSizeBytes = frame; d->bufferSizeFrames = size;
        d->audio.set<D::AudioBuffer::Tag::fmq>(data.dupeDesc());
    }
    S close() override { end(); return ok(); }
    S prepareToClose() override { return ok(); }
    S updateHwAvSyncId(int32_t) override { return no(); }
    S getVendorParameters(const vector<string> &, vector<VendorParameter> *) override { return no(); }
    S setVendorParameters(const vector<VendorParameter> &, bool) override { return no(); }
    S addEffect(const shared_ptr<effect::IEffect> &) override { return no(); }
    S removeEffect(const shared_ptr<effect::IEffect> &) override { return no(); }
    S createMmapBuffer(MmapBufferDescriptor *) override { return no(); }
};

class Out : public BnStreamOut {
    shared_ptr<Stream> s;
    S getStreamCommon(shared_ptr<IStreamCommon> *r) override { *r = s; return ok(); }
    S updateMetadata(const SourceMetadata &) override { return ok(); }
    S updateOffloadMetadata(const AudioOffloadMetadata &) override { return no(); }
    S getHwVolume(vector<float> *) override { return no(); }
    S setHwVolume(const vector<float> &) override { return no(); }
    S getAudioDescriptionMixLevel(float *) override { return no(); }
    S setAudioDescriptionMixLevel(float) override { return no(); }
    S getDualMonoMode(AudioDualMonoMode *) override { return no(); }
    S setDualMonoMode(AudioDualMonoMode) override { return no(); }
    S getRecommendedLatencyModes(vector<AudioLatencyMode> *) override { return no(); }
    S setLatencyMode(AudioLatencyMode) override { return no(); }
    S getPlaybackRateParameters(AudioPlaybackRate *) override { return no(); }
    S setPlaybackRateParameters(const AudioPlaybackRate &) override { return no(); }
    S selectPresentation(int32_t, int32_t) override { return no(); }
  public:
    explicit Out(shared_ptr<Stream> s) : s(std::move(s)) {}
};
class In : public BnStreamIn {
    shared_ptr<Stream> s;
    S getStreamCommon(shared_ptr<IStreamCommon> *r) override { *r = s; return ok(); }
    S getActiveMicrophones(vector<MicrophoneDynamicInfo> *r) override { r->clear(); return ok(); }
    S getMicrophoneDirection(MicrophoneDirection *) override { return no(); }
    S setMicrophoneDirection(MicrophoneDirection) override { return no(); }
    S getMicrophoneFieldDimension(float *) override { return no(); }
    S setMicrophoneFieldDimension(float) override { return no(); }
    S updateMetadata(const SinkMetadata &) override { return ok(); }
    S getHwGain(vector<float> *) override { return no(); }
    S setHwGain(const vector<float> &) override { return no(); }
  public:
    explicit In(shared_ptr<Stream> s) : s(std::move(s)) {}
};

// ---- the module -------------------------------------------------------------------------

static AudioFormatDescription floats() { AudioFormatDescription f; f.type = AudioFormatType::PCM; f.pcm = PcmType::FLOAT_32_BIT; return f; }
static AudioChannelLayout channels(bool out) {
    return AudioChannelLayout::make<AudioChannelLayout::Tag::layoutMask>(out ? AudioChannelLayout::LAYOUT_STEREO : AudioChannelLayout::LAYOUT_MONO);
}
static AudioIoFlags flags(bool out, int bits) { return out ? AudioIoFlags::make<AudioIoFlags::Tag::output>(bits) : AudioIoFlags::make<AudioIoFlags::Tag::input>(bits); }

static AudioPort port(int id) {
    const bool out = id == OUT_MIX || id == SPEAKER;
    AudioPort p;
    p.id = id;
    AudioProfile profile;
    profile.format = floats(); profile.channelMasks = {channels(out)}; profile.sampleRates = {RATE};
    p.profiles = {profile};
    p.flags = flags(out, id == OUT_MIX ? 1 << (int) AudioOutputFlags::PRIMARY | 1 << (int) AudioOutputFlags::FAST : 0);
    if (id == OUT_MIX || id == IN_MIX) {
        p.name = out ? "primary output" : "primary input";
        AudioPortMixExt m;
        m.maxOpenStreamCount = 1; m.maxActiveStreamCount = 1;
        p.ext = AudioPortExt::make<AudioPortExt::Tag::mix>(m);
    } else {
        p.name = out ? "Speaker" : "Built-In Mic";
        AudioPortDeviceExt d;
        d.device.type.type = out ? AudioDeviceType::OUT_SPEAKER : AudioDeviceType::IN_MICROPHONE;
        d.flags = 1 << AudioPortDeviceExt::FLAG_INDEX_DEFAULT_DEVICE;
        p.ext = AudioPortExt::make<AudioPortExt::Tag::device>(d);
    }
    return p;
}

class Module : public BnModule {
    std::mutex lock;
    vector<AudioPortConfig> configs;
    vector<AudioPatch> patches;
    int next = 100;
    bool muted = false, mic_muted = false;

    AudioPortConfig *config(int id) {
        for (auto &c : configs) if (c.id == id) return &c;
        return nullptr;
    }
    static bool is_out(const AudioPortConfig &c) { return c.portId == OUT_MIX || c.portId == SPEAKER; }
    static AudioPortConfig fresh(int id) {
        const AudioPort p = port(id);
        AudioPortConfig c;
        c.portId = id; c.sampleRate = Int{RATE}; c.channelMask = p.profiles[0].channelMasks[0]; c.format = p.profiles[0].format; c.flags = p.flags; c.ext = p.ext;
        return c;
    }

    S setAudioPortConfig(const AudioPortConfig &wanted, AudioPortConfig *out, bool *applied) override {
        std::lock_guard g(lock);
        AudioPortConfig *old = wanted.id ? config(wanted.id) : nullptr;
        if (wanted.id && !old) return bad();
        const int id = old ? old->portId : wanted.portId;
        if (id < OUT_MIX || id > MICROPHONE) return bad();
        AudioPortConfig c = old ? *old : fresh(id);
        const AudioPortConfig exact = fresh(id);
        *applied = (!wanted.sampleRate || wanted.sampleRate == exact.sampleRate) && (!wanted.channelMask || wanted.channelMask == exact.channelMask)
            && (!wanted.format || wanted.format == exact.format);
        if (wanted.flags) c.flags = wanted.flags;
        if (wanted.ext.getTag() != AudioPortExt::Tag::unspecified) c.ext = wanted.ext;
        *out = c;
        if (!*applied) { out->id = wanted.id; return ok(); }
        if (!old) { c.id = next++; configs.push_back(c); } else *old = c;
        *out = c;
        return ok();
    }
    S resetAudioPortConfig(int32_t id) override {
        std::lock_guard g(lock);
        const size_t n = configs.size();
        std::erase_if(configs, [&](auto &c) { return c.id == id; });
        return configs.size() < n ? ok() : bad();
    }
    S setAudioPatch(const AudioPatch &wanted, AudioPatch *out) override {
        std::lock_guard g(lock);
        if (wanted.sourcePortConfigIds.size() != 1 || wanted.sinkPortConfigIds.size() != 1) return bad();
        const AudioPortConfig *a = config(wanted.sourcePortConfigIds[0]), *b = config(wanted.sinkPortConfigIds[0]);
        if (!a || !b || !((a->portId == OUT_MIX && b->portId == SPEAKER) || (a->portId == MICROPHONE && b->portId == IN_MIX))) return bad();
        AudioPatch p = wanted;
        p.minimumStreamBufferSizeFrames = BURST;
        p.latenciesMs = {15};
        for (auto &q : patches) if (p.id && q.id == p.id) { q = p; *out = p; return ok(); }
        if (p.id) return bad();
        p.id = next++;
        patches.push_back(p);
        *out = p;
        return ok();
    }
    S resetAudioPatch(int32_t id) override {
        std::lock_guard g(lock);
        const size_t n = patches.size();
        std::erase_if(patches, [&](auto &p) { return p.id == id; });
        return patches.size() < n ? ok() : bad();
    }
    S getAudioPatches(vector<AudioPatch> *r) override { std::lock_guard g(lock); *r = patches; return ok(); }
    S getAudioPortConfigs(vector<AudioPortConfig> *r) override { std::lock_guard g(lock); *r = configs; return ok(); }
    S getAudioPort(int32_t id, AudioPort *r) override { if (id < OUT_MIX || id > MICROPHONE) return bad(); *r = port(id); return ok(); }
    S getAudioPorts(vector<AudioPort> *r) override { for (int i = OUT_MIX; i <= MICROPHONE; i++) r->push_back(port(i)); return ok(); }
    S getAudioRoutes(vector<AudioRoute> *r) override { *r = {{{OUT_MIX}, SPEAKER, false}, {{MICROPHONE}, IN_MIX, false}}; return ok(); }
    S getAudioRoutesForAudioPort(int32_t id, vector<AudioRoute> *r) override {
        if (id < OUT_MIX || id > MICROPHONE) return bad();
        if (id <= SPEAKER) *r = {{{OUT_MIX}, SPEAKER, false}}; else *r = {{{MICROPHONE}, IN_MIX, false}};
        return ok();
    }
    S openOutputStream(const OpenOutputStreamArguments &a, OpenOutputStreamReturn *r) override {
        std::lock_guard g(lock);
        const AudioPortConfig *c = config(a.portConfigId);
        if (!c || c->portId != OUT_MIX || a.bufferSizeFrames < BURST) return bad();
        auto s = ndk::SharedRefBase::make<Stream>(true, 2, a.bufferSizeFrames);
        s->describe(&r->desc);
        r->stream = ndk::SharedRefBase::make<Out>(s);
        return ok();
    }
    S openInputStream(const OpenInputStreamArguments &a, OpenInputStreamReturn *r) override {
        std::lock_guard g(lock);
        const AudioPortConfig *c = config(a.portConfigId);
        if (!c || c->portId != IN_MIX || a.bufferSizeFrames < BURST) return bad();
        auto s = ndk::SharedRefBase::make<Stream>(false, 1, a.bufferSizeFrames);
        s->describe(&r->desc);
        r->stream = ndk::SharedRefBase::make<In>(s);
        return ok();
    }

    S setModuleDebug(const ModuleDebug &) override { return ok(); }
    S getTelephony(shared_ptr<ITelephony> *r) override { r->reset(); return ok(); }
    S getBluetooth(shared_ptr<IBluetooth> *r) override { r->reset(); return ok(); }
    S getBluetoothA2dp(shared_ptr<IBluetoothA2dp> *r) override { r->reset(); return ok(); }
    S getBluetoothLe(shared_ptr<IBluetoothLe> *r) override { r->reset(); return ok(); }
    S connectExternalDevice(const AudioPort &, AudioPort *) override { return bad(); }
    S disconnectExternalDevice(int32_t) override { return bad(); }
    S prepareToDisconnectExternalDevice(int32_t) override { return bad(); }
    S getSupportedPlaybackRateFactors(SupportedPlaybackRateFactors *) override { return no(); }
    S getMasterMute(bool *r) override { *r = muted; return ok(); }
    S setMasterMute(bool) override { return no(); }
    S getMasterVolume(float *) override { return no(); }
    S setMasterVolume(float) override { return no(); }
    S getMicMute(bool *r) override { *r = mic_muted; return ok(); }
    S setMicMute(bool m) override { mic_muted = m; return ok(); }
    S getMicrophones(vector<MicrophoneInfo> *r) override { r->clear(); return ok(); }
    S updateAudioMode(AudioMode) override { return ok(); }
    S updateScreenRotation(ScreenRotation) override { return ok(); }
    S updateScreenState(bool) override { return ok(); }
    S getSoundDose(shared_ptr<sounddose::ISoundDose> *r) override { r->reset(); return ok(); }
    S generateHwAvSyncId(int32_t *) override { return no(); }
    S getVendorParameters(const vector<string> &, vector<VendorParameter> *) override { return no(); }
    S setVendorParameters(const vector<VendorParameter> &, bool) override { return no(); }
    S addDeviceEffect(int32_t, const shared_ptr<effect::IEffect> &) override { return no(); }
    S removeDeviceEffect(int32_t, const shared_ptr<effect::IEffect> &) override { return no(); }
    S getMmapPolicyInfos(AudioMMapPolicyType, vector<AudioMMapPolicyInfo> *r) override { r->clear(); return ok(); }
    S supportsVariableLatency(bool *r) override { *r = false; return ok(); }
    S getAAudioMixerBurstCount(int32_t *r) override { *r = DEFAULT_AAUDIO_MIXER_BURST_COUNT; return ok(); }
    S getAAudioHardwareBurstMinUsec(int32_t *r) override { *r = DEFAULT_AAUDIO_HARDWARE_BURST_MIN_DURATION_US; return ok(); }
};

class Config : public BnConfig {
    S getSurroundSoundConfig(SurroundSoundConfig *r) override { *r = {}; return ok(); }
    S getEngineConfig(AudioHalEngineConfig *r) override {
        using D = AudioHalVolumeCurve::DeviceCategory;
        static const struct { const char *stream; D device; struct { int8_t index; int millibels; } points[12]; } all[] = {
#include "volumes.inc"
        };
        for (auto &v : all) {
            if (r->volumeGroups.empty() || r->volumeGroups.back().name != v.stream) r->volumeGroups.push_back({v.stream, -1, -1, {}});
            AudioHalVolumeCurve c;
            c.deviceCategory = v.device;
            for (auto &p : v.points) if (&p == v.points || p.index) c.curvePoints.push_back({p.index, p.millibels});
            r->volumeGroups.back().volumeCurves.push_back(std::move(c));
        }
        return ok();
    }
};

// Effects would need code from the vendor.
class Effects : public effect::BnFactory {
    S queryEffects(const std::optional<AudioUuid> &, const std::optional<AudioUuid> &, const std::optional<AudioUuid> &, vector<effect::Descriptor> *r) override { r->clear(); return ok(); }
    S queryProcessing(const std::optional<effect::Processing::Type> &, vector<effect::Processing> *r) override { r->clear(); return ok(); }
    S createEffect(const AudioUuid &, shared_ptr<effect::IEffect> *) override { return bad(); }
    S destroyEffect(const shared_ptr<effect::IEffect> &) override { return bad(); }
};

void start_audio() {
    serve<Config>();
    serve<Effects>();
    serve<Module>();
}
