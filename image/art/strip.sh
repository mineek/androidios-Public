#!/bin/sh
# Prepare the ARM binaries for dex2oat and the final system image.
set -e
cd "$(dirname "$0")/../.."
mkdir -p build/art/strip
for f in build/art/lib*.so build/art/dex2oat64 build/art/app_process64; do
    build/ndk/*/toolchains/llvm/prebuilt/*/bin/llvm-strip --strip-debug -o "build/art/strip/${f##*/}" "$f"
done
