#!/bin/sh
# runtime.sh host|iphoneos|maccatalyst: build runtime/ into build/PLATFORM.
set -e
here=$(cd "$(dirname "$0")/.." && pwd); p=$1; dir=$here/build/$p
PATH=$PATH:/opt/homebrew/bin:/usr/local/bin
unset SDKROOT IPHONEOS_DEPLOYMENT_TARGET LIBRARY_SEARCH_PATHS
if [ ! -f "$dir/build.ninja" ]; then
    mkdir -p "$dir"
    if [ "$p" = host ]; then
        meson setup "$dir" "$here/runtime" -Dbuildtype=release
    else
        target=arm64-apple-ios26.0 sdk=$p more=
        if [ "$p" = maccatalyst ]; then       # for tests on the Mac
            target=$target-macabi sdk=macosx
            more=", '-iframework', '$(xcrun --sdk macosx --show-sdk-path)/System/iOSSupport/System/Library/Frameworks'"
        fi
        cat > "$dir/cross.txt" <<X
[binaries]
c = ['xcrun', '--sdk', '$sdk', 'clang', '-target', '$target', '-isysroot', '$(xcrun --sdk "$sdk" --show-sdk-path)'$more]
objc = ['xcrun', '--sdk', '$sdk', 'clang', '-target', '$target', '-isysroot', '$(xcrun --sdk "$sdk" --show-sdk-path)'$more]
ar = 'ar'
strip = 'strip'
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
[properties]
needs_exe_wrapper = true
X
        meson setup "$dir" "$here/runtime" --cross-file "$dir/cross.txt" -Dbuildtype=release -Dvdso_required=true
    fi
fi
if [ "$p" = host ]; then ninja -C "$dir"; else ninja -C "$dir" libish.a libish_emu.a libfakefs.a; fi
