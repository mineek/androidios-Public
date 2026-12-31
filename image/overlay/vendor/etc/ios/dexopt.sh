# dexopt.sh: compiles the Java code that Android starts with, on a system that was installed from another
# image (app/Gsi.c). The one in the app comes with this done (image/art/aot.guest.sh). Apps are compiled
# by Android itself, at the first start and when they are installed (pm.dexopt.* in build.prop).
to=/system/framework/arm64; all=/system/framework/oat/arm64; new=/data/misc/ios-dexopt
[ -f $to/boot.art ] && exit
export ANDROID_ROOT=/system ANDROID_DATA=/data ANDROID_ART_ROOT=/apex/com.android.art ANDROID_I18N_ROOT=/apex/com.android.i18n ANDROID_TZDATA_ROOT=/apex/com.android.tzdata
rm -rf $new $to; mkdir -p $new $all; chmod 755 /system/framework/oat $all; cores=$(nproc)
common="--runtime-arg -Xbootclasspath:$BOOTCLASSPATH --instruction-set=arm64 --instruction-set-variant=cortex-a76 --compiler-filter=speed --android-root=/system
    --avoid-storing-invocation --generate-build-id"
set --; for j in $(echo $BOOTCLASSPATH | tr : ' '); do set -- "$@" --dex-file=$j --dex-location=$j; done
echo "DEXOPT: $(($# / 2)) libraries" > /dev/kmsg
# The low address is where our ART has its heap. Elsewhere if there is no memory for all cores.
profile=
if [ -f /vendor/etc/vintf/manifest/ios-samsung.xml ] && [ -f /system/etc/boot-image.prof ]; then
    # Use Samsung's list of boot classes for image initialization.
    profile=--profile-file=/system/etc/boot-image.prof
fi
for j in $cores 2; do
    /apex/com.android.art/bin/dex2oat64 --runtime-arg -Xms512m --runtime-arg -Xmx512m $common $profile --image=$new/boot.art --oat-file=$new/boot.oat --base=0x02000000 \
        --no-inline-from=core-oj.jar -j$j "$@" && break
    rm -f $new/*
done
[ -f $new/boot.art ] || { echo "DEXOPT: failed" > /dev/kmsg; exit 1; }
chmod 644 $new/*; mkdir $to; chmod 755 $to; mv $new/boot?* $to; mv $new/boot.art $to       # last, as it says that this is done
rm -rf $new; before=; n=0
one() {
    name=${1##*/}; name=${name%.jar}
    /apex/com.android.art/bin/dex2oat64 --runtime-arg -Xms64m --runtime-arg -Xmx512m $common --boot-image=/system/framework/boot.art --dex-file=$1 --dex-location=$1 \
        --oat-file=$all/$name.odex "--class-loader-context=$2" -j$cores && chmod 644 $all/$name.*
}
case $SYSTEMSERVERCLASSPATH in "") exit;; esac
for j in $(echo $SYSTEMSERVERCLASSPATH | tr : ' '); do
    case $j in /system/*) one $j "PCL[$before]" & n=$((n + 1)); [ $((n % 3)) = 0 ] && wait;; esac
    before=$before${before:+:}$j
done
wait; echo "DEXOPT: done" > /dev/kmsg
