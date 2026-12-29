#!/system/bin/sh
export ANDROID_ROOT=/system ANDROID_DATA=/data ANDROID_ART_ROOT=/apex/com.android.art ANDROID_I18N_ROOT=/apex/com.android.i18n ANDROID_TZDATA_ROOT=/apex/com.android.tzdata
while read -r a name value; do export "$name=$value"; done < /mnt/classpath
exec /apex/com.android.art/bin/${VM:-dalvikvm64} "$@"
