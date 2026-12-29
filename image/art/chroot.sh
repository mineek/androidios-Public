#!/bin/sh
# chroot.sh CMD...: run a command of the GSI under Docker's Linux, at full speed, where our ART can be tried and
# dex2oat used apart from our own runtime. PRE="strace -f" goes before. build/tests is /mnt; our ART lies over the image's; /data stays.
here=$(cd "$(dirname "$0")/../.." && pwd)
docker volume inspect androidios-gsi >/dev/null 2>&1 ||
    docker run --rm -v "$here/build/gsi/out:/in:ro" -v androidios-gsi:/r debian:trixie tar xpf /in/root.tar -C /r
docker image inspect androidios-chroot >/dev/null 2>&1 ||
    printf 'FROM debian:trixie\nRUN apt-get update -qq && apt-get install -yqq strace gdb python3 >/dev/null\n' | docker build -q -t androidios-chroot - >/dev/null
exec docker run --rm -i --privileged -e "PRE=${PRE:-}" -e "ART=${ART:-art}" -e "LOG=${LOG:-W}" -v androidios-gsi:/img:ro -v "$here/build:/build" -v "$here/image:/image:ro" -v androidios-data:/d androidios-chroot sh -c '
mount -t tmpfs tmpfs /tmp; mkdir -p /r /tmp/u /tmp/w; mount -t overlay overlay -o lowerdir=/img,upperdir=/tmp/u,workdir=/tmp/w /r
cp /build/${ART:-art}/lib*.so /r/apex/com.android.art/lib64/; cp /build/${ART:-art}/dex2oat64 /r/apex/com.android.art/bin/
mkdir -p /r/data /r/mnt /r/dev /r/proc /r/sys /r/build
mount --bind /d /r/data; mount --bind /build/tests /r/mnt; mount --bind /build /r/build; mount -t proc proc /r/proc; mount -t sysfs sysfs /r/sys
mkdir -p /r/linkerconfig; cp -r /image/overlay/vendor /r/ 2>/dev/null; cp -r /build/java/root/. /build/webview/root/. /r/; rm -rf /r/system/product/app/webview
# Keep properties and log sockets private to this build, off the host /dev.
mount -t tmpfs tmpfs /r/dev || exit 1
for d in null zero full random urandom tty; do touch /r/dev/$d; mount --bind /dev/$d /r/dev/$d; done; ln -s /proc/self/fd /r/dev/fd
if [ -f /build/tests/properties.tar ]; then        # of a booted system
    tar --warning=no-unknown-keyword -xf /build/tests/properties.tar -C /r/dev; chown -R 0:0 /r/dev/__properties__; chmod 444 /r/dev/__properties__/*
else
    python3 -I /image/art/build_properties.py /r || exit 1
fi
mkdir -p /r/dev/socket; python3 /image/art/logd.py /r/dev/socket/logdw ${LOG:-I} &
chroot /r /apex/com.android.runtime/bin/linkerconfig --target /linkerconfig >/dev/null 2>&1
${PRE:-} chroot /r "$@"; r=$?; sleep 0.1; exit $r' sh "$@"
