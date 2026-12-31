#!/bin/sh
set -e
cd "$(dirname "$0")/../.."
mkdir -p build/tests
build/ndk/*/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android30-clang -static -O2 -Wall tests/create/main.c -o build/tests/create
