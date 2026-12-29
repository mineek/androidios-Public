// Android's graphics buffers, sync files and screen, by a system call of their
// own. image/gfx is the other side; the structures are shared with it.
#ifndef ANDROID_GRAPHICS_H
#define ANDROID_GRAPHICS_H
#include <stdbool.h>
#include <stdint.h>

#define GFX_SYSCALL 0x4c5a                 // x0 one of these, x1.. its arguments; results are negative errors or
enum {
    GFX_ALLOC,                             // struct gfx_buffer *: a descriptor of a new buffer
    GFX_INFO,                              // fd, struct gfx_buffer *
    GFX_MAP,                               // fd: its address. Counted
    GFX_UNMAP,                             // fd
    GFX_META,                              // fd, void *, size, bool set: what processes tell each other about the buffer
    GFX_SCREEN,                            // struct gfx_screen *
    GFX_DRAW,                              // struct gfx_draw *
    GFX_VSYNC,                             // struct gfx_vsync *: waits for the next one
};
#define GFX_META_SIZE 512

struct gfx_buffer {
    uint32_t width, height, layers, format; // the first five are asked for
    uint64_t usage;                        // of android.hardware.graphics.common.BufferUsage
    uint32_t planes, linear;
    uint32_t offset[3], pitch[3];          // bytes; only of linear buffers
    uint64_t size, id;
};
#define GFX_USAGE_STORAGE (1ull << 28)     // a vendor's bit: shaders write to it

struct gfx_screen { uint32_t width, height, dpi, period; };    // period in ns
struct gfx_vsync { uint64_t when; uint32_t period, pad; };     // CLOCK_MONOTONIC

struct gfx_layer {
    int32_t buffer, fence;                 // descriptors or -1; without a buffer it is a color
    float color[4], crop[4], frame[4], alpha;
    uint32_t transform, blend;             // of android.hardware.graphics.common
};
struct gfx_draw {
    const struct gfx_layer *layers; uint32_t count;
    int32_t released, shown;               // results: sync files, when the buffers are free and when it is visible
};

#ifndef GFX_GUEST
#include <stdio.h>
struct mem;
struct surface;
uint64_t graphics_call(const uint64_t *regs);
const struct surface *graphics_surface(int fd);     // of a descriptor, and valid while that is open; NULL if it is no buffer
void graphics_process_gone(struct mem *mem);
int graphics_sync_export(void *event, uint64_t value);          // for the Vulkan driver
void *graphics_sync_import(int fd, uint64_t *value);
// The app's side
void graphics_screen(unsigned width, unsigned height, unsigned dpi, unsigned millihertz);
void graphics_print(FILE *out);             // fences that have not been reached
void graphics_vsync(uint64_t when);        // every refresh of the display; without any, a timer runs
#endif
#endif
