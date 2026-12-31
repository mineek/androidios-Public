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
    assert(system_thread_reserve(10000) == 64);
    assert(thread_class(1000, -900, true) == 1000 && thread_class(1000, -1000, false) == 1000 && thread_class(0, -1000, true) == 0);
    assert(thread_class(1000, -800, true) == 10000 && thread_class(10123, 0, true) == 10123);
    assert(thread_class(1000, -1000, true) == 10000);          // just forked from the zygote
    // Apps stop well before the limit, the core of Android goes on for a while.
    assert(thread_cap(10000, limit) == 888 && thread_cap(1000, limit) == 984);
    assert(thread_cap(1000, UINT32_MAX) == UINT32_MAX);
    assert(!wait_to_launch(839, limit, 0) && wait_to_launch(840, limit, 2990));
    assert(!wait_to_launch(840, limit, 3000) && !wait_to_launch(840, UINT32_MAX, 0));
    assert(!wait_for_thread_slot(1000, limit - 16, limit, 0));
    assert(wait_for_thread_slot(1000, limit - 8, limit, 0));
    assert(!wait_for_thread_slot(1000, limit - 8, limit, 50));
    assert(!wait_for_thread_slot(1000, limit + 31, limit, 50));
    assert(wait_for_thread_slot(1000, limit + 32, limit, 2990));
    assert(!wait_for_thread_slot(1000, limit + 32, limit, 3000));
    assert(!wait_for_thread_slot(10000, 847, limit, 0));
    assert(wait_for_thread_slot(10000, 848, limit, 0));
    assert(!wait_for_thread_slot(10000, 879, limit, 50));
    assert(wait_for_thread_slot(10000, 880, limit, 190));
    assert(!wait_for_thread_slot(10000, 880, limit, 200));
    assert(!wait_for_thread_slot(10000, 880, UINT32_MAX, 0));
    assert(wait_for_thread_slot(10000, 888, limit, 2990));
    assert(!wait_for_thread_slot(10000, 888, limit, 3000));

    // Native heaps and Metal allocations are invisible to anon_page_count.
    uint64_t total = 3072 * MIB;
    assert(guest_free_memory(total, UINT64_MAX) == total);
    assert(guest_free_memory(total, 600 * MIB) == 600 * MIB);
    assert(guest_free_memory(total, 0) == 0);
    anon_page_count = 1024 * MIB / PAGE_SIZE;
    assert(guest_free_memory(total, 2560 * MIB) == 2048 * MIB);
    anon_page_count = 4096 * MIB / PAGE_SIZE;
    assert(guest_free_memory(total, UINT64_MAX) == 0);

    assert(IOS_GUEST_THREADS + 72 <= 1024);
    assert(IOS_THREAD_PRESSURE + system_thread_reserve(10000) < IOS_GUEST_THREADS);
    assert(pressure_check_ms(2048 * MIB, 300) == 250);
    assert(pressure_check_ms(1024 * MIB, 400) == 50);
    assert(pressure_check_ms(736 * MIB, 713) == 25);
    assert(pressure_check_ms(UINT64_MAX, 824) == 25);
    assert(pressure_min_adj(UINT64_MAX, 0) == 0);
    assert(pressure_min_adj(1024 * MIB, 0) == 0);
    assert(pressure_min_adj(1024 * MIB - 1, 0) == 900);
    assert(pressure_min_adj(768 * MIB, 0) == 900);
    assert(pressure_min_adj(768 * MIB - 1, 0) == 500);
    assert(pressure_min_adj(512 * MIB, 0) == 500);
    assert(pressure_min_adj(512 * MIB - 1, 0) == 201);
    assert(pressure_min_adj(0, 0) == 201);
    assert(pressure_min_adj(UINT64_MAX, 703) == 0);
    assert(pressure_min_adj(UINT64_MAX, 704) == 900);
    assert(pressure_min_adj(UINT64_MAX, 768) == 500);
    assert(pressure_min_adj(UINT64_MAX, 824) == 201);
    assert(pressure_min_adj(512 * MIB, IOS_GUEST_THREADS) == 201);
    assert(pressure_min_adj(128 * MIB, 704) == 201);
}
