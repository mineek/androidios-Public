// The allocator of all processes. The original one reserves 8 GB in each, but
// they share the address space of one iOS app. This one takes 1 MB at a time.
#pragma once
#include "../../build/src/scudo/config/custom_scudo_config.h"
namespace scudo {
struct AppConfig {
  static const bool MaySupportMemoryTagging = false;
  static const bool QuarantineDisabled = true;
  template <class A> using TSDRegistryT = TSDRegistrySharedT<A, 8U, 2U>;
  struct Primary {
    using SizeClassMap = AndroidNormalSizeClassMap;
    static const uptr RegionSizeLog = 20U;
    static const uptr GroupSizeLog = 20U;
    typedef uptr CompactPtrT;
    static const s32 MinReleaseToOsIntervalMs = -1;
    static const s32 MaxReleaseToOsIntervalMs = 1000;
    static const s32 DefaultReleaseToOsIntervalMs = 1000;
  };
  template <typename Config> using PrimaryT = SizeClassAllocator32<Config>;
  struct Secondary {
    struct Cache {
      static const u32 EntriesArraySize = 256U;
      static const u32 QuarantineSize = 0U;
      static const u32 DefaultMaxEntriesCount = 32U;
      static const uptr DefaultMaxEntrySize = 2UL << 20;
      static const s32 MinReleaseToOsIntervalMs = -1;
      static const s32 MaxReleaseToOsIntervalMs = 1000;
      static const s32 DefaultReleaseToOsIntervalMs = 0;
    };
    static const bool EnableGuardPages = false;
    template <typename Config> using CacheT = MapAllocatorCache<Config>;
  };
  template <typename Config> using SecondaryT = MapAllocator<Config>;
};
}
#define Config AppConfig
