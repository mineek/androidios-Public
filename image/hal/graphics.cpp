// Graphics buffers, and the screen. The app composes the layers with Metal,
// straight into what it shows, so SurfaceFlinger only has to draw what Metal's
// side does not know: blurs, rounded corners, colors other than plain ones.
#define LOG_TAG "ios-graphics"
#include "hal.h"
#include "../gfx/handle.h"
#include <aidl/android/hardware/graphics/allocator/AllocationError.h>
#include <aidl/android/hardware/graphics/allocator/BnAllocator.h>
#include <aidl/android/hardware/graphics/composer3/BnComposer.h>
#include <aidl/android/hardware/graphics/composer3/BnComposerClient.h>
#include <android/binder_ibinder_platform.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <algorithm>
#include <map>
#include <mutex>
#include <thread>

using ndk::ScopedAStatus;
using ndk::ScopedFileDescriptor;
using aidl::android::hardware::common::NativeHandle;
namespace alloc = aidl::android::hardware::graphics::allocator;
namespace common = aidl::android::hardware::graphics::common;
using common::PixelFormat;
using common::Dataspace;

// ---- buffers -------------------------------------------------------------------------

class Allocator : public alloc::BnAllocator {
    static bool known(PixelFormat f) {
        switch ((int) f) {
            case 1: case 2: case 3: case 4: case 5: case 0x11: case 0x16: case 0x21: case 0x22: case 0x23: case 0x2b:
            case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: case 0x36: case 0x38: case 0x32315659: return true;
        }
        return false;
    }
    static bool can(const alloc::BufferDescriptorInfo &d) {
        return known(d.format) && d.width > 0 && d.height > 0 && d.layerCount > 0 && !d.reservedSize && d.additionalOptions.empty()
            && !((uint64_t) d.usage & (uint64_t) common::BufferUsage::PROTECTED);
    }
    static ScopedAStatus fail(alloc::AllocationError e) { return ScopedAStatus::fromServiceSpecificError((int32_t) e); }
    ScopedAStatus allocate(const std::vector<uint8_t> &, int32_t, alloc::AllocationResult *) override { return fail(alloc::AllocationError::UNSUPPORTED); }
    ScopedAStatus allocate2(const alloc::BufferDescriptorInfo &d, int32_t count, alloc::AllocationResult *out) override {
        if (!can(d)) return fail(alloc::AllocationError::UNSUPPORTED);
        for (int i = 0; i < count; i++) {
            gfx_buffer b = {.width = (uint32_t) d.width, .height = (uint32_t) d.height, .layers = (uint32_t) d.layerCount, .format = (uint32_t) d.format, .usage = (uint64_t) d.usage};
            const int fd = gfx_call(GFX_ALLOC, (uint64_t) &b, 0, 0, 0);
            if (fd < 0) { LOG(ERROR, "no buffer of %dx%d, format %d: %d", d.width, d.height, (int) d.format, fd); return fail(alloc::AllocationError::NO_RESOURCES); }
            gfx_meta m = {};
            memcpy(m.name, d.name.data(), std::min(sizeof m.name - 1, d.name.size()));
            gfx_call(GFX_META, fd, (uint64_t) &m, sizeof m, 1);
            NativeHandle h;
            h.fds.emplace_back(fd);
            h.ints.resize(GFX_INTS);
            h.ints[0] = GFX_MAGIC;
            memcpy(&h.ints[1], &b, sizeof b);
            out->stride = gfx_pixel_stride(&b);
            out->buffers.push_back(std::move(h));
        }
        return ScopedAStatus::ok();
    }
    ScopedAStatus isSupported(const alloc::BufferDescriptorInfo &d, bool *out) override { *out = can(d); return ScopedAStatus::ok(); }
    ScopedAStatus getIMapperLibrarySuffix(std::string *out) override { *out = "ios"; return ScopedAStatus::ok(); }
};

// ---- the screen ------------------------------------------------------------------------

using namespace aidl::android::hardware::graphics::composer3;
using Callback = std::shared_ptr<IComposerCallback>;

static ScopedAStatus ok() { return ScopedAStatus::ok(); }
static ScopedAStatus error(int e) { return ScopedAStatus::fromServiceSpecificError(e); }

// Buffers are sent once, and then named by their slot.
struct Slots {
    std::map<int, ScopedFileDescriptor> fds;
    int current = -1;
    void set(const Buffer &b) {
        if (b.handle && !b.handle->fds.empty()) fds[b.slot] = ScopedFileDescriptor(fcntl(b.handle->fds[0].get(), F_DUPFD_CLOEXEC, 0));
        else if (b.handle) fds.erase(b.slot);
        current = b.slot;
    }
    int fd() const { auto i = fds.find(current); return i == fds.end() ? -1 : i->second.get(); }
};
static ScopedFileDescriptor take(const Buffer &b) {
    return ScopedFileDescriptor(b.fence.get() >= 0 ? fcntl(b.fence.get(), F_DUPFD_CLOEXEC, 0) : -1);
}
static bool identity(const std::vector<float> &m) {
    for (size_t i = 0; i < m.size(); i++) if (m[i] != (i % 5 ? 0.f : 1.f)) return false;
    return true;
}

struct Layer {
    Slots buffers;
    ScopedFileDescriptor fence;
    Composition wanted = Composition::INVALID, used = Composition::INVALID;
    Dataspace dataspace = Dataspace::UNKNOWN;
    int z = 0;
    bool plain = true;                     // no color transform or table
    gfx_layer g = {.buffer = -1, .fence = -1, .alpha = 1, .blend = 1};
};

class Client : public BnComposerClient {
    static constexpr int64_t DISPLAY = 0;
    std::mutex lock, vsync_lock;
    std::condition_variable vsync_cond;
    bool vsync = false, on = true, gone = false;
    Callback callback;
    std::map<int64_t, Layer> layers;
    int64_t next_layer = 1;
    Slots target;
    ScopedFileDescriptor target_fence;
    int target_z = -1;                     // where the client's part goes, or -1
    bool plain = true;
    gfx_screen screen = {};
    std::thread vsync_thread;

    void vsyncs() {
        pthread_setname_np(pthread_self(), "vsync");
        setpriority(PRIO_PROCESS, 0, -9);
        for (;;) {
            Callback c;
            {
                std::unique_lock l(vsync_lock);
                vsync_cond.wait(l, [&] { return vsync || gone; });
                if (gone) return;
                c = callback;
            }
            gfx_vsync v;
            if (gfx_call(GFX_VSYNC, (uint64_t) &v, 0, 0, 0) < 0) continue;
            std::unique_lock l(vsync_lock);
            if (vsync && c) c->onVsync(DISPLAY, v.when, v.period);
        }
    }

    static bool metal_can(const Layer &l) {
        switch (l.wanted) {
            case Composition::SOLID_COLOR: return l.plain;
            case Composition::DEVICE: case Composition::CURSOR: case Composition::REFRESH_RATE_INDICATOR: {
                const int transfer = (int) l.dataspace & (int) Dataspace::TRANSFER_MASK;
                return l.plain && transfer != (int) Dataspace::TRANSFER_ST2084 && transfer != (int) Dataspace::TRANSFER_HLG && l.buffers.fd() >= 0;
            }
            default: return false;
        }
    }
    std::vector<Layer *> sorted() {
        std::vector<Layer *> r;
        for (auto &[id, l] : layers) r.push_back(&l);
        std::stable_sort(r.begin(), r.end(), [](Layer *a, Layer *b) { return a->z < b->z; });
        return r;
    }
    // Who draws what. All that the client draws ends up in one picture, so layers between its own are its too.
    bool validate(std::vector<CommandResultPayload> *out) {
        auto all = sorted();
        int first = -1, last = -1;
        for (int i = 0; i < (int) all.size(); i++)
            if (!plain || !metal_can(*all[i])) { if (first < 0) first = i; last = i; }
        for (int i = 0; i < (int) all.size(); i++)
            all[i]->used = first >= 0 && i >= first && i <= last ? Composition::CLIENT : all[i]->wanted == Composition::SOLID_COLOR ? Composition::SOLID_COLOR : Composition::DEVICE;
        target_z = first >= 0 ? all[first]->z : -1;
        ChangedCompositionTypes changed{.display = DISPLAY};
        for (auto &[id, l] : layers) if (l.used != l.wanted) changed.layers.push_back({id, l.used});
        const bool same = changed.layers.empty();
        if (!same) out->push_back(std::move(changed));
        return same;
    }
    void present(std::vector<CommandResultPayload> *out) {
        std::vector<gfx_layer> list;
        std::vector<int64_t> shown;
        bool client = false;
        for (Layer *l : sorted()) {
            if (l->used == Composition::CLIENT) {
                if (client) continue;
                client = true;
                if (target.fd() < 0) continue;
                const float w = screen.width, h = screen.height;
                list.push_back({.buffer = target.fd(), .fence = target_fence.get(), .crop = {0, 0, w, h}, .frame = {0, 0, w, h}, .alpha = 1, .blend = 2});
                continue;
            }
            gfx_layer g = l->g;
            g.buffer = l->used == Composition::SOLID_COLOR ? -1 : l->buffers.fd();
            g.fence = l->fence.get();
            list.push_back(g);
        }
        for (auto &[id, l] : layers) if (l.used == Composition::DEVICE) shown.push_back(id);
        gfx_draw d = {.layers = list.data(), .count = (uint32_t) (on ? list.size() : 0), .released = -1, .shown = -1};
        const int64_t r = gfx_call(GFX_DRAW, (uint64_t) &d, 0, 0, 0);
        if (r < 0) LOG(ERROR, "%zu layers were not drawn: %d", list.size(), (int) r);
        for (auto &[id, l] : layers) l.fence.set(-1);
        target_fence.set(-1);
        if (r < 0) return;
        ScopedFileDescriptor released(d.released);
        out->push_back(PresentFence{.display = DISPLAY, .fence = ScopedFileDescriptor(d.shown)});
        ReleaseFences f{.display = DISPLAY};
        for (int64_t id : shown) f.layers.push_back({id, ScopedFileDescriptor(fcntl(released.get(), F_DUPFD_CLOEXEC, 0))});
        out->push_back(std::move(f));
    }

    void change(const LayerCommand &c) {
        if (c.layerLifecycleBatchCommandType == LayerLifecycleBatchCommandType::DESTROY) { layers.erase(c.layer); return; }
        if (c.layerLifecycleBatchCommandType == LayerLifecycleBatchCommandType::CREATE) layers.try_emplace(c.layer);
        auto i = layers.find(c.layer);
        if (i == layers.end()) return;
        Layer &l = i->second;
        if (c.bufferSlotsToClear) for (int s : *c.bufferSlotsToClear) l.buffers.fds.erase(s);
        if (c.buffer) { l.buffers.set(*c.buffer); l.fence = take(*c.buffer); }
        if (c.blendMode) l.g.blend = (uint32_t) c.blendMode->blendMode;
        if (c.color) { l.g.color[0] = c.color->r; l.g.color[1] = c.color->g; l.g.color[2] = c.color->b; l.g.color[3] = c.color->a; }
        if (c.composition) l.wanted = c.composition->composition;
        if (c.dataspace) l.dataspace = c.dataspace->dataspace;
        if (c.displayFrame) { const auto &f = *c.displayFrame; l.g.frame[0] = f.left; l.g.frame[1] = f.top; l.g.frame[2] = f.right; l.g.frame[3] = f.bottom; }
        if (c.sourceCrop) { const auto &f = *c.sourceCrop; l.g.crop[0] = f.left; l.g.crop[1] = f.top; l.g.crop[2] = f.right; l.g.crop[3] = f.bottom; }
        if (c.planeAlpha) l.g.alpha = c.planeAlpha->alpha;
        if (c.transform) l.g.transform = (uint32_t) c.transform->transform;
        if (c.z) l.z = c.z->z;
        if (c.colorTransform) l.plain = identity(*c.colorTransform);
    }

    ScopedAStatus executeCommands(const std::vector<DisplayCommand> &commands, std::vector<CommandResultPayload> *out) override {
        std::lock_guard g(lock);
        for (size_t i = 0; i < commands.size(); i++) {
            const DisplayCommand &c = commands[i];
            if (c.display != DISPLAY) { out->push_back(CommandError{(int) i, EX_BAD_DISPLAY}); continue; }
            for (const auto &l : c.layers) change(l);
            if (c.colorTransformMatrix) plain = identity(*c.colorTransformMatrix);
            if (c.clientTarget) { target.set(c.clientTarget->buffer); target_fence = take(c.clientTarget->buffer); }
            if (c.validateDisplay) validate(out);
            else if (c.presentOrValidateDisplay) {
                const bool same = validate(out), now = same && target_z < 0;
                out->push_back(PresentOrValidate{DISPLAY, now ? PresentOrValidate::Result::Presented : PresentOrValidate::Result::Validated});
                if (now) present(out);
            }
            if (c.acceptDisplayChanges) for (auto &[id, l] : layers) l.wanted = l.used;
            if (c.presentDisplay) present(out);
        }
        return ok();
    }

    ScopedAStatus createLayer(int64_t, int32_t, int64_t *out) override { std::lock_guard g(lock); layers.try_emplace(*out = next_layer++ | 1ll << 40); return ok(); }
    ScopedAStatus destroyLayer(int64_t, int64_t id) override { std::lock_guard g(lock); return layers.erase(id) ? ok() : error(EX_BAD_LAYER); }
    ScopedAStatus registerCallback(const Callback &c) override {
        { std::lock_guard g(vsync_lock); callback = c; }
        c->onHotplugEvent(DISPLAY, common::DisplayHotplugEvent::CONNECTED);
        return ok();
    }
    ScopedAStatus setVsyncEnabled(int64_t, bool enabled) override {
        { std::lock_guard g(vsync_lock); vsync = enabled; }
        vsync_cond.notify_all();
        return ok();
    }
    ScopedAStatus setPowerMode(int64_t, PowerMode m) override {
        if (m != PowerMode::ON && m != PowerMode::OFF) return error(EX_UNSUPPORTED);
        std::lock_guard g(lock); on = m == PowerMode::ON;
        return ok();
    }

    // One display, that is as it is.
    int dpi() { return screen.dpi ? screen.dpi : 460; }
    ScopedAStatus getDisplayConfigurations(int64_t, int32_t, std::vector<DisplayConfiguration> *out) override {
        DisplayConfiguration c;
        c.configId = 0; c.width = screen.width; c.height = screen.height; c.vsyncPeriod = screen.period; c.configGroup = 0;
        c.dpi = DisplayConfiguration::Dpi{(float) dpi(), (float) dpi()};
        out->push_back(std::move(c));
        return ok();
    }
    ScopedAStatus getDisplayAttribute(int64_t, int32_t, DisplayAttribute a, int32_t *out) override {
        switch (a) {
            case DisplayAttribute::WIDTH: *out = screen.width; return ok();
            case DisplayAttribute::HEIGHT: *out = screen.height; return ok();
            case DisplayAttribute::VSYNC_PERIOD: *out = screen.period; return ok();
            case DisplayAttribute::DPI_X: case DisplayAttribute::DPI_Y: *out = dpi() * 1000; return ok();
            case DisplayAttribute::CONFIG_GROUP: *out = 0; return ok();
            default: return error(EX_BAD_PARAMETER);
        }
    }
    ScopedAStatus getDisplayConfigs(int64_t, std::vector<int32_t> *out) override { *out = {0}; return ok(); }
    ScopedAStatus getActiveConfig(int64_t, int32_t *out) override { *out = 0; return ok(); }
    ScopedAStatus setActiveConfig(int64_t, int32_t c) override { return c ? error(EX_BAD_CONFIG) : ok(); }
    ScopedAStatus setActiveConfigWithConstraints(int64_t, int32_t c, const VsyncPeriodChangeConstraints &k, VsyncPeriodChangeTimeline *out) override {
        *out = {.newVsyncAppliedTimeNanos = k.desiredTimeNanos, .refreshRequired = false, .refreshTimeNanos = 0};
        return c ? error(EX_BAD_CONFIG) : ok();
    }
    ScopedAStatus getDisplayVsyncPeriod(int64_t, int32_t *out) override { *out = screen.period; return ok(); }
    ScopedAStatus getColorModes(int64_t, std::vector<ColorMode> *out) override { *out = {ColorMode::NATIVE}; return ok(); }
    ScopedAStatus setColorMode(int64_t, ColorMode m, RenderIntent) override { return m == ColorMode::NATIVE ? ok() : error(EX_UNSUPPORTED); }
    ScopedAStatus getRenderIntents(int64_t, ColorMode, std::vector<RenderIntent> *out) override { *out = {RenderIntent::COLORIMETRIC}; return ok(); }
    ScopedAStatus getDataspaceSaturationMatrix(Dataspace, std::vector<float> *out) override {
        out->assign(16, 0); for (int i = 0; i < 4; i++) (*out)[i * 5] = 1;
        return ok();
    }
    ScopedAStatus getDisplayCapabilities(int64_t, std::vector<DisplayCapability> *out) override { out->clear(); return ok(); }
    ScopedAStatus getDisplayConnectionType(int64_t, DisplayConnectionType *out) override { *out = DisplayConnectionType::INTERNAL; return ok(); }
    ScopedAStatus getDisplayName(int64_t, std::string *out) override { *out = "iPhone"; return ok(); }
    ScopedAStatus getDisplayPhysicalOrientation(int64_t, common::Transform *out) override { *out = common::Transform::NONE; return ok(); }
    ScopedAStatus getHdrCapabilities(int64_t, HdrCapabilities *out) override { out->types.clear(); out->maxLuminance = out->maxAverageLuminance = 500; out->minLuminance = 0; return ok(); }
    ScopedAStatus getMaxVirtualDisplayCount(int32_t *out) override { *out = 0; return ok(); }
    ScopedAStatus getPerFrameMetadataKeys(int64_t, std::vector<PerFrameMetadataKey> *) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus getSupportedContentTypes(int64_t, std::vector<ContentType> *out) override { out->clear(); return ok(); }
    ScopedAStatus setContentType(int64_t, ContentType t) override { return t == ContentType::NONE ? ok() : error(EX_UNSUPPORTED); }
    ScopedAStatus getDisplayDecorationSupport(int64_t, std::optional<common::DisplayDecorationSupport> *out) override { out->reset(); return ok(); }
    ScopedAStatus getOverlaySupport(OverlayProperties *) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus getHdrConversionCapabilities(std::vector<common::HdrConversionCapability> *out) override { out->clear(); return ok(); }
    ScopedAStatus getMaxLayerPictureProfiles(int64_t, int32_t *out) override { *out = 0; return ok(); }
    ScopedAStatus setClientTargetSlotCount(int64_t, int32_t) override { return ok(); }
    ScopedAStatus notifyExpectedPresent(int64_t, const ClockMonotonicTimestamp &, int32_t) override { return ok(); }

    ScopedAStatus createVirtualDisplay(int32_t, int32_t, PixelFormat, int32_t, VirtualDisplay *) override { return error(EX_NO_RESOURCES); }
    ScopedAStatus destroyVirtualDisplay(int64_t) override { return error(EX_BAD_DISPLAY); }
    ScopedAStatus getDisplayIdentificationData(int64_t, DisplayIdentification *) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus getDisplayedContentSample(int64_t, int64_t, int64_t, DisplayContentSample *) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus getDisplayedContentSamplingAttributes(int64_t, DisplayContentSamplingAttributes *) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus setDisplayedContentSamplingEnabled(int64_t, bool, FormatColorComponent, int64_t) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus getReadbackBufferAttributes(int64_t, ReadbackBufferAttributes *) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus getReadbackBufferFence(int64_t, ScopedFileDescriptor *) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus setReadbackBuffer(int64_t, const NativeHandle &, const ScopedFileDescriptor &) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus setBootDisplayConfig(int64_t, int32_t) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus clearBootDisplayConfig(int64_t) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus getPreferredBootDisplayConfig(int64_t, int32_t *) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus setAutoLowLatencyMode(int64_t, bool) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus setIdleTimerEnabled(int64_t, int32_t) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus setHdrConversionStrategy(const common::HdrConversionStrategy &, common::Hdr *) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus setRefreshRateChangedCallbackDebugEnabled(int64_t, bool) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus startHdcpNegotiation(int64_t, const aidl::android::hardware::drm::HdcpLevels &) override { return error(EX_UNSUPPORTED); }
    ScopedAStatus getLuts(int64_t, const std::vector<Buffer> &, std::vector<Luts> *) override { return error(EX_UNSUPPORTED); }

    // SurfaceFlinger's main thread waits for these calls.
    ndk::SpAIBinder createBinder() override {
        auto b = BnComposerClient::createBinder();
        AIBinder_setMinSchedulerPolicy(b.get(), SCHED_NORMAL, -10);
        return b;
    }

  public:
    Client() { gfx_call(GFX_SCREEN, (uint64_t) &screen, 0, 0, 0); vsync_thread = std::thread([this] { vsyncs(); }); }
    ~Client() {
        { std::lock_guard g(vsync_lock); gone = true; }
        vsync_cond.notify_all();
        if (vsync_thread.get_id() == std::this_thread::get_id()) vsync_thread.detach(); else vsync_thread.join();
    }
};

class Composer : public BnComposer {
    ScopedAStatus createClient(std::shared_ptr<IComposerClient> *out) override { *out = ndk::SharedRefBase::make<Client>(); return ok(); }
    ScopedAStatus getCapabilities(std::vector<Capability> *out) override { *out = {Capability::LAYER_LIFECYCLE_BATCH_COMMAND}; return ok(); }
};

void start_graphics() {
    serve<Allocator>();
    serve<Composer>();
}
