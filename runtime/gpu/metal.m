#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include "gpu/metal.h"

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLRenderPipelineState> pipelines[4], video;
static id<MTLSamplerState> nearest, smooth;
static MTLSharedEventListener *listener;

static void start(void) {
    device = MTLCreateSystemDefaultDevice();        // the same that the Vulkan driver gets
    queue = [device newCommandQueue];
    listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:
        dispatch_queue_create("events", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INTERACTIVE, 0))];
}
static void ready(void) { static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, start); }

// ---- buffers -----------------------------------------------------------------

#define OPTIONS (MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked)     // the driver's, whose memory this becomes

static MTLPixelFormat pixels(uint32_t format, unsigned *bytes) {
    switch (format) {
        case FORMAT_RGBA_8888: case FORMAT_RGBX_8888: case FORMAT_IMPLEMENTATION_DEFINED: *bytes = 4; return MTLPixelFormatRGBA8Unorm;
        case FORMAT_BGRA_8888: *bytes = 4; return MTLPixelFormatBGRA8Unorm;
        case FORMAT_RGB_565: *bytes = 2; return MTLPixelFormatB5G6R5Unorm;
        case FORMAT_RGBA_FP16: *bytes = 8; return MTLPixelFormatRGBA16Float;
        case FORMAT_RGBA_1010102: *bytes = 4; return MTLPixelFormatRGB10A2Unorm;
        case FORMAT_R8: *bytes = 1; return MTLPixelFormatR8Unorm;
        case FORMAT_D16: *bytes = 2; return MTLPixelFormatDepth16Unorm;
        case FORMAT_D24: case FORMAT_D32F: *bytes = 4; return MTLPixelFormatDepth32Float;
        case FORMAT_D24S8: case FORMAT_D32FS8: *bytes = 8; return MTLPixelFormatDepth32Float_Stencil8;
        case FORMAT_S8: *bytes = 1; return MTLPixelFormatStencil8;
        case FORMAT_RGB_888: *bytes = 3; return MTLPixelFormatInvalid;
        default: *bytes = 1; return MTLPixelFormatInvalid;
    }
}

static uint32_t up(uint32_t v, uint32_t to) { return (v + to - 1) & ~(to - 1); }

bool surface_new(struct surface *s) {
    ready();
    @autoreleasepool {
        struct { MTLPixelFormat format; uint32_t width, height; } plane[3] = {{0}};
        const uint32_t w = s->width, h = s->height, cw = (w + 1) / 2, ch = (h + 1) / 2;
        if (!w || !h || w > 1u << 30 || (s->format != FORMAT_BLOB && (w > 16384 || h > 16384))) return false;
        if (!s->layers) s->layers = 1;
        s->planes = 0; s->size = 0;
        switch (s->format) {
            case FORMAT_BLOB: s->linear = true; s->stride[0] = w; s->size = w; break;
            case FORMAT_YV12:                   // Y, V, U
                s->linear = true;
                plane[0].format = plane[1].format = plane[2].format = MTLPixelFormatR8Unorm;
                s->stride[0] = up(w, 64); s->stride[1] = s->stride[2] = up(s->stride[0] / 2, 16);
                s->offset[1] = s->stride[0] * h; s->offset[2] = s->offset[1] + s->stride[1] * ch;
                s->size = s->offset[2] + s->stride[2] * ch; s->planes = 3;
                break;
            case FORMAT_YCBCR_420_888: case FORMAT_YCRCB_420_SP: case FORMAT_YCBCR_P010: {
                const unsigned b = s->format == FORMAT_YCBCR_P010 ? 2 : 1;
                s->linear = true;
                plane[0].format = b == 2 ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm;
                plane[1].format = b == 2 ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm;
                s->stride[0] = s->stride[1] = up(up(w, 2) * b, 64);
                s->offset[1] = s->stride[0] * h; s->size = s->offset[1] + s->stride[1] * ch; s->planes = 2;
                break;
            }
            default: {
                unsigned bytes;
                plane[0].format = pixels(s->format, &bytes);
                if (!plane[0].format) s->linear = true;
                else if (s->format >= FORMAT_D16 && s->format <= FORMAT_S8) s->linear = false;
                if (s->layers > 1) s->linear = false;
                s->stride[0] = up(w * bytes, 64);
                if (bytes == 3) s->stride[0] = up(w, 64) * 3;
                if (s->linear) s->size = (size_t) s->stride[0] * h;
                s->planes = plane[0].format != MTLPixelFormatInvalid;
            }
        }
        MTLTextureDescriptor *d[3] = {nil};
        for (unsigned i = 0; i < s->planes; i++) {
            d[i] = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:plane[i].format width:i ? cw : w height:i ? ch : h mipmapped:NO];
            if (s->layers > 1) { d[i].textureType = MTLTextureType2DArray; d[i].arrayLength = s->layers; }
            d[i].usage = MTLTextureUsageShaderRead | (s->planes == 1 ? MTLTextureUsageRenderTarget : 0) | (s->storage ? MTLTextureUsageShaderWrite : 0);
            d[i].resourceOptions = OPTIONS;
            if (!s->linear) s->size = [device heapTextureSizeAndAlignWithDescriptor:d[i]].size;
        }
        MTLHeapDescriptor *hd = [[MTLHeapDescriptor new] autorelease];
        hd.type = MTLHeapTypePlacement; hd.resourceOptions = OPTIONS;
        hd.size = [device heapBufferSizeAndAlignWithLength:s->size + 64 options:OPTIONS].size;      // decoders read a little past the end
        hd.size = (hd.size + 0x3fff) & ~0x3ffful;
        id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
        id<MTLBuffer> buffer = [heap newBufferWithLength:hd.size options:OPTIONS offset:0];
        s->heap = heap; s->buffer = buffer; s->size = hd.size;
        s->cpu = buffer.contents;
        bool ok = heap && buffer;
        for (unsigned i = 0; ok && i < s->planes; i++) {
            s->texture[i] = s->linear ? [buffer newTextureWithDescriptor:d[i] offset:s->offset[i] bytesPerRow:s->stride[i]]
                : [heap newTextureWithDescriptor:d[i] offset:0];
            ok = s->texture[i] != nil;
        }
        if (!ok) surface_free(s);
        return ok;
    }
}

void surface_free(struct surface *s) {
    @autoreleasepool {
        for (unsigned i = 0; i < 3; i++) [(id) s->texture[i] release];
        [(id) s->buffer release]; [(id) s->heap release];
        s->heap = s->buffer = s->cpu = s->texture[0] = s->texture[1] = s->texture[2] = NULL;
    }
}

// ---- events ------------------------------------------------------------------

void *event_new(void) { ready(); return [device newSharedEvent]; }
void *event_retain(void *event) { return [(id) event retain]; }
void event_release(void *event) { [(id) event release]; }
void event_signal(void *event, uint64_t value) {
    id<MTLSharedEvent> e = event;
    if (e.signaledValue < value) e.signaledValue = value;
}
uint64_t event_value(void *event) { return ((id<MTLSharedEvent>) event).signaledValue; }
bool event_reached(void *event, uint64_t value) { return ((id<MTLSharedEvent>) event).signaledValue >= value; }
void event_notify(void *event, uint64_t value, void (*f)(void *), void *arg) {
    ready();
    @autoreleasepool { [(id<MTLSharedEvent>) event notifyListener:listener atValue:value block:^(id<MTLSharedEvent> e, uint64_t v) { f(arg); }]; }
}

// ---- the screen ----------------------------------------------------------------

static NSString *const source = @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Layer { float4 frame, crop, color; float2 screen; float alpha; uint transform, flags; };\n"
    "struct V { float4 at [[position]]; float2 uv; };\n"
    "vertex V v(uint i [[vertex_id]], constant Layer &l [[buffer(0)]]) {\n"
    "    float2 p = float2(i & 1, i >> 1), t = p; V o;\n"
    "    if (l.transform & 4) t = float2(t.y, 1 - t.x);\n"
    "    if (l.transform & 1) t.x = 1 - t.x;\n"
    "    if (l.transform & 2) t.y = 1 - t.y;\n"
    "    float2 q = mix(l.frame.xy, l.frame.zw, p) / l.screen;\n"
    "    o.at = float4(q.x * 2 - 1, 1 - q.y * 2, 0, 1); o.uv = mix(l.crop.xy, l.crop.zw, t);\n"
    "    return o;\n"
    "}\n"
    "fragment half4 f(V i [[stage_in]], constant Layer &l [[buffer(0)]], texture2d<half> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
    "    half4 c = l.flags & 1 ? half4(l.color) : t.sample(s, i.uv);\n"
    "    if (l.flags & 2) c.a = 1;\n"
    "    half a = l.alpha;\n"
    "    return l.flags & 4 ? half4(c.rgb, c.a * a) : c * a;\n"
    "}\n"
    "fragment half4 yuv(V i [[stage_in]], constant Layer &l [[buffer(0)]], texture2d<half> y [[texture(0)]], texture2d<half> a [[texture(1)]],\n"
    "        texture2d<half> b [[texture(2)]], sampler s [[sampler(0)]]) {\n"
    "    half2 c = l.flags & 8 ? half2(b.sample(s, i.uv).r, a.sample(s, i.uv).r) : a.sample(s, i.uv).rg;\n"
    "    if (l.flags & 16) c = c.gr;\n"
    "    half g = 1.1644h * (y.sample(s, i.uv).r - 0.0627h); c -= 0.502h;\n"
    "    half3 r = half3(g + 1.7927h * c.y, g - 0.2132h * c.x - 0.5329h * c.y, g + 2.1124h * c.x);\n"      // BT.709, narrow
    "    return half4(saturate(r), 1) * half(l.alpha);\n"
    "}\n";
struct uniforms { float frame[4], crop[4], color[4], screen[2], alpha; uint32_t transform, flags, pad[3]; };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static CAMetalLayer *target;
static unsigned width, height;
static id<MTLTexture> offscreen, cover;     // cover: the same picture, but small, for the CPU
static bool through;
#define COVER 8                            // pixels to one of cover
static id<MTLCommandBuffer> last;

static void make_pipelines(void) {
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
    if (!lib) { NSLog(@"screen: %@", error); return; }
    MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor new] autorelease];
    d.vertexFunction = [[lib newFunctionWithName:@"v"] autorelease];
    d.fragmentFunction = [[lib newFunctionWithName:@"f"] autorelease];
    MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[0];
    c.pixelFormat = MTLPixelFormatBGRA8Unorm;
    pipelines[0] = pipelines[BLEND_NONE] = [device newRenderPipelineStateWithDescriptor:d error:&error];
    c.blendingEnabled = YES;
    c.sourceAlphaBlendFactor = MTLBlendFactorOne;
    c.destinationRGBBlendFactor = c.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    c.sourceRGBBlendFactor = MTLBlendFactorOne;
    pipelines[BLEND_PREMULTIPLIED] = [device newRenderPipelineStateWithDescriptor:d error:&error];
    d.fragmentFunction = [[lib newFunctionWithName:@"yuv"] autorelease];
    video = [device newRenderPipelineStateWithDescriptor:d error:&error];
    d.fragmentFunction = [[lib newFunctionWithName:@"f"] autorelease];
    c.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    pipelines[BLEND_COVERAGE] = [device newRenderPipelineStateWithDescriptor:d error:&error];
    if (error) NSLog(@"screen: %@", error);
    MTLSamplerDescriptor *s = [[MTLSamplerDescriptor new] autorelease];
    nearest = [device newSamplerStateWithDescriptor:s];
    s.minFilter = s.magFilter = MTLSamplerMinMagFilterLinear;
    smooth = [device newSamplerStateWithDescriptor:s];
}

void screen_attach(void *layer) {
    ready();
    pthread_mutex_lock(&lock);
    CAMetalLayer *l = layer;
    [target release]; target = [l retain];
    l.device = device; l.pixelFormat = MTLPixelFormatBGRA8Unorm; l.framebufferOnly = YES; l.maximumDrawableCount = 3; l.opaque = YES;
    if (width) l.drawableSize = CGSizeMake(width, height);
    pthread_mutex_unlock(&lock);
}
void screen_resize(unsigned w, unsigned h) {
    pthread_mutex_lock(&lock);
    if (w != width || h != height) {
        width = w; height = h;
        [offscreen release]; offscreen = nil;
        [cover release]; cover = nil;
        target.drawableSize = CGSizeMake(w, h);
    }
    pthread_mutex_unlock(&lock);
}

static void encode(id<MTLRenderCommandEncoder> e, const struct screen_layer *l) {
    const struct surface *s = l->surface;
    struct uniforms u = {.alpha = l->alpha, .transform = l->transform, .screen = {width, height}};
    memcpy(u.frame, l->frame, sizeof u.frame); memcpy(u.color, l->color, sizeof u.color);
    if (l->frame[2] <= l->frame[0] || l->frame[3] <= l->frame[1]) return;
    unsigned blend = l->blend >= BLEND_NONE && l->blend <= BLEND_COVERAGE ? l->blend : BLEND_NONE;
    if (l->through) { u.flags = 1; memset(u.color, 0, sizeof u.color); u.alpha = 1; s = NULL; blend = BLEND_COVERAGE + 1; }
    else if (!s) u.flags = 1;
    else {
        if (!s->planes) return;
        for (unsigned i = 0; i < 4; i++) u.crop[i] = l->crop[i] / (i & 1 ? s->height : s->width);
        const float w = l->crop[2] - l->crop[0], h = l->crop[3] - l->crop[1], x = l->frame[2] - l->frame[0], y = l->frame[3] - l->frame[1];
        const bool turned = l->transform & TRANSFORM_ROT_90;
        [e setFragmentSamplerState:(turned ? w == y && h == x : w == x && h == y) ? nearest : smooth atIndex:0];
        for (unsigned i = 0; i < s->planes; i++) [e setFragmentTexture:s->texture[i] atIndex:i];
        if (s->format == FORMAT_RGBX_8888 || s->format == FORMAT_RGB_565) u.flags |= 2;
        if (s->planes == 3) u.flags |= 8;
        if (s->format == FORMAT_YCRCB_420_SP) u.flags |= 16;
    }
    if (blend > BLEND_COVERAGE) blend = BLEND_NONE;       // transparency replaces what is below
    else if (blend == BLEND_NONE) { u.flags |= 2; if (l->alpha < 1) blend = BLEND_PREMULTIPLIED; }
    else if (u.flags & 2 && l->alpha >= 1) blend = BLEND_NONE;
    if (blend == BLEND_COVERAGE) u.flags |= 4;
    [e setRenderPipelineState:s && s->planes > 1 ? video : pipelines[blend]];
    [e setVertexBytes:&u length:sizeof u atIndex:0];
    [e setFragmentBytes:&u length:sizeof u atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}

static void pass(id<MTLCommandBuffer> b, id<MTLTexture> to, const struct screen_layer *layers, unsigned n) {
    // Skip work below the frontmost full-screen opaque buffer. All acquire
    // fences still participate in screen_draw, even for hidden layers.
    unsigned first = 0;
    for (unsigned i = n; i-- > 1;) {
        const struct screen_layer *l = &layers[i];
        const struct surface *s = l->surface;
        if (l->through || !s || s->planes != 1 || l->alpha != 1) continue;
        if (l->blend != BLEND_NONE && s->format != FORMAT_RGBX_8888 && s->format != FORMAT_RGB_565) continue;
        if (l->frame[0] <= 0 && l->frame[1] <= 0 && l->frame[2] >= width && l->frame[3] >= height) {
            first = i;
            break;
        }
    }
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = to;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    p.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    id<MTLRenderCommandEncoder> e = [b renderCommandEncoderWithDescriptor:p];
    for (unsigned i = first; i < n; i++) encode(e, &layers[i]);
    [e endEncoding];
}
// With lock held. Only a layer that is not opaque shows what is behind it, which costs more.
static void see_through(id<MTLCommandBuffer> b, const struct screen_layer *layers, unsigned n) {
    bool now = false;
    for (unsigned i = 0; i < n; i++) now |= layers[i].through;
    if (now != through) {
        CAMetalLayer *l = [target retain];
        through = now;
        dispatch_async(dispatch_get_main_queue(), ^{ l.opaque = !now; [l release]; });
    }
    if (!now || !width) return;
    if (!cover) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:(width + COVER - 1) / COVER height:(height + COVER - 1) / COVER mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget; d.storageMode = MTLStorageModeShared;
        cover = [device newTextureWithDescriptor:d];
    }
    pass(b, cover, layers, n);
}
float screen_cover(float x, float y) {
    uint8_t bgra[4] = {0, 0, 0, 255};
    pthread_mutex_lock(&lock);
    if (through && cover && x >= 0 && y >= 0 && x < width && y < height)
        [cover getBytes:bgra bytesPerRow:4 fromRegion:MTLRegionMake2D((NSUInteger) x / COVER, (NSUInteger) y / COVER, 1, 1) mipmapLevel:0];
    pthread_mutex_unlock(&lock);
    return bgra[3] / 255.f;
}

void screen_draw(const struct screen_layer *layers, unsigned n, void *event, uint64_t done, bool timing) {
    ready();
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, make_pipelines);
    pthread_mutex_lock(&lock);
    @autoreleasepool {
        id<CAMetalDrawable> drawable = [target nextDrawable];
        if (!target && !offscreen && width) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:width height:height mipmapped:NO];
            d.usage = MTLTextureUsageRenderTarget; d.storageMode = MTLStorageModeShared;
            offscreen = [device newTextureWithDescriptor:d];
        }
        id<MTLTexture> to = target ? drawable.texture : offscreen;
        id<MTLCommandBuffer> b = [queue commandBuffer];
        for (unsigned i = 0; i < n; i++)
            if (layers[i].wait && !event_reached(layers[i].wait, layers[i].wait_value)) [b encodeWaitForEvent:layers[i].wait value:layers[i].wait_value];
        if (to) pass(b, to, layers, n);
        see_through(b, layers, n);
        if (event) [b encodeSignalEvent:event value:done];
        id<MTLSharedEvent> own = [(id) event retain];
        if (drawable) {
            // Presentation callbacks can arrive a refresh after composition.
            // Observe them only for diagnostics, outside the guest's frame loop.
            if (timing) [drawable addPresentedHandler:^(id<MTLDrawable> d) {
                dprintf(666, "PRESENT: %llu us, frame %llu\n",
                    (unsigned long long)(d.presentedTime * 1e6), (unsigned long long)done);
            }];
            [b presentDrawable:drawable];
        }
        // A command buffer that fails signals nothing, and everyone would wait forever.
        [b addCompletedHandler:^(id<MTLCommandBuffer> c) { if (c.error) NSLog(@"screen: %@", c.error); event_signal(own, done); [own release]; }];
        [b commit];
        [last release]; last = [b retain];
    }
    pthread_mutex_unlock(&lock);
}

bool screen_read(void *bgra, unsigned w, unsigned h) {
    pthread_mutex_lock(&lock);
    bool ok = offscreen && w == width && h == height;
    if (ok) {
        [last waitUntilCompleted];
        [offscreen getBytes:bgra bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    }
    pthread_mutex_unlock(&lock);
    return ok;
}
