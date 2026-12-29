#!/bin/sh
# build.sh [ipa|mac]: build everything. The ipa is signed ad hoc; the tool that
# installs it on a device has to sign it, including Frameworks/. The Mac version
# (Catalyst) is for tests.
set -e
here=$(cd "$(dirname "$0")/.." && pwd); cd "$here"; what=${1:-ipa}; sys=build/system
[ "$what" = mac ] && platform=macosx version=14.0 packs=$sys/packs || platform=iphoneos version=26.0 packs=$sys/packs-iphoneos
tools/runtime.sh host
[ -d $sys/root ] || image/build.sh
[ $packs/native.idx -nt $sys/root/meta.db ] || PLATFORMS="macosx:14.0 iphoneos:26.0" tools/repack.sh $sys
if [ ! $sys/android.lxar -nt $packs/native.idx ]; then
    cc -O2 -Wall -o $sys/mkarchive tools/mkarchive.c app/Archive.c -lcompression
    $sys/mkarchive $sys/root $sys/android.lxar
fi
[ -f build/gpu/$platform/libvulkan_kosmickrisp.dylib ] || tools/gpu/build.sh $platform
if [ "$what" = mac ]; then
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
