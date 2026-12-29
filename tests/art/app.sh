#!/system/bin/sh
# app.sh BOOT JAR ARGS: compile /mnt/JAR.jar against BOOT into /data/app/JAR.odex, and run it
boot=$1; jar=$2; shift 2
while read -r a name value; do export "$name=$value"; done < /mnt/classpath
export ANDROID_ROOT=/system ANDROID_DATA=/data ANDROID_ART_ROOT=/apex/com.android.art ANDROID_I18N_ROOT=/apex/com.android.i18n ANDROID_TZDATA_ROOT=/apex/com.android.tzdata
mkdir -p /data/app/oat/arm64; cp /mnt/$jar.jar /data/app/; chmod 444 /data/app/$jar.jar
/apex/com.android.art/bin/dex2oat64 --runtime-arg -Xms64m --runtime-arg -Xmx512m --runtime-arg -Xbootclasspath:$BOOTCLASSPATH --boot-image=$boot/boot.art --dex-file=/data/app/$jar.jar --dex-location=/data/app/$jar.jar \
  --oat-file=/data/app/oat/arm64/$jar.odex --instruction-set=arm64 --instruction-set-variant=generic --compiler-filter=speed --android-root=/system --avoid-storing-invocation --generate-mini-debug-info
exec /apex/com.android.art/bin/dalvikvm64 -Ximage:$boot/boot.art -Xusejit:false -cp /data/app/$jar.jar "$@"
