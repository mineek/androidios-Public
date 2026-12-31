#!/bin/sh
# update.sh: put our overlays (image/java/build.sh overlays) and image/overlay into an image that is built already, build/system/android.lxar,
# without building it again. For what the Mac or iPhone has to run as native code, use tools/repack.sh.
set -e
cd "$(dirname "$0")/.."; sys=build/system; work=$sys/update
[ ! -d $sys/root ] || { echo "$sys/root is there: use image/assemble.sh" >&2; exit 1; }
image/java/build.sh overlays
rm -rf $work; mkdir -p $work/new/data
cc -O2 -Wall -o $sys/mkarchive tools/mkarchive.c app/Archive.c -lcompression
$sys/mkarchive -x $sys/android.lxar $work/old meta.db 2>/dev/null
cp $work/old/meta.db $work/new/
cp -R image/overlay/vendor $work/new/data/
(cd build/java/root && tar cf - vendor) | tar xf - -C $work/new/data
find $work -name .DS_Store -delete
for f in $(cd $work/new/data && find vendor -type f); do
    # Owned by root, and readable: struct ish_stat has mode, uid, gid and device.
    sqlite3 $work/new/meta.db "begin; insert into stats (stat) select x'a4810000000000000000000000000000' where not exists (select 1 from paths where path = cast('/$f' as blob));
        insert or ignore into paths values (cast('/$f' as blob), (select max(inode) from stats)); commit;"
done
sqlite3 $work/new/meta.db 'pragma wal_checkpoint(truncate); pragma journal_mode=delete;' >/dev/null
rm -f $work/new/meta.db-*
cp -c $sys/android.lxar $work/android.lxar
$sys/mkarchive -u $work/android.lxar $work/new
mv $work/android.lxar $sys/android.lxar
rm -rf $work
# The packs are still the ones that go with it.
touch $sys/packs/native.idx $sys/packs-iphoneos/native.idx 2>/dev/null || true
sleep 1; touch $sys/android.lxar
