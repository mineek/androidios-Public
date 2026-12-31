#!/bin/sh
# Build the optional import resources locally from the Android Runner
# S25 Ultra image. Keep the firmware and generated files out of git.
set -eu
[ "$#" = 1 ] || { echo "usage: tools/oneui.sh /path/to/OneUI9-S25Ultra-S938BXXSEDZL1.img" >&2; exit 2; }
image=$(realpath "$1")
cd "$(dirname "$0")/.."
debugfs=$(command -v debugfs || echo /opt/homebrew/opt/e2fsprogs/sbin/debugfs)
[ -x "$debugfs" ] || { echo "Install e2fsprogs and put debugfs on PATH." >&2; exit 1; }
stock=${ANDROIDIOS_SYSTEM_ROOT:-build/system/root/data}
[ -f "$stock/apex/com.android.art/javalib/core-oj.jar" ] || { echo "Prepare the Android 16 system with image/build.sh first." >&2; exit 1; }
tmp=$(mktemp -d "$PWD/build/oneui.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
out=$tmp/files
mkdir -p "$out/system/bin" "$out/system/framework" "$out/system/lib64/ios" "$out/system/lib64/bootstrap" \
    "$out/apex/com.android.runtime/lib64/bionic" "$out/apex/com.android.art/javalib" "$out/vendor/etc/init" \
    "$out/vendor/etc/permissions" "$out/vendor/etc/vintf/manifest" "$out/vendor/etc/ios"
extract() {
    "$debugfs" -R "dump $2 \"$3\"" "$1"
    test -s "$3"
}
extract "$image" /system/build.prop "$tmp/build.prop"
grep -qx 'ro.build.version.incremental=S938BXXSEDZL1' "$tmp/build.prop" || { echo "Expected the S938BXXSEDZL1 firmware." >&2; exit 1; }
# The emulated vendor partition supplies the display, not the phone's
# identity. There is no system_other or separate OMR block device.
sed -e 's/^ro.product.property_source_order=.*/ro.product.property_source_order=product,system_ext,system,vendor,odm/' \
    -e 's/^ro.cp_system_other_odex=1$/ro.cp_system_other_odex=0/' "$tmp/build.prop" > "$out/system/build.prop"
printf '\nro.sf.init.lcd_density=460\n' >> "$out/system/build.prop"
mkdir -p "$out/prism/etc/init" "$out/system/system_ext/lib64"
extract "$image" /prism/etc/init/init.rc "$tmp/prism.rc"
sed '\@/dev/block/by-name/omr@d' "$tmp/prism.rc" > "$out/prism/etc/init/init.rc"
# Keep both libpsi and the unrelated libPSI on case-insensitive hosts.
extract "$image" /system/lib64/libPSI.so "$out/system/system_ext/lib64/libPSI.so"
# The bootstrap and runtime libc builds differ. Keep Samsung's ABI in both
# and use Androidios's small Scudo arenas for the shared address space.
extract "$image" /system/lib64/bootstrap/libc.so "$tmp/bootstrap.so"
extract "$image" /system/apex/com.android.runtime.apex "$tmp/runtime.apex"
unzip -p "$tmp/runtime.apex" apex_payload.img > "$tmp/runtime.img"
extract "$tmp/runtime.img" /lib64/bionic/libc.so "$tmp/runtime.so"
# Match the class layout and ART service to the bundled compiler. Keep
# Android 17 core-libart, including its new ZygoteHooks methods.
for jar in core-oj service-art; do
    cp "$stock/apex/com.android.art/javalib/$jar.jar" "$out/apex/com.android.art/javalib/"
done
python3 image/art/build.py "$PWD/build/art/app_process64"
python3 image/hal/build.py
cp build/art/app_process64 "$out/system/bin/"
image/java/build.sh services
cp build/oneui-java/root/system/framework/ios-services.jar "$out/system/framework/"
cp build/hal/ios-hals "$out/system/bin/"
# Private to ios-hals. Global substitution would break Samsung's services.
for lib in android.hardware.security.keymint-V4-ndk android.hardware.health-V4-ndk \
           android.hardware.power-V6-ndk android.hardware.graphics.composer3-V4-ndk \
           android.hardware.graphics.common-V7-ndk android.hardware.audio.core-V4-ndk \
           android.media.audio.common.types-V4-ndk android.media.audio.eraser.types-V1-ndk \
           android.hardware.audio.common-V4-ndk android.hardware.audio.effect-V3-ndk \
           android.hardware.audio.core.sounddose-V3-ndk \
           libkeymint_fake_latest lib_android_keymaster_keymint_utils_fake_latest; do
    cp "$stock/system/lib64/$lib.so" "$out/system/lib64/ios/"
done
vendor=image/overlay/vendor/etc
cp "$vendor/init/ios-hals.rc" "$out/vendor/etc/init/"
echo '    setenv LD_LIBRARY_PATH /system/lib64/ios:/system/lib64' >>"$out/vendor/etc/init/ios-hals.rc"
cp "$vendor/ios/dexopt.sh" "$out/vendor/etc/ios/"
sed -E '/unavailable-feature name="android.hardware.fingerprint"/d;s/unavailable-feature name="android.hardware.(usb.host|bluetooth|ethernet)"/feature name="android.hardware.\1"/;s@</permissions>@    <feature name="android.hardware.wifi.direct" /></permissions>@' \
    "$vendor/permissions/ios.xml" >"$out/vendor/etc/permissions/ios.xml"
cat >"$out/vendor/etc/vintf/manifest/ios-samsung.xml" <<'XML'
<manifest version="1.0" type="device">
    <hal format="aidl"><name>vendor.samsung.hardware.hyper</name><version>2</version><fqname>ISehHyPer/default</fqname></hal>
    <hal format="aidl"><name>vendor.samsung.hardware.bluetooth</name><version>1</version><fqname>ISehBluetooth/default</fqname></hal>
</manifest>
XML
cc -O2 -Wall -fblocks -o "$tmp/mkarchive" tools/mkarchive.c app/Archive.c -lcompression
# The Mac gives native allocations 40 bits of addresses, the phone has 39.
for kind in ios mac; do
    image/malloc/build.sh "$tmp/bootstrap.so" "$out/system/lib64/bootstrap/libc.so" $kind
    image/malloc/build.sh "$tmp/runtime.so" "$out/apex/com.android.runtime/lib64/bionic/libc.so" $kind
    if [ $kind = mac ]; then echo 40 > "$out/vendor/etc/ios/scudo-va-bits"; name=oneui; else name=oneui-iphoneos; fi
    "$tmp/mkarchive" "$out" "$tmp/$name.lxar"
    mv "$tmp/$name.lxar" "build/$name.lxar"
done
echo "Run tools/build.sh mac or tools/build.sh ipa to include One UI support."
