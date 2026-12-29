#!/bin/sh
# build.sh: our Java code, into build/java/root: ios-services.jar, which system_server loads after its own
# services.jar, and the overlay that has it started. Compile with image/art/aot.sh afterwards.
set -e
here=$(cd "$(dirname "$0")" && pwd); top=$here/../..; cd "$top"
sdk=build/sdk/android-36/android.jar; bt=$(echo build/sdk/bt/*)
if [ -d build/sdk/jdk/Contents/Home ]; then export JAVA_HOME="$PWD/build/sdk/jdk/Contents/Home"; fi
if [ -n "$JAVA_HOME" ]; then PATH=$JAVA_HOME/bin:$PATH; fi
out=build/java; root=$out/root/system; rm -rf $out/classes $out/root; mkdir -p $out/classes $root/framework $root/etc/classpaths $out/root/vendor/overlay
javac -nowarn --release 17 -cp $sdk -d $out/classes $(find $here/stubs -name '*.java') $here/*.java
(cd $out/classes && find com/androidios -name '*.class') | sed "s|^|$out/classes/|" > $out/list
$bt/d8 --release --min-api 36 --lib $sdk --classpath $out/classes --output $root/framework/ios-services.jar @$out/list
# The list of jars of system_server, a protobuf: an entry has its path (1) and what kind it is (2).
python3 -I - "$root/etc/classpaths/systemserverclasspath.pb" <<'P'
import subprocess, sys
old = subprocess.run(['tar', 'xOf', 'build/gsi/out/root.tar', './system/etc/classpaths/systemserverclasspath.pb'], capture_output=True, check=True).stdout
path = b'/system/framework/ios-services.jar'; jar = b'\n' + bytes([len(path)]) + path + b'\x10\x02'
open(sys.argv[1], 'wb').write(old + b'\n' + bytes([len(jar)]) + jar)
P
# Android wants a signature on every package, but trusts those of the image whatever it is.
[ -f $out/key ] || keytool -genkeypair -keystore $out/key -storepass android -alias key -keyalg RSA -keysize 2048 -validity 10000 -dname CN=androidios 2>/dev/null
$bt/aapt2 compile --dir $here/overlay/res -o $out/res.zip
$bt/aapt2 link -I build/system/root/data/system/framework/framework-res.apk --manifest $here/overlay/AndroidManifest.xml -o $out/overlay.apk $out/res.zip
$bt/apksigner sign --ks $out/key --ks-pass pass:android --out $out/root/vendor/overlay/IosOverlay.apk $out/overlay.apk
rm -f $out/root/vendor/overlay/*.idsig; find $out/root -type f | xargs ls -l
