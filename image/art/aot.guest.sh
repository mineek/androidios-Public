#!/system/bin/sh
# aot.guest.sh [PATTERN]: runs in chroot.sh for aot.sh, which see. Writes the tree /data/aot. With PATTERN, only the files it matches.
out=/data/aot; only=${1:-}
/apex/com.android.sdkext/bin/derive_classpath /data/classpath || exit 1
while read -r a name value; do export "$name=$value"; done < /data/classpath
[ -n "$BOOTCLASSPATH" ] && [ -n "$SYSTEMSERVERCLASSPATH" ] || { echo "Missing Android classpaths" >&2; exit 1; }
export ANDROID_ROOT=/system ANDROID_DATA=/data ANDROID_ART_ROOT=/apex/com.android.art ANDROID_I18N_ROOT=/apex/com.android.i18n ANDROID_TZDATA_ROOT=/apex/com.android.tzdata
# As fast as the oldest iPhone that can run this app allows, an A14: with atomics, fp16 and dot products.
common="--runtime-arg -Xbootclasspath:$BOOTCLASSPATH --instruction-set=arm64 --instruction-set-variant=cortex-a76 --compiler-filter=speed --android-root=/system
    --avoid-storing-invocation --generate-mini-debug-info --generate-build-id"
boot=$out/system/framework/boot.art
rm -rf $out/system/product/app/webview          # the GSI's own, which is not used
if [ -z "$only" ]; then
    rm -rf $out; mkdir -p $out/system/framework/arm64
    set --; for j in $(echo $BOOTCLASSPATH | tr : ' '); do set -- "$@" --dex-file=$j --dex-location=$j; done
    dex2oat=/apex/com.android.art/bin/dex2oat64
    $dex2oat --runtime-arg -Xms512m --runtime-arg -Xmx512m $common --image=$out/system/framework/arm64/boot.art --oat-file=$out/system/framework/arm64/boot.oat \
        --base=0x02000000 --no-inline-from=core-oj.jar -j$(nproc) "$@" || exit 1
fi
# FILE CONTEXT: FILE next to itself, as installd would have it.
compile() {
    name=${1##*/}; name=${name%.*}; dir=$out${1%/*}/oat/arm64; mkdir -p $dir
    /apex/com.android.art/bin/dex2oat64 --runtime-arg -Xms64m --runtime-arg -Xmx512m $common --boot-image=$boot --dex-file=$1 --dex-location=$1 \
        --oat-file=$dir/$name.odex "--class-loader-context=$2" -j2 || echo "FAILED $1"
}
{
    before=
    for j in $(echo $SYSTEMSERVERCLASSPATH | tr : ' '); do echo "$j PCL[$before]"; before=$before${before:+:}$j; done
    for j in $(echo $STANDALONE_SYSTEMSERVER_JARS | tr : ' '); do echo "$j PCL[];PCL[$before]"; done
    for j in $(find /system /apex -name '*.jar' -o -name '*.apk'); do
        case ":$BOOTCLASSPATH:$SYSTEMSERVERCLASSPATH:$STANDALONE_SYSTEMSERVER_JARS:" in *:$j:*) continue;; esac
        unzip -l $j 2>/dev/null | grep -q classes.dex || continue
        name=${j##*/}                      # the libraries it is loaded with, if it has any: see contexts.sh
        context=$(grep -F "${j%/*}/oat/arm64/${name%.*}.odex " /mnt/contexts.txt); context=${context#* }
        echo "$j ${context:-PCL[]}"
    done
} | grep -- "$only" > /data/aot.list
n=0
while read -r file context; do
    compile $file "$context" & n=$((n + 1)); [ $((n % 6)) = 0 ] && wait
done < /data/aot.list
wait
find $out -name '*.vdex' -o -name '*.oat' -o -name '*.odex' -o -name '*.art' | xargs du -kc | tail -1
