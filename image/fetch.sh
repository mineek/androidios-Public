#!/bin/sh
# fetch.sh: get what the image is made from: the GSI, the NDK and the sources of
# the parts that are rebuilt. The GSI and the tag are the same Android build.
set -e
here=$(cd "$(dirname "$0")/.." && pwd); mkdir -p "$here/build/gsi" "$here/build/src" "$here/build/ndk"; cd "$here/build"
gsi=aosp_arm64-exp-BP4A.251205.006-14401865-2171cf0e.zip; tag=android-16.0.0_r4; ndk=r29
sum=2171cf0ea849f8eaa399f4bad2165fab80b0fd9e98d37723a705dca6c41e49ea
case $(uname -s) in
    Darwin) host=darwin; sdkhost=macosx ;;
    Linux) host=linux; sdkhost=linux ;;
    *) echo "Unsupported build host" >&2; exit 1 ;;
esac
if [ ! -f gsi/system.img ]; then
    curl -L -o gsi/gsi.zip "https://dl.google.com/developers/android/baklava/images/gsi/$gsi"
    echo "$sum  gsi/gsi.zip" | shasum -a 256 -c
    unzip -qo gsi/gsi.zip system.img -d gsi; rm gsi/gsi.zip
fi
if [ ! -d ndk/android-ndk-$ndk ]; then
    curl -L -o ndk/ndk.zip "https://dl.google.com/android/repository/android-ndk-$ndk-$host.zip"
    unzip -qo ndk/ndk.zip -d ndk; rm ndk/ndk.zip
fi
# Magisk (GPL 3), to root the system with (image/overlay/vendor/etc/ios/root.sh).
if [ ! -f magisk/vendor/etc/ios/magisk/Magisk.apk ]; then
    to=magisk/vendor/etc/ios/magisk; mkdir -p $to magisk/x
    curl -L -o magisk/magisk.apk https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk
    echo "89cefac0a318afa39fb3880c45c87b036c05bc1ebf02a7a715b7f8d7c26ac6e7  magisk/magisk.apk" | shasum -a 256 -c
    unzip -qo magisk/magisk.apk 'lib/arm64-v8a/*' 'assets/*.sh' -d magisk/x
    for f in magisk magiskpolicy magiskboot magiskinit busybox; do cp magisk/x/lib/arm64-v8a/lib$f.so $to/$f; done
    cp magisk/x/assets/*.sh $to; chmod 755 $to/*; chmod 644 $to/*.sh
    mv magisk/magisk.apk $to/Magisk.apk; rm -r magisk/x
fi
while read -r name path; do
    [ -d "src/$name" ] || git clone -q --depth 1 -b $tag "https://android.googlesource.com/platform/$path" "src/$name"
done <<X
apex system/apex
art art
bionic bionic
core system/core
cpu_features external/cpu_features
dlmalloc external/dlmalloc
fmtlib external/fmtlib
fmq system/libfmq
hwhardware hardware/libhardware
hwsys system/hardware/interfaces
interfaces hardware/interfaces
keymaster system/keymaster
libbase system/libbase
libnativehelper libnativehelper
libprocinfo system/libprocinfo
libziparchive system/libziparchive
logging system/logging
lz4 external/lz4
lzma external/lzma
native frameworks/native
scudo external/scudo
tinyxml2 external/tinyxml2
unwinding system/unwinding
vixl external/vixl
X
# Our changes (saved with image/art/patch.sh).
for r in art vixl; do
    [ -n "$(git -C src/$r status --porcelain)" ] || git -C src/$r apply "$here/image/art/$r.patch"
done
# The headers with which app_process is built, from a repository too large to clone.
if [ ! -d src/base/core/jni/include ]; then
    mkdir -p src/base/core/jni/include
    curl -s "https://android.googlesource.com/platform/frameworks/base/+archive/refs/tags/$tag/core/jni/include.tar.gz" | tar xz -C src/base/core/jni/include
fi
# What a WebView has to implement (image/webview).
if [ ! -d src/webkit ]; then
    mkdir -p src/webkit
    curl -s "https://android.googlesource.com/platform/frameworks/base/+archive/refs/tags/$tag/core/java/android/webkit.tar.gz" | tar xz -C src/webkit
fi
# The Java API used by the services and WebView.
if [ ! -f sdk/android-36/android.jar ]; then
    mkdir -p sdk
    curl -fL --retry 3 -o sdk/platform.zip https://dl.google.com/android/repository/platform-36_r02.zip
    echo "2c1a80dd4d9f7d0e6dd336ec603d9b5c55a6f576  sdk/platform.zip" | shasum -c
    unzip -qo sdk/platform.zip -d sdk; rm sdk/platform.zip
fi
# The compiler of interface definitions.
if [ ! -x sdk/bt/android-37.0/aidl ]; then
    mkdir -p sdk/bt; curl -L -o sdk/bt.zip "https://dl.google.com/android/repository/build-tools_r37_$sdkhost.zip"
    unzip -qo sdk/bt.zip -d sdk/bt; rm sdk/bt.zip
fi
# Three headers are all that ART needs of libcore.
native=ojluni/src/main/native; mkdir -p src/libcore/$native
for h in jvm.h jvm_md.h classfile_constants.h; do
    [ -s src/libcore/$native/$h ] || curl -s "https://android.googlesource.com/platform/libcore/+/refs/tags/$tag/$native/$h?format=TEXT" | base64 -d > src/libcore/$native/$h
done
