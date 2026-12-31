// Starts Android inside this process.
#ifndef BOOT_H
#define BOOT_H
#include <stdbool.h>

struct boot_config {
    const char *root;                      // directory with data/ and meta.db
    const char *packs;                     // directory with pack*.dylib
    const char *index;                     // native.idx
    const char *gpu;                       // libvulkan_kosmickrisp.dylib
    const char *socket_prefix;             // short host path for unix sockets
    bool reduced_resolution;
    unsigned refresh_hz;
    unsigned desktop_dpi;                  // 0: a phone
    void (*halted)(void);                  // Android was shut down
};
// Returns NULL or a description of what failed. The screen has to be known already.
const char *boot_android(const struct boot_config *config);
const char *boot_native_status(void);
#endif
