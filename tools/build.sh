#!/bin/sh
# build.sh [ipa|mac|catalyst]: build everything. The ipa is signed ad hoc; the tool that
# installs it on a device has to sign it, including Frameworks/. Use mac for AppKit or
# catalyst for the iOS UI on the Mac.
set -e
here=$(cd "$(dirname "$0")/.." && pwd); cd "$here"; what=${1:-ipa}; sys=build/system
case $what in
    mac|catalyst) platform=macosx packs=$sys/packs ;;
    ipa) platform=iphoneos packs=$sys/packs-iphoneos ;;
    *) echo "usage: $0 [ipa|mac|catalyst]" >&2; exit 2 ;;
esac
if [ "$what" = mac ]; then export MACOSX_DEPLOYMENT_TARGET=26.0; fi
tools/runtime.sh host
# A matched archive and pack set can also be reused from an image build.
if [ -d "$sys/root" ] || [ ! -s "$sys/android.lxar" ] || [ ! -s "$packs/native.idx" ]; then
    [ -d "$sys/root" ] || image/build.sh
    [ "$packs/native.idx" -nt "$sys/root/meta.db" ] || PLATFORMS="macosx:14.0 iphoneos:26.0" tools/repack.sh "$sys"
    if [ ! "$sys/android.lxar" -nt "$packs/native.idx" ]; then
        cc -O2 -Wall -o "$sys/mkarchive" tools/mkarchive.c app/Archive.c -lcompression
        "$sys/mkarchive" "$sys/root" "$sys/android.lxar"
    fi
fi
[ -f build/gpu/$platform/libvulkan_kosmickrisp.dylib ] || tools/gpu/build.sh $platform
if [ "$what" = mac ]; then
    exec tools/mac.sh
elif [ "$what" = catalyst ]; then
    xcodebuild -project Androidios.xcodeproj -scheme Androidios -destination 'generic/platform=macOS,variant=Mac Catalyst' -configuration Release \
        -derivedDataPath build/xcode CODE_SIGN_IDENTITY=- ENABLE_HARDENED_RUNTIME=NO CODE_SIGN_STYLE=Manual DEVELOPMENT_TEAM= build -quiet
    echo "build/xcode/Build/Products/Release-maccatalyst/Androidios.app"
else
    xcodebuild -project Androidios.xcodeproj -scheme Androidios -sdk iphoneos -configuration Release -derivedDataPath build/xcode \
        CODE_SIGNING_ALLOWED=NO CODE_SIGN_ENTITLEMENTS= DEVELOPMENT_TEAM= build -quiet
    rm -rf build/ipa build/Androidios.ipa; mkdir -p build/ipa/Payload
    cp -Rc build/xcode/Build/Products/Release-iphoneos/Androidios.app build/ipa/Payload/
    app=build/ipa/Payload/Androidios.app
    codesign -f -s - --timestamp=none "$app"/Frameworks/*.dylib
    codesign -f -s - --timestamp=none --entitlements app/androidios.entitlements --generate-entitlement-der "$app"
    codesign --verify --deep --strict "$app"
    (cd build/ipa && zip -qr -1 ../Androidios.ipa Payload)
    rm -rf build/ipa
    ls -lh build/Androidios.ipa
fi
