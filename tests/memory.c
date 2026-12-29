// cc -DGUEST_ARM64=1 -Iruntime tests/memory.c -o build/memory && build/memory
#include <assert.h>
#include "kernel/mm.h"
#include "platform/guest_memory.h"

_Atomic long anon_page_count;
#define MIB (1ull << 20)

int main(void) {
    // Budget on a 14 Pro, smaller phones and devices with more RAM.
    assert(small_device(4096 * MIB));
    assert(android_memory_mb(4096 * MIB) == 3072);
    assert(android_memory_mb(2048 * MIB) == 1536);
    assert(!small_device(6144 * MIB));
    assert(android_memory_mb(6144 * MIB) == 6144);
    assert(android_memory_mb(16384 * MIB) == 8192);

    unsigned limit = IOS_GUEST_THREADS;
    assert(android_cpu_limit(4096 * MIB, limit) == 2);
    assert(android_cpu_limit(8192 * MIB, limit) == 2);
    assert(android_cpu_limit(8192 * MIB, UINT32_MAX) == 8);
    assert(system_thread_reserve(1000) == 0);
    assert(system_thread_reserve(10000) == 16);
    assert(!wait_for_thread_slot(1000, limit - 16, limit, 0));
    assert(wait_for_thread_slot(1000, limit - 8, limit, 0));
    assert(!wait_for_thread_slot(1000, limit - 8, limit, 50));
    assert(wait_for_thread_slot(1000, limit, limit, 240));
    assert(!wait_for_thread_slot(1000, limit, limit, 250));
    assert(!wait_for_thread_slot(10000, limit - 49, limit, 0));
    assert(wait_for_thread_slot(10000, limit - 48, limit, 0));
    assert(!wait_for_thread_slot(10000, limit - 48, limit, 50));
    assert(wait_for_thread_slot(10000, limit - 16, limit, 1490));
    assert(!wait_for_thread_slot(10000, limit - 16, limit, 1500));

    // Native heaps and Metal allocations are invisible to anon_page_count.
    uint64_t total = 3072 * MIB;
    assert(guest_free_memory(total, UINT64_MAX) == total);
    assert(guest_free_memory(total, 600 * MIB) == 600 * MIB);
    assert(guest_free_memory(total, 0) == 0);
    anon_page_count = 1024 * MIB / PAGE_SIZE;
    assert(guest_free_memory(total, 2560 * MIB) == 2048 * MIB);
    anon_page_count = 4096 * MIB / PAGE_SIZE;
    assert(guest_free_memory(total, UINT64_MAX) == 0);

    assert(pressure_min_adj(UINT64_MAX, 0) == 0);
    assert(pressure_min_adj(1024 * MIB, 0) == 0);
    assert(pressure_min_adj(1024 * MIB - 1, 0) == 900);
    assert(pressure_min_adj(640 * MIB, 0) == 900);
    assert(pressure_min_adj(640 * MIB - 1, 0) == 500);
    assert(pressure_min_adj(384 * MIB, 0) == 500);
    assert(pressure_min_adj(384 * MIB - 1, 0) == 201);
    assert(pressure_min_adj(0, 0) == 201);
    assert(pressure_min_adj(UINT64_MAX, 719) == 0);
    assert(pressure_min_adj(UINT64_MAX, 720) == 900);
    assert(pressure_min_adj(UINT64_MAX, 800) == 500);
    assert(pressure_min_adj(UINT64_MAX, 860) == 201);
    assert(pressure_min_adj(512 * MIB, IOS_GUEST_THREADS) == 201);
    assert(pressure_min_adj(128 * MIB, 720) == 201);
}
