#ifndef GUEST_MEMORY_H
#define GUEST_MEMORY_H
#include <stdint.h>
#include <stdbool.h>

// One iOS app pays for Android, its graphics and the runtime together.
// On smaller devices leave a quarter for the latter two and limit the
// size of thread pools that Android creates in every process.
static inline bool small_device(uint64_t limit) {
    // Footprint and remaining bytes are sampled separately at startup.
    return limit && (limit >> 20) <= 4096;
}

static inline unsigned android_memory_mb(uint64_t limit) {
    if (small_device(limit)) return (unsigned) (limit * 3 >> 22);
    uint64_t gb = (limit + (512ull << 20)) >> 30;
    return (unsigned) (gb < 3 ? 3 : gb > 8 ? 8 : gb) * 1024;
}

// Android threads are host pthreads. Leave room under the observed 1024
// thread limit for WebKit, Metal, dispatch and other iOS frameworks.
#define IOS_GUEST_THREADS 952
// Limit the size of pools Android creates per process. Even a phone with
// ample RAM has the same pthread ceiling. All real cores remain available.
static inline unsigned android_cpu_limit(uint64_t memory, unsigned threads) {
    return small_device(memory) || threads <= IOS_GUEST_THREADS ? 2 : 8;
}

// Keep slots for system_server to handle exits and service requests.
static inline unsigned system_thread_reserve(unsigned uid) {
    return uid >= 10000 ? 16 : 0;
}

// Give the pressure monitor one tick near the ceiling. Only wait longer
// if the next clone would actually fail while another app is exiting.
static inline bool wait_for_thread_slot(unsigned uid, unsigned live, unsigned limit, unsigned waited_ms) {
    unsigned reserve = system_thread_reserve(uid);
    if (live + reserve >= limit) return waited_ms < (reserve ? 1500 : 250);
    return live + (reserve ? 48 : 8) >= limit && waited_ms < 50;
}

// Reclaim cached apps first. Never choose visible apps, the keyboard
// or other services at PERCEPTIBLE_APP_ADJ (200) or more important.
enum { CACHED_ADJ = 900, SERVICE_ADJ = 500, ABOVE_PERCEPTIBLE_ADJ = 201 };
static inline int pressure_min_adj(uint64_t remaining, unsigned threads) {
    if (remaining < (384ull << 20) || threads >= 860) return ABOVE_PERCEPTIBLE_ADJ;
    if (remaining < (640ull << 20) || threads >= 800) return SERVICE_ADJ;
    if (remaining < (1024ull << 20) || threads >= 720) return CACHED_ADJ;
    return 0;
}

// Keep half of the app limit for the interpreter, graphics and native UI.
static inline uint64_t guest_memory_total(uint64_t physical, uint64_t process_limit) {
    uint64_t limit = process_limit && process_limit < physical ? process_limit : physical;
    return (limit / 2) & ~UINT64_C(4095);
}
#endif
