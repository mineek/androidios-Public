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

// Leave 72 of the observed 1024 pthreads for iOS. Start slowing down
// ordinary app launches well before this hard limit.
#define IOS_GUEST_THREADS 952
#define IOS_THREAD_PRESSURE 880
// Limit the size of pools Android creates per process. Even a phone with
// ample RAM has the same pthread ceiling. All real cores remain available.
static inline unsigned android_cpu_limit(uint64_t memory, unsigned threads) {
    return small_device(memory) || threads <= IOS_GUEST_THREADS ? 2 : 8;
}

// Keep slots for system_server to handle exits and service requests.
// One UI runs dozens of its apps with the uid of the system, so go by the
// priority too: only system_server (-900) and daemons (-1000) are ahead. An app
// that just started still has the -1000 of the zygote, which is root.
enum { SYSTEM_ADJ = -900 };
static inline unsigned thread_class(unsigned uid, int adj, bool java) {
    return uid < 10000 && (adj > SYSTEM_ADJ || (java && uid && adj < SYSTEM_ADJ)) ? 10000 : uid;
}
// Threads that rested come back at once and beyond any limit, dozens at a time.
static inline unsigned system_thread_reserve(unsigned uid) {
    return uid >= 10000 ? 64 : 0;
}
// How many there may be for another one to start. All of Android ends with
// system_server or servicemanager: these may take some of what is left for iOS.
static inline unsigned thread_cap(unsigned uid, unsigned limit) {
    const unsigned reserve = system_thread_reserve(uid);
    return reserve ? limit - reserve : limit == IOS_GUEST_THREADS ? limit + 32 : limit;
}

// Before the zygote starts another app. Android starts dozens at once after
// boot, each with 15 threads or more: let the ones that are ended go first.
static inline bool wait_to_launch(unsigned live, unsigned limit, unsigned waited_ms) {
    return limit == IOS_GUEST_THREADS && live >= IOS_THREAD_PRESSURE - 40 && waited_ms < 3000;
}

// Give the pressure monitor one tick near the ceiling. Only wait longer
// if the next clone would actually fail while another app is exiting.
static inline bool wait_for_thread_slot(unsigned uid, unsigned live, unsigned limit, unsigned waited_ms) {
    unsigned reserve = system_thread_reserve(uid);
    if (live >= thread_cap(uid, limit)) return waited_ms < 3000;
    // Let cached processes exit before borrowing the last 56 app slots.
    // Blocking here indefinitely stalls the services that free those slots.
    if (limit == IOS_GUEST_THREADS && reserve) {
        if (live >= IOS_THREAD_PRESSURE) return waited_ms < 200;
        if (live >= IOS_THREAD_PRESSURE - 32) return waited_ms < 50;
    }
    return live + (reserve ? 48 : 8) >= limit && waited_ms < 50;
}

// Reclaim cached apps first. Never choose visible apps, the keyboard
// or other services at PERCEPTIBLE_APP_ADJ (200) or more important.
enum { CACHED_ADJ = 900, SERVICE_ADJ = 500, ABOVE_PERCEPTIBLE_ADJ = 201 };
static inline int pressure_min_adj(uint64_t remaining, unsigned threads) {
    if (remaining < (512ull << 20) || threads >= 824) return ABOVE_PERCEPTIBLE_ADJ;
    if (remaining < (768ull << 20) || threads >= 768) return SERVICE_ADJ;
    if (remaining < (1024ull << 20) || threads >= 704) return CACHED_ADJ;
    return 0;
}

// Sample faster than the bursts seen while loading large Android apps.
// Wait between exits so a single burst need not empty the whole cache.
static inline unsigned pressure_check_ms(uint64_t left, unsigned threads) {
    if (left < (768ull << 20) || threads >= 824) return 25;
    if (left < (1536ull << 20) || threads >= 640) return 50;
    return 250;
}

// Keep half of the app limit for the interpreter, graphics and native UI.
static inline uint64_t guest_memory_total(uint64_t physical, uint64_t process_limit) {
    uint64_t limit = process_limit && process_limit < physical ? process_limit : physical;
    return (limit / 2) & ~UINT64_C(4095);
}
#endif
