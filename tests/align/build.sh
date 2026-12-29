#!/bin/sh
# build.sh: libraries for 4K pages in build/tests/mv, with many options of the linker. In the guest: main lib*.so
cd "$(dirname "$0")/../.."; to=build/tests/mv; mkdir -p $to
bin=$(echo build/ndk/*/toolchains/llvm/prebuilt/*/bin); i=0
while read -r options; do for pad in 0 3000 7000 12000; do
    i=$((i+1)); $bin/aarch64-linux-android30-clang++ -shared -fPIC -static-libstdc++ -Wl,-z,max-page-size=4096 $options -DPAD=$pad tests/align/lib.cpp -o $to/lib$i.so </dev/null || echo "$options"
done; done <<X
-O0
-O2
-Oz
-O2 -Wl,--no-relax
-O2 -Wl,--pack-dyn-relocs=android
-O2 -Wl,--pack-dyn-relocs=android+relr
-O2 -Wl,-z,relro,-z,now -Wl,--no-rosegment
-O2 -Wl,--rosegment
-O1 -mbranch-protection=standard
-O2 -flto
X
$bin/aarch64-linux-android30-clang tests/align/main.c -o $to/main
