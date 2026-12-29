#!/system/bin/sh
# compile.sh JAR: in the chroot, compile /mnt/JAR.jar to /mnt/oat/arm64/JAR.odex against the image's boot image
while read -r a name value; do export "$name=$value"; done < /mnt/classpath
export ANDROID_ROOT=/system ANDROID_DATA=/data ANDROID_ART_ROOT=/apex/com.android.art ANDROID_I18N_ROOT=/apex/com.android.i18n ANDROID_TZDATA_ROOT=/apex/com.android.tzdata
mkdir -p /data/x
/apex/com.android.art/bin/dex2oat64 --runtime-arg -Xmx512m --runtime-arg -Xbootclasspath:$BOOTCLASSPATH --boot-image=/data/aot/system/framework/boot.art --dex-file=/mnt/$1.jar --dex-location=/mnt/$1.jar \
  --oat-file=/data/x/$1.odex --instruction-set=arm64 --instruction-set-variant=cortex-a76 --compiler-filter=speed --android-root=/system --avoid-storing-invocation --generate-mini-debug-info --generate-build-id
cp /data/x/$1.* /mnt/oat/arm64/
