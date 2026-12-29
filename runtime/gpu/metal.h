// Metal, for the parts of Android's graphics that are not Vulkan: the memory of
// graphics buffers, sync points, and putting layers together on the screen.
#ifndef GPU_METAL_H
#define GPU_METAL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Formats of <android/hardware_buffer.h> and <system/graphics.h>
enum { FORMAT_RGBA_8888 = 1, FORMAT_RGBX_8888 = 2, FORMAT_RGB_888 = 3, FORMAT_RGB_565 = 4, FORMAT_BGRA_8888 = 5, FORMAT_YCRCB_420_SP = 0x11,
    FORMAT_RGBA_FP16 = 0x16, FORMAT_BLOB = 0x21, FORMAT_IMPLEMENTATION_DEFINED = 0x22, FORMAT_YCBCR_420_888 = 0x23, FORMAT_RGBA_1010102 = 0x2b,
    FORMAT_D16 = 0x30, FORMAT_D24 = 0x31, FORMAT_D24S8 = 0x32, FORMAT_D32F = 0x33, FORMAT_D32FS8 = 0x34, FORMAT_S8 = 0x35,
    FORMAT_YCBCR_P010 = 0x36, FORMAT_R8 = 0x38, FORMAT_YV12 = 0x32315659 };

// The memory of one graphics buffer. Its textures are made once, and everyone
// who draws or shows it uses them.
struct surface {
    uint32_t width, height, layers, format;
    bool linear;                           // laid out for the CPU too
    bool storage;                          // shaders write it
    unsigned planes;                       // that Metal can use
    uint32_t offset[3], stride[3];         // of linear ones; chroma may have pixels of 2 bytes
    size_t size;
    void *heap, *buffer, *texture[3];      // retained id<MTLHeap>, id<MTLBuffer>, id<MTLTexture>
    void *cpu;
};
bool surface_new(struct surface *s);       // from the first six fields
void surface_free(struct surface *s);

// A point is an MTLSharedEvent and the value it reaches.
void *event_new(void);
void *event_retain(void *event);
void event_release(void *event);
void event_signal(void *event, uint64_t value);
bool event_reached(void *event, uint64_t value);
uint64_t event_value(void *event);
void event_notify(void *event, uint64_t value, void (*f)(void *), void *arg);   // f on some thread, once

// --- the screen

enum { TRANSFORM_FLIP_H = 1, TRANSFORM_FLIP_V = 2, TRANSFORM_ROT_90 = 4 };      // in this order
enum { BLEND_NONE = 1, BLEND_PREMULTIPLIED = 2, BLEND_COVERAGE = 3 };
struct screen_layer {
    const struct surface *surface;         // or a color
    float color[4];
    float crop[4], frame[4];               // left, top, right, bottom: pixels of the buffer and of the screen
    float alpha;
    uint32_t transform, blend;
    void *wait; uint64_t wait_value;       // when the buffer is ready
    bool through;                          // transparent, down to what is behind the screen (android/web.h)
};
// Draws the layers, back to front. The event reaches done when the buffers are
// free again and the composed frame is ready for the host display.
void screen_draw(const struct screen_layer *layers, unsigned n, void *event, uint64_t done, bool timing);
void screen_attach(void *layer);           // CAMetalLayer to draw on; without one, nobody sees it
void screen_resize(unsigned width, unsigned height);
float screen_cover(float x, float y);      // how much of what is behind a pixel is covered, 0 to 1
bool screen_read(void *bgra, unsigned width, unsigned height);                  // the last picture, if there is no layer
#endif
