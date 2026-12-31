// What scudo wants besides its own sources.
extern "C" __attribute__((visibility("hidden"))) const char *__scudo_default_options() { return ""; }

// Android 17 bionic also calls the allocator's checked array resize.
#include <errno.h>
#include <stddef.h>
extern "C" void *scudo_realloc(void *, size_t);
extern "C" void *scudo_reallocarray(void *p, size_t count, size_t size) {
    size_t bytes;
    if (__builtin_mul_overflow(count, size, &bytes)) {
        errno = ENOMEM;
        return nullptr;
    }
    return scudo_realloc(p, bytes);
}
