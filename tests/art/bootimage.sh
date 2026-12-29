#!/system/bin/sh
# bootimage.sh OUT ARGS: compile the boot class path into OUT/arm64/boot.*
out=$1; shift
while read -r a name value; do export "$name=$value"; done < /mnt/classpath
export ANDROID_ROOT=/system ANDROID_DATA=/data ANDROID_ART_ROOT=/apex/com.android.art ANDROID_I18N_ROOT=/apex/com.android.i18n ANDROID_TZDATA_ROOT=/apex/com.android.tzdata
mkdir -p $out/arm64; rm -f $out/arm64/*
for j in $(echo $BOOTCLASSPATH | tr : ' '); do set -- "$@" --dex-file=$j --dex-location=$j; done
exec ${D2O:-/apex/com.android.art/bin/dex2oat64} --runtime-arg -Xms512m --runtime-arg -Xmx1g --runtime-arg -Xbootclasspath:$BOOTCLASSPATH \
    --image=$out/arm64/boot.art --oat-file=$out/arm64/boot.oat --base=0x02000000 --instruction-set=arm64 --instruction-set-variant=generic \
    --compiler-filter=speed --android-root=/system --no-inline-from=core-oj.jar --generate-mini-debug-info --generate-build-id --avoid-storing-invocation \
    -j$(nproc) "$@"
