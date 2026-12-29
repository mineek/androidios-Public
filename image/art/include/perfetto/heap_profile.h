// Heap profiling needs heapprofd, which is not run.
#pragma once
#include <stdint.h>
struct AHeapInfo;
struct AHeapProfileEnableCallbackInfo;
struct AHeapProfileDisableCallbackInfo;
static inline AHeapInfo* AHeapInfo_create(const char*) { return nullptr; }
static inline uint64_t AHeapProfileEnableCallbackInfo_getSamplingInterval(const AHeapProfileEnableCallbackInfo*) { return 0; }
static inline AHeapInfo* AHeapInfo_setEnabledCallback(AHeapInfo* i, void (*)(void*, const AHeapProfileEnableCallbackInfo*), void*) { return i; }
static inline AHeapInfo* AHeapInfo_setDisabledCallback(AHeapInfo* i, void (*)(void*, const AHeapProfileDisableCallbackInfo*), void*) { return i; }
static inline uint32_t AHeapProfile_registerHeap(AHeapInfo*) { return 0; }
static inline bool AHeapProfile_reportAllocation(uint32_t, uint64_t, uint64_t) { return true; }
