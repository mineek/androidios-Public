// What a buffer_handle_t is here: one descriptor, and the buffer's description,
// which never changes. runtime/android/graphics.h has the other side.
#ifndef GFX_HANDLE_H
#define GFX_HANDLE_H
#define GFX_GUEST
#include "../../runtime/android/graphics.h"
#include <cutils/native_handle.h>

struct gfx_handle {
    native_handle_t base;                  // numFds 1, numInts GFX_INTS
    int fd;
    int magic;
    int ints[sizeof(struct gfx_buffer) / 4];   // may lie on any multiple of 4
};
#define GFX_MAGIC 0x6c786766
#define GFX_INTS ((int) (1 + sizeof(struct gfx_buffer) / 4))
static inline const struct gfx_handle *gfx_handle_of(const native_handle_t *h) {
    const struct gfx_handle *g = (const struct gfx_handle *) h;
    return h && h->version == (int) sizeof(native_handle_t) && h->numFds == 1 && h->numInts == GFX_INTS && g->magic == GFX_MAGIC ? g : 0;
}

// Kept in the kernel, for all processes that have the buffer.
struct gfx_meta {
    int32_t dataspace, blend, has;         // has: 1 crop, 2 smpte2086, 4 cta861_3
    int32_t crop[4];
    float smpte2086[10], cta861_3[2];
    char name[128];
};

// Pixels from one row to the next.
static inline uint32_t gfx_pixel_stride(const struct gfx_buffer *b) {
    if (!b->linear) return b->width;
    switch (b->format) {
        case 0x3: return b->pitch[0] / 3;
        case 0x4: case 0x36: return b->pitch[0] / 2;                                        // RGB_565, P010
        case 0x16: return b->pitch[0] / 8;                                                  // RGBA_FP16
        case 0x11: case 0x21: case 0x23: case 0x38: case 0x32315659: return b->pitch[0];    // 8 bits, blobs
        default: return b->pitch[0] / 4;
    }
}

static inline int64_t gfx_call(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    register uint64_t x8 __asm__("x8") = GFX_SYSCALL, x0 __asm__("x0") = op, x1 __asm__("x1") = a, x2 __asm__("x2") = b, x3 __asm__("x3") = c, x4 __asm__("x4") = d;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : "memory", "cc");
    return (int64_t) x0;
}
#endif
