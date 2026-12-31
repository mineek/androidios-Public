#!/bin/sh
# Assemble the prepared Android files and the output of dex2oat on macOS.
set -e
cd "$(dirname "$0")/.."; here=$PWD
[ -x build/host/tools/fakefsify ] || tools/runtime.sh host
mkdir -p build/system
# (The GSI's own compiled files go: they are for another ART.)
{ tar tf build/aot.tar | grep '[^/]$' | sed 's|^|./|'; echo './system/framework/arm/*'; echo './system/framework/arm64/*'; echo '*/oat/arm64/*'; echo '*/oat/arm/*'; echo './system/product/app/webview'; (cd build/java/root && find . -type f); } > build/gsi/out/replaced
# What a device adds to the GSI: the vendor partition.
tar -cf build/gsi/out/all.tar --uid 0 --gid 0 --exclude-from=build/gsi/out/replaced @build/gsi/out/root.tar -C image/overlay vendor
tar -rf build/gsi/out/all.tar @build/aot.tar
tar -rf build/gsi/out/all.tar --uid 0 --gid 0 -C build/java/root system/framework/ios-services.jar system/etc/classpaths/systemserverclasspath.pb vendor/overlay vendor/etc/ios/IosDesktop.apk
tar -rf build/gsi/out/all.tar --uid 0 --gid 0 -C build/webview/root system/product/app/IosWebView
tar -rf build/gsi/out/all.tar --uid 0 --gid 0 -C build/magisk vendor
rm -rf build/system/root
mkdir -p build/hal/root/system/bin; cp build/hal/ios-hals build/hal/root/system/bin; chmod 755 build/hal/root/system/bin/*
tar -rf build/gsi/out/all.tar --uid 0 --gid 0 -C build/hal/root system/bin/ios-hals vendor/lib64/hw
build/host/tools/fakefsify build/gsi/out/all.tar build/system/root
rm build/gsi/out/all.tar
root=$here/build/system/root/data
for f in apex/com.android.runtime/lib64/bionic/libc.so system/lib64/bootstrap/libc.so; do cat build/malloc/libc.so > "$root/$f"; done   # keeps the metadata
# Our ART and app_process as they are now; aot.tar has the ones that compiled the Java code.
for f in build/art/strip/lib*.so build/art/strip/app_process64; do
    to=$root/apex/com.android.art/lib64/${f##*/}; [ "${f##*/}" = app_process64 ] && to=$root/system/bin/app_process64
    cat "$f" > "$to"
done
# What app/Gsi.c changes on the device in other images.
cc -O2 -Wall -Iruntime -o build/host/gsi tools/gsi.c app/Gsi.c -lsqlite3 -lz -larchive
build/host/gsi fit build/system/root
sqlite3 build/system/root/meta.db 'pragma wal_checkpoint(truncate); pragma journal_mode=delete; vacuum;' >/dev/null
rm -f build/system/root/meta.db-*
PLATFORMS=${PLATFORMS:-macosx:14.0} tools/repack.sh build/system
