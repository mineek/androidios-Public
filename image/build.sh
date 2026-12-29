#!/bin/sh
# build.sh: make build/system from the GSI: root (the file system) and packs*
# (its machine code, translated and signed). Needs Docker, once.
set -e
here=$(cd "$(dirname "$0")/.." && pwd); cd "$here"
case ${1:-} in
    assemble) exec image/assemble.sh ;;
    prepare|'') ;;
    *) echo "usage: $0 [prepare|assemble]" >&2; exit 2 ;;
esac
image/fetch.sh
if [ ! -f build/gsi/out/root.tar ]; then
    mkdir -p build/gsi/out
    docker run --rm --privileged -v "$here/build/gsi:/g" -v "$here/image:/i:ro" debian:trixie /i/unpack.sh /g/system.img /g/out/root.tar
fi
mkdir -p build/system
# What follows is built against the image's libraries.
if [ "${1:-}" = prepare ]; then
    # The Linux job only needs the link inputs and Android resources.
    mkdir -p build/system/root/data
    tar xf build/gsi/out/root.tar -C build/system/root/data ./apex ./system/lib64 ./system/framework/framework-res.apk
else
    [ -x build/host/tools/fakefsify ] || tools/runtime.sh host
    [ -d build/system/root ] || build/host/tools/fakefsify build/gsi/out/root.tar build/system/root
fi
# Our own Java code, which runs in system_server.
[ -f build/java/root/system/framework/ios-services.jar ] || image/java/build.sh
# Our WebView in place of Chromium.
[ -f build/webview/root/system/product/app/IosWebView/IosWebView.apk ] || image/webview/build.sh
# Our ART in place of the image's, and all Java code compiled with it.
if [ "${1:-}" = prepare ]; then
    python3 image/art/build.py
    image/art/strip.sh
elif [ ! -f build/aot.tar ]; then
    python3 image/art/build.py
    image/art/aot.sh
else
    # Changes to our zygote do not require recompiling the Java framework.
    python3 image/art/build.py "$here/build/art/app_process64"
    image/art/strip.sh
fi
[ -f build/hal/ios-hals ] || python3 image/hal/build.py
root=$here/build/system/root/data
cp $root/apex/com.android.runtime/lib64/bionic/libc.so build/gsi/libc.orig.so
image/malloc/build.sh build/gsi/libc.orig.so build/malloc/libc.so
[ "${1:-}" = prepare ] && exit 0
exec image/assemble.sh
