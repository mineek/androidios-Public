#!/bin/sh
# build.sh LIBC.SO OUT.SO: put our configuration of scudo in bionic's libc.
set -e
here=$(cd "$(dirname "$0")/../.." && pwd); src=$here/build/src; s=$src/scudo/standalone; obj=$here/build/malloc
cc=$(ls "$here"/build/ndk/android-ndk-*/toolchains/llvm/prebuilt/*/bin/clang++)
mkdir -p "$obj"
# Build the region table for the address range reserved by native_mem.c.
# Keep the NDK sources reusable between Mac and phone builds.
bits=39
if [ "${3:-}" = mac ]; then bits=40; fi
sed -E "s/(1ULL << 32, 1ULL << )(39|48)\)/\1$bits)/" "$s/platform.h" > "$obj/platform.h"
for f in checksum common condition_variable_linux flags flags_parser linux mem_map mem_map_linux release report report_linux string_utils timing crc32_hw wrappers_c_bionic extra; do
    c=$s/$f.cpp; [ $f = extra ] && c=$here/image/malloc/extra.cpp
    o=-Oz; [ $f = wrappers_c_bionic ] && o=-O2
    "$cc" --target=aarch64-linux-android35 -c $o -std=c++20 -fno-pic -fno-rtti -fno-exceptions -fno-stack-protector -fno-threadsafe-statics -fvisibility=hidden \
        -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -mcrc -mno-outline-atomics -D_BIONIC=1 -DSCUDO_HAS_PLATFORM_TLS_SLOT -DSCUDO_MIN_ALIGNMENT_LOG=4 \
        -DSCUDO_USE_CUSTOM_CONFIG -DSCUDO_CAN_USE_PRIMARY64=0 -include "$obj/platform.h" \
        -I"$here/image/malloc" -I"$s" -I"$s/include" -I"$src/bionic/libc/platform" -I"$src/bionic/libc" "$c" -o "$obj/$f.o"
done
python3 -I "$here/tools/graft.py" "$1" "$obj"/*.o -o "$2" --region \
    _ZN5scudo16hasHardwareCRC32Ev \
    '_ZN5scudo20computeHardwareCRC32Ejm'
