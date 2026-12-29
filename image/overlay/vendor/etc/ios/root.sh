# root.sh STAGE: starts Magisk (github.com/topjohnwu/Magisk), which comes with the app, if the system is rooted:
# the app's menu makes the links in /system/bin for that (gsi_root in app/Gsi.c). Magisk usually gets into
# the system through the boot image. There is none here, so this does what its scripts/avd_setup.sh does.
from=/vendor/etc/ios/magisk; to=/data/adb/magisk; export MAGISKTMP=/sbin PATH=/sbin:$PATH
umask 022; [ -L /cache ] && mkdir -p /data/cache                 # for its log
case $1 in
post-fs-data)
    rm -rf /sbin
    if [ ! -L /system/bin/su ]; then
        [ -f /data/adb/.ios-app ] && setprop ro.ios.root 0
        exit
    fi
    mkdir -m 755 /sbin; mkdir -p /sbin/.magisk/device /sbin/.magisk/worker $to /data/adb/modules /data/adb/post-fs-data.d /data/adb/service.d
    chmod 700 /data/adb; touch /sbin/.magisk/config
    # The app replaces these when it updates itself.
    [ -f $to/util_functions.sh ] && [ $to/util_functions.sh -nt $from/util_functions.sh ] || { cp $from/* $to; rm -f $to/Magisk.apk; chmod 755 $to/*; }
    cp $to/magisk $to/magiskpolicy /sbin; chmod 755 /sbin/magisk /sbin/magiskpolicy
    ln -s ./magisk /sbin/su; ln -s ./magisk /sbin/resetprop; ln -s ./magiskpolicy /sbin/supolicy
    mknod /sbin/.magisk/device/preinit b 259 1             # the app looks whether there is one
    setprop ro.ios.root 1
    # Zygisk needs to get into the zygote with ptrace and its own native bridge, and nothing starts then.
    /sbin/magisk --daemon
    /sbin/magisk --sqlite "replace into settings (key, value) values ('zygisk', 0)"
    /sbin/magisk --post-fs-data
    ;;
service) /sbin/magisk --service;;
boot-complete)
    /sbin/magisk --boot-complete
    if [ ! -f /data/adb/.ios-app ]; then
        cp $from/Magisk.apk /data/local/tmp/magisk.apk; chmod 644 /data/local/tmp/magisk.apk
        pm install -r -g /data/local/tmp/magisk.apk && touch /data/adb/.ios-app
        rm /data/local/tmp/magisk.apk
    fi
    ;;
gone) pm uninstall com.topjohnwu.magisk; rm -f /data/adb/.ios-app;;       # no longer rooted
esac
