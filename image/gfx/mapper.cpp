// mapper.ios.so: gives processes their view of graphics buffers.
#include "handle.h"
#include <android/hardware/graphics/mapper/utils/IMapperMetadataTypes.h>
#include <android/hardware/graphics/mapper/utils/IMapperProvider.h>
#include <aidl/android/hardware/graphics/common/PlaneLayoutComponentType.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <atomic>

using namespace ::android::hardware::graphics::mapper;
using namespace ::aidl::android::hardware::graphics::common;

// An imported handle. The address is set by the first lock and kept.
struct Imported { gfx_handle h; std::atomic<void *> at; };

static gfx_buffer info(const gfx_handle *g) { gfx_buffer b; memcpy(&b, g->ints, sizeof b); return b; }
static gfx_meta get_meta(const gfx_handle *g) { gfx_meta m = {}; gfx_call(GFX_META, g->fd, (uint64_t) &m, sizeof m, 0); return m; }
static bool set_meta(const gfx_handle *g, const gfx_meta &m) { return gfx_call(GFX_META, g->fd, (uint64_t) &m, sizeof m, 1) == 0; }

static PlaneLayoutComponent part(PlaneLayoutComponentType type, int offset, int size) {
    return {{"android.hardware.graphics.common.PlaneLayoutComponentType", (int64_t) type}, offset, size};
}
static std::vector<PlaneLayout> planes(const gfx_buffer &b) {
    using T = PlaneLayoutComponentType;
    std::vector<PlaneLayout> r;
    if (!b.linear) return r;               // an arrangement only the GPU knows
    auto add = [&](int i, int bits, int sub, std::vector<PlaneLayoutComponent> parts, int extra = 0) {
        const int64_t h = (b.height + sub - 1) / sub;
        r.push_back({std::move(parts), (int64_t) b.offset[i] + extra, bits, (int64_t) b.pitch[i], (b.width + sub - 1) / sub, h, b.pitch[i] * h, sub, sub});
    };
    switch (b.format) {
        case (uint32_t) PixelFormat::RGBA_8888: case (uint32_t) PixelFormat::IMPLEMENTATION_DEFINED:
            add(0, 32, 1, {part(T::R, 0, 8), part(T::G, 8, 8), part(T::B, 16, 8), part(T::A, 24, 8)}); break;
        case (uint32_t) PixelFormat::RGBX_8888: add(0, 32, 1, {part(T::R, 0, 8), part(T::G, 8, 8), part(T::B, 16, 8)}); break;
        case (uint32_t) PixelFormat::BGRA_8888: add(0, 32, 1, {part(T::B, 0, 8), part(T::G, 8, 8), part(T::R, 16, 8), part(T::A, 24, 8)}); break;
        case (uint32_t) PixelFormat::RGB_888: add(0, 24, 1, {part(T::R, 0, 8), part(T::G, 8, 8), part(T::B, 16, 8)}); break;
        case (uint32_t) PixelFormat::RGB_565: add(0, 16, 1, {part(T::B, 0, 5), part(T::G, 5, 6), part(T::R, 11, 5)}); break;
        case (uint32_t) PixelFormat::RGBA_1010102: add(0, 32, 1, {part(T::R, 0, 10), part(T::G, 10, 10), part(T::B, 20, 10), part(T::A, 30, 2)}); break;
        case (uint32_t) PixelFormat::RGBA_FP16: add(0, 64, 1, {part(T::R, 0, 16), part(T::G, 16, 16), part(T::B, 32, 16), part(T::A, 48, 16)}); break;
        case (uint32_t) PixelFormat::R_8: add(0, 8, 1, {part(T::R, 0, 8)}); break;
        case (uint32_t) PixelFormat::YV12:
            add(0, 8, 1, {part(T::Y, 0, 8)}); add(1, 8, 2, {part(T::CR, 0, 8)}); add(2, 8, 2, {part(T::CB, 0, 8)}); break;
        case (uint32_t) PixelFormat::YCBCR_420_888:
            add(0, 8, 1, {part(T::Y, 0, 8)}); add(1, 16, 2, {part(T::CB, 0, 8), part(T::CR, 8, 8)}); break;
        case (uint32_t) PixelFormat::YCRCB_420_SP:
            add(0, 8, 1, {part(T::Y, 0, 8)}); add(1, 16, 2, {part(T::CR, 0, 8), part(T::CB, 8, 8)}); break;
        case (uint32_t) PixelFormat::YCBCR_P010:
            add(0, 16, 1, {part(T::Y, 6, 10)}); add(1, 32, 2, {part(T::CB, 6, 10), part(T::CR, 22, 10)}); break;
    }
    return r;
}
static uint32_t fourcc(uint32_t format) {
    auto c = [](const char *s) { return (uint32_t) s[0] | s[1] << 8 | s[2] << 16 | s[3] << 24; };
    switch (format) {
        case (uint32_t) PixelFormat::RGBA_8888: return c("AB24");
        case (uint32_t) PixelFormat::RGBX_8888: return c("XB24");
        case (uint32_t) PixelFormat::BGRA_8888: return c("AR24");
        case (uint32_t) PixelFormat::RGB_888: return c("BG24");
        case (uint32_t) PixelFormat::RGB_565: return c("RG16");
        case (uint32_t) PixelFormat::RGBA_1010102: return c("AB30");
        case (uint32_t) PixelFormat::RGBA_FP16: return c("AB4H");
        case (uint32_t) PixelFormat::YV12: return c("YV12");
        case (uint32_t) PixelFormat::YCBCR_420_888: return c("NV12");
        case (uint32_t) PixelFormat::YCRCB_420_SP: return c("NV21");
        case (uint32_t) PixelFormat::YCBCR_P010: return c("P010");
        case (uint32_t) PixelFormat::R_8: return c("R8  ");
    }
    return 0;
}

#define NEED(g, buffer) const gfx_handle *g = gfx_handle_of(buffer); if (!g) return AIMAPPER_ERROR_BAD_BUFFER

class Mapper final : public vendor::mapper::IMapperV5Impl {
  public:
    AIMapper_Error importBuffer(const native_handle_t *handle, buffer_handle_t *out) override {
        NEED(g, handle);
        Imported *i = new Imported{*g, nullptr};
        i->h.fd = fcntl(g->fd, F_DUPFD_CLOEXEC, 0);
        if (i->h.fd < 0) { delete i; return AIMAPPER_ERROR_NO_RESOURCES; }
        *out = &i->h.base;
        return AIMAPPER_ERROR_NONE;
    }
    AIMapper_Error freeBuffer(buffer_handle_t buffer) override {
        NEED(g, buffer);
        Imported *i = (Imported *) g;
        if (i->at.load()) gfx_call(GFX_UNMAP, g->fd, 0, 0, 0);
        close(g->fd);
        i->h.magic = 0;
        delete i;
        return AIMAPPER_ERROR_NONE;
    }
    AIMapper_Error getTransportSize(buffer_handle_t buffer, uint32_t *fds, uint32_t *ints) override {
        NEED(g, buffer);
        *fds = 1; *ints = GFX_INTS;
        return AIMAPPER_ERROR_NONE;
    }
    AIMapper_Error lock(buffer_handle_t buffer, uint64_t usage, ARect, int fence, void **out) override {
        const gfx_handle *g = gfx_handle_of(buffer);
        if (fence >= 0) {
            pollfd p = {fence, POLLIN, 0};
            while (poll(&p, 1, -1) < 0 && errno == EINTR) {}
            close(fence);
        }
        if (!g) return AIMAPPER_ERROR_BAD_BUFFER;
        if (!info(g).linear || !(usage & 0xff)) return AIMAPPER_ERROR_BAD_VALUE;
        Imported *i = (Imported *) g;
        void *at = i->at.load(std::memory_order_acquire);
        if (!at) {
            const int64_t r = gfx_call(GFX_MAP, g->fd, 0, 0, 0);
            if (r < 0) return AIMAPPER_ERROR_NO_RESOURCES;
            if (!i->at.compare_exchange_strong(at, (void *) r)) gfx_call(GFX_UNMAP, g->fd, 0, 0, 0);
            at = (void *) r;
        }
        *out = at;
        return AIMAPPER_ERROR_NONE;
    }
    // The CPU and the GPU see the same memory through caches that agree.
    AIMapper_Error unlock(buffer_handle_t buffer, int *fence) override { NEED(g, buffer); *fence = -1; return AIMAPPER_ERROR_NONE; }
    AIMapper_Error flushLockedBuffer(buffer_handle_t buffer) override { NEED(g, buffer); return AIMAPPER_ERROR_NONE; }
    AIMapper_Error rereadLockedBuffer(buffer_handle_t buffer) override { NEED(g, buffer); return AIMAPPER_ERROR_NONE; }

    int32_t getStandardMetadata(buffer_handle_t buffer, int64_t type, void *to, size_t size) override {
        const gfx_handle *g = gfx_handle_of(buffer);
        if (!g) return -AIMAPPER_ERROR_BAD_BUFFER;
        const gfx_buffer b = info(g);
        return provideStandardMetadata((StandardMetadataType) type, to, size, [&]<StandardMetadataType T>(auto &&give) -> int32_t {
            using M = StandardMetadataType;
            if constexpr (T == M::BUFFER_ID) return give(b.id);
            if constexpr (T == M::NAME) return give(get_meta(g).name);
            if constexpr (T == M::WIDTH) return give(b.width);
            if constexpr (T == M::HEIGHT) return give(b.height);
            if constexpr (T == M::LAYER_COUNT) return give(b.layers);
            if constexpr (T == M::PIXEL_FORMAT_REQUESTED) return give((PixelFormat) b.format);
            if constexpr (T == M::PIXEL_FORMAT_FOURCC) return give(fourcc(b.format));
            if constexpr (T == M::PIXEL_FORMAT_MODIFIER) return give(b.linear ? 0 : 0x00ffffffffffffffull);
            if constexpr (T == M::USAGE) return give((BufferUsage) b.usage);
            if constexpr (T == M::ALLOCATION_SIZE) return give(b.size);
            if constexpr (T == M::PROTECTED_CONTENT) return give(0);
            if constexpr (T == M::COMPRESSION) return give({"android.hardware.graphics.common.Compression", 0});
            if constexpr (T == M::INTERLACED) return give({"android.hardware.graphics.common.Interlaced", 0});
            if constexpr (T == M::CHROMA_SITING) return give({"android.hardware.graphics.common.ChromaSiting", 0});
            if constexpr (T == M::PLANE_LAYOUTS) return give(planes(b));
            if constexpr (T == M::STRIDE) return give(gfx_pixel_stride(&b));
            if constexpr (T == M::CROP) {
                const gfx_meta m = get_meta(g);
                const Rect whole = {0, 0, (int) b.width, (int) b.height}, crop = {m.crop[0], m.crop[1], m.crop[2], m.crop[3]};
                return give(std::vector<Rect>(b.planes ? b.planes : 1, m.has & 1 ? crop : whole));
            }
            if constexpr (T == M::DATASPACE) return give((Dataspace) get_meta(g).dataspace);
            if constexpr (T == M::BLEND_MODE) return give((BlendMode) get_meta(g).blend);
            if constexpr (T == M::SMPTE2086) {
                const gfx_meta m = get_meta(g); const float *f = m.smpte2086;
                if (!(m.has & 2)) return give(std::nullopt);
                return give(Smpte2086{{f[0], f[1]}, {f[2], f[3]}, {f[4], f[5]}, {f[6], f[7]}, f[8], f[9]});
            }
            if constexpr (T == M::CTA861_3) {
                const gfx_meta m = get_meta(g);
                if (!(m.has & 4)) return give(std::nullopt);
                return give(Cta861_3{m.cta861_3[0], m.cta861_3[1]});
            }
            return -AIMAPPER_ERROR_UNSUPPORTED;
        });
    }
    AIMapper_Error setStandardMetadata(buffer_handle_t buffer, int64_t type, const void *data, size_t size) override {
        NEED(g, buffer);
        return applyStandardMetadata((StandardMetadataType) type, data, size, [&]<StandardMetadataType T>(auto &&v) -> AIMapper_Error {
            using M = StandardMetadataType;
            gfx_meta m = get_meta(g);
            if constexpr (T == M::DATASPACE) m.dataspace = (int32_t) v;
            else if constexpr (T == M::BLEND_MODE) m.blend = (int32_t) v;
            else if constexpr (T == M::CROP) {
                if (v.empty()) return AIMAPPER_ERROR_BAD_VALUE;
                m.has |= 1; m.crop[0] = v[0].left; m.crop[1] = v[0].top; m.crop[2] = v[0].right; m.crop[3] = v[0].bottom;
            } else if constexpr (T == M::SMPTE2086) {
                m.has = v ? m.has | 2 : m.has & ~2;
                if (v) {
                    const float f[10] = {v->primaryRed.x, v->primaryRed.y, v->primaryGreen.x, v->primaryGreen.y, v->primaryBlue.x, v->primaryBlue.y,
                        v->whitePoint.x, v->whitePoint.y, v->maxLuminance, v->minLuminance};
                    memcpy(m.smpte2086, f, sizeof f);
                }
            } else if constexpr (T == M::CTA861_3) {
                m.has = v ? m.has | 4 : m.has & ~4;
                if (v) { m.cta861_3[0] = v->maxContentLightLevel; m.cta861_3[1] = v->maxFrameAverageLightLevel; }
            } else return AIMAPPER_ERROR_UNSUPPORTED;
            return set_meta(g, m) ? AIMAPPER_ERROR_NONE : AIMAPPER_ERROR_BAD_BUFFER;
        });
    }
    static bool standard(const char *name) { return name && !strcmp(name, "android.hardware.graphics.common.StandardMetadataType"); }
    int32_t getMetadata(buffer_handle_t buffer, AIMapper_MetadataType type, void *to, size_t size) override {
        return standard(type.name) ? getStandardMetadata(buffer, type.value, to, size) : -AIMAPPER_ERROR_UNSUPPORTED;
    }
    AIMapper_Error setMetadata(buffer_handle_t buffer, AIMapper_MetadataType type, const void *data, size_t size) override {
        return standard(type.name) ? setStandardMetadata(buffer, type.value, data, size) : AIMAPPER_ERROR_UNSUPPORTED;
    }
    AIMapper_Error listSupportedMetadataTypes(const AIMapper_MetadataTypeDescription **list, size_t *n) override {
        using M = StandardMetadataType;
        static constexpr M get[] = {M::BUFFER_ID, M::NAME, M::WIDTH, M::HEIGHT, M::LAYER_COUNT, M::PIXEL_FORMAT_REQUESTED, M::PIXEL_FORMAT_FOURCC,
            M::PIXEL_FORMAT_MODIFIER, M::USAGE, M::ALLOCATION_SIZE, M::PROTECTED_CONTENT, M::COMPRESSION, M::INTERLACED, M::CHROMA_SITING, M::PLANE_LAYOUTS, M::STRIDE,
            M::CROP, M::DATASPACE, M::BLEND_MODE, M::SMPTE2086, M::CTA861_3};
        constexpr size_t count = sizeof get / sizeof *get, writable = 5;      // the last ones
        static AIMapper_MetadataTypeDescription all[count];
        static std::once_flag once;
        std::call_once(once, [] {
            for (size_t i = 0; i < count; i++)
                all[i] = {{"android.hardware.graphics.common.StandardMetadataType", (int64_t) get[i]}, nullptr, true, i >= count - writable, {}};
        });
        *list = all; *n = count;
        return AIMAPPER_ERROR_NONE;
    }
    AIMapper_Error dumpBuffer(buffer_handle_t buffer, AIMapper_DumpBufferCallback, void *) override { NEED(g, buffer); return AIMAPPER_ERROR_NONE; }
    AIMapper_Error dumpAllBuffers(AIMapper_BeginDumpBufferCallback, AIMapper_DumpBufferCallback, void *) override { return AIMAPPER_ERROR_NONE; }
    AIMapper_Error getReservedRegion(buffer_handle_t buffer, void **region, uint64_t *size) override {
        NEED(g, buffer);
        *region = nullptr; *size = 0;
        return AIMAPPER_ERROR_NONE;
    }
};

extern "C" __attribute__((visibility("default"))) uint32_t ANDROID_HAL_MAPPER_VERSION;
uint32_t ANDROID_HAL_MAPPER_VERSION = AIMAPPER_VERSION_5;
extern "C" __attribute__((visibility("default"))) AIMapper_Error AIMapper_loadIMapper(AIMapper **out) {
    static vendor::mapper::IMapperProvider<Mapper> provider;
    return provider.load(out);
}
