#!/bin/sh
# build.sh: build/tests/maps, to run in the guest
cd "$(dirname "$0")/../.."; mkdir -p build/tests
$(echo build/ndk/*/toolchains/llvm/prebuilt/*/bin)/aarch64-linux-android30-clang -static -O1 -Wall -Wno-unused-result tests/maps/main.c -o build/tests/maps
