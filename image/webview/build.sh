#!/bin/sh
# build.sh: our WebView, into build/webview/root, in place of the image's. Compile with
# image/art/aot.sh webview afterwards.
set -e
here=$(cd "$(dirname "$0")" && pwd); cd "$here/../.."
sdk=build/sdk/android-36/android.jar; bt=$(echo build/sdk/bt/*)
if [ -d build/sdk/jdk/Contents/Home ]; then export JAVA_HOME="$PWD/build/sdk/jdk/Contents/Home"; fi
if [ -n "$JAVA_HOME" ]; then PATH=$JAVA_HOME/bin:$PATH; fi
out=build/webview; apk=$out/root/system/product/app/IosWebView/IosWebView.apk
rm -rf $out/gen $out/classes $out/root; mkdir -p $out/gen/android/webkit $out/gen/com/android/webview/chromium $out/classes $(dirname $apk)
for f in WebViewProvider WebViewFactoryProvider; do sed 's/WebView\.PrivateAccess/WebView$PrivateAccess/' build/src/webkit/$f.java | grep -v '@SystemApi\|@SuppressLint\|import android.annotation\|DataFormat;' |
    sed -E 's/@(NonNull|Nullable|DataFormat)//g' > $out/gen/android/webkit/$f.java; done
python3 -I $here/generate.py build/src/webkit $out/gen
javac -nowarn -Xlint:none --release 17 -cp $sdk -d $out/classes $(find $here/stubs $here/src $out/gen -name '*.java')
(cd $out/classes && find com -name '*.class') | sed "s|^|$out/classes/|" > $out/list
$bt/d8 --release --min-api 36 --lib $sdk --classpath $out/classes --output $out @$out/list
$bt/aapt2 link -I build/system/root/data/system/framework/framework-res.apk --manifest $here/AndroidManifest.xml -o $out/plain.apk
(cd $out && zip -q0 plain.apk classes.dex && cd - > /dev/null)
$bt/zipalign -f 4 $out/plain.apk $out/aligned.apk
[ -f build/java/key ] || keytool -genkeypair -keystore build/java/key -storepass android -alias key -keyalg RSA -keysize 2048 -validity 10000 -dname CN=androidios 2>/dev/null
$bt/apksigner sign --ks build/java/key --ks-pass pass:android --out $apk $out/aligned.apk
rm -f $apk.idsig; ls -l $apk
