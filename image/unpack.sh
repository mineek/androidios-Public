#!/bin/sh
# unpack.sh SYSTEM.IMG OUT.tar: runs in a privileged Linux container. Writes the
# tree of a GSI with its APEXes flattened into /apex, as apexd would mount them.
set -e
img=$1; out=$2
apt-get update -qq >/dev/null
apt-get install -y -qq unzip python3 >/dev/null 2>&1
mkdir -p /m /t; mount -t tmpfs none /t; mkdir /t/z /t/root
mount -o ro,loop,noload "$img" /m
# Never used here: 32-bit code (iOS devices cannot run it) and virtual machines,
# of which the framework needs the Java side.
drop="com.android.apex.cts.shim com.android.compos"; java_only="com.android.virt"
tar c -C /m --xattrs --numeric-owner --exclude=./system/apex --exclude=./system/lib --exclude=./lost+found \
    --exclude=./system/bin/linker --exclude=./system/bin/app_process32 . | tar x -C /t/root --xattrs --numeric-owner
for a in /m/system/apex/*apex; do
    f=/t/z/a.apex
    case $a in *.capex) unzip -p "$a" original_apex > $f;; *) cp "$a" $f;; esac
    unzip -p $f apex_payload.img > /t/z/p.img
    mkdir -p /p; mount -o ro,loop /t/z/p.img /p
    # The name is in the manifest, a protobuf whose first field it is.
    name=$(python3 -I -c 'import sys;b=open("/p/apex_manifest.pb","rb").read();print(b[2:2+b[1]].decode())')
    case " $drop " in *" $name "*) ;; *)
        mkdir "/t/root/apex/$name"
        case " $java_only " in *" $name "*) also="--exclude=./bin --exclude=./lib64 --exclude=./etc/fs --exclude=./etc/*.img --exclude=./etc/microdroid* --exclude=./etc/*.bin --exclude=./app --exclude=./priv-app --exclude=./etc/init*";; *) also=;; esac
        tar c -C /p --xattrs --numeric-owner $also --exclude=./lib --exclude=./lost+found . | tar x -C "/t/root/apex/$name" --xattrs --numeric-owner
        mkdir -p /t/root/system/apex; python3 -I /i/lightapex.py $f "/t/root/system/apex/$name.apex"
        echo "$name $(du -sm "/t/root/apex/$name" | cut -f1) MB";;
    esac
    umount /p; rm $f /t/z/p.img
done
# What apexd tells the others, linkerconfig among them.
python3 -I - > /t/root/apex/apex-info-list.xml <<'P'
import os
def varint(b, i):
    v = s = 0
    while True:
        v |= (b[i] & 127) << s; s += 7; i += 1
        if b[i - 1] < 128: return v, i
print('<?xml version="1.0" encoding="utf-8"?>\n<apex-info-list>')
for d in sorted(os.listdir('/t/root/apex')):
    try: b = open(f'/t/root/apex/{d}/apex_manifest.pb', 'rb').read()
    except OSError: continue
    i, version = 0, 1
    while i < len(b):
        tag, i = varint(b, i)
        if tag & 7 == 2: n, i = varint(b, i); i += n
        else:
            v, i = varint(b, i)
            if tag >> 3 == 2: version = v
    path = f'/system/apex/{d}.apex'
    print(f'    <apex-info moduleName="{d}" modulePath="{path}" preinstalledModulePath="{path}" versionCode="{version}" versionName="" '
          'isFactory="true" isActive="true" lastUpdateMillis="0" provideSharedApexLibs="false" partition="SYSTEM"></apex-info>')
print('</apex-info-list>')
P
tar c -C /t/root --xattrs --numeric-owner --sort=name -f "$out" .
umount /m
