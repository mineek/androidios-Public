#!/bin/sh
# Package the native arm64 host. tools/build.sh prepares Android and Mesa.
set -eu
cd "$(dirname "$0")/.."
[ "$(uname -m)" = arm64 ] || { echo "Apple silicon required" >&2; exit 1; }
[ -s build/host/vdso/arm64/libvdso.so.elf ] || { echo "Reconfigure build/host with lld installed" >&2; exit 1; }

out=build/mac
app=$out/Androidios.app
fw=$app/Contents/Frameworks
res=$app/Contents/Resources
bin=$app/Contents/MacOS
mkdir -p "$bin" "$res" "$fw"
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=26.0 -O3 -Wall -fobjc-arc -fblocks \
    -DGUEST_ARM64=1 -DLOG_HANDLER_DPRINTF=1 -DENGINE_ASBESTOS=1 -Iruntime -Iapp -Ibuild/host \
    mac/*.m app/Boot.c app/Gsi.c app/Archive.c app/SystemImage.m app/Audio.m app/Web.m \
    -Lbuild/host -lish -lish_emu -lfakefs -lsqlite3 -lresolv -lcompression -larchive -lz \
    -framework AppKit -framework UniformTypeIdentifiers -framework Network -framework AVFoundation -framework WebKit \
    -framework Security -framework Metal -framework QuartzCore -framework CoreFoundation \
    -o "$bin/Androidios"
cp mac/Info.plist "$app/Contents/"
icon=$out/Androidios.iconset
if [ ! "$res/Androidios.icns" -nt app/Assets.xcassets/AppIcon.appiconset/icon.png ]; then
    mkdir -p "$icon"
    for size in 16 32 128 256 512; do
        for scale in 1 2; do
            suffix=; [ "$scale" = 1 ] || suffix=@2x
            sips -Z $((size * scale)) app/Assets.xcassets/AppIcon.appiconset/icon.png \
                --out "$icon/icon_${size}x$size$suffix.png" >/dev/null
        done
    done
    iconutil -c icns "$icon" -o "$res/Androidios.icns"
fi

for src in build/system/android.lxar build/system/packs/native.idx build/oneui.lxar; do
    dst=$res/${src##*/}
    if [ "$src" = build/oneui.lxar ] && [ ! -f "$src" ]; then rm -f "$dst"; continue; fi
    [ "$dst" -nt "$src" ] || cp -c "$src" "$dst" || cp "$src" "$dst"
done
for old in "$fw"/pack*.dylib; do
    [ -f "build/system/packs/${old##*/}" ] || rm -f "$old"
done
for src in build/system/packs/pack*.dylib; do
    dst=$fw/${src##*/}
    [ "$dst" -nt "$src" ] && continue
    cp -c "$src" "$dst" || cp "$src" "$dst"
    codesign -f -s - --timestamp=none "$dst"
done
# Mesa's macOS build may link Homebrew's SPIRV-Tools dynamically.
driver=$fw/libvulkan_kosmickrisp.dylib
cp build/gpu/macosx/libvulkan_kosmickrisp.dylib "$driver"
spirv=$(otool -L "$driver" | awk '/\/libSPIRV-Tools.dylib / {print $1}')
if [ -n "$spirv" ]; then
    cp -f "$spirv" "$fw/libSPIRV-Tools.dylib"
    chmod u+w "$fw/libSPIRV-Tools.dylib"
    install_name_tool -id @rpath/libSPIRV-Tools.dylib "$fw/libSPIRV-Tools.dylib"
    install_name_tool -change "$spirv" @loader_path/libSPIRV-Tools.dylib "$driver"
    codesign -f -s - --timestamp=none "$fw/libSPIRV-Tools.dylib"
fi
codesign -f -s - --timestamp=none "$driver"
# Existing Mesa/Homebrew builds may require a newer system than the host.
minimum=$(otool -l "$bin/Androidios" "$fw"/lib*.dylib | awk '/^ *minos /{print $2}' | sort -Vr | head -1)
plutil -replace LSMinimumSystemVersion -string "$minimum" "$app/Contents/Info.plist"
codesign -f -s - --timestamp=none --entitlements mac/App.entitlements "$app"
codesign --verify --deep --strict "$app"
echo "$app"
