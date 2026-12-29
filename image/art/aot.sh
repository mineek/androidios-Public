#!/bin/sh
# aot.sh: compile all Java code of the GSI with our dex2oat, into build/aot.tar, which goes over the image together with our ART.
here=$(cd "$(dirname "$0")/../.." && pwd); cd "$here"; mkdir -p build/tests build/art/strip
if [ "${1:-}" = --prebuilt ]; then
    shift
    export ART=art/strip
else
    image/art/strip.sh || exit 1
fi
cp image/art/aot.guest.sh image/art/contexts.txt build/tests/
image/art/chroot.sh /system/bin/sh /mnt/aot.guest.sh "$@" && image/art/chroot.sh /system/bin/sh -c '
    cd /data/aot && a=apex/com.android.art && rm -rf $a/lib64 $a/bin && mkdir -p $a/lib64 $a/bin && cp /build/art/strip/lib*.so $a/lib64/ && cp /build/art/strip/dex2oat64 $a/bin/ &&
    chmod 755 $a/bin/* && tar cf /build/aot.tar --owner root --group root *' && ls -l build/aot.tar
