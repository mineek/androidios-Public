#!/system/bin/sh
# native.sh -cp JAR CLASS: run a jar in our own runtime, with the image's boot image and without a JIT. Compile it first (compile.sh in image/art/chroot.sh);
# LX_LATE=DIR then translates it. Needs /linkerconfig, which init or linkerconfig --target /linkerconfig makes.
while read -r a name value; do export "$name=$value"; done < /mnt/classpath
export ANDROID_ROOT=/system ANDROID_DATA=/data ANDROID_ART_ROOT=/apex/com.android.art ANDROID_I18N_ROOT=/apex/com.android.i18n ANDROID_TZDATA_ROOT=/apex/com.android.tzdata
exec /apex/com.android.art/bin/dalvikvm64 -Ximage:/system/framework/boot.art -Xusejit:false "$@"
