#!/bin/sh
# Xcode build phase: put the system image, the signed packs and the GPU driver in the app.
set -e
[ "$PLATFORM_NAME" = macosx ] && suffix= || suffix=-$PLATFORM_NAME
sys=$SRCROOT/build/system; packs=$sys/packs$suffix
app=$TARGET_BUILD_DIR/$UNLOCALIZED_RESOURCES_FOLDER_PATH; fw=$TARGET_BUILD_DIR/$FRAMEWORKS_FOLDER_PATH
if [ ! -f "$sys/android.lxar" ] || [ ! -d "$packs" ]; then echo "error: run tools/build.sh first; it makes the image"; exit 1; fi
mkdir -p "$fw" "$app"
for f in "$sys/android.lxar" "$packs/native.idx"; do [ "$app/$(basename "$f")" -nt "$f" ] || cp -c "$f" "$app/"; done
# Firmware parts of the user's own One UI image, from tools/oneui.sh. An app with them must stay private.
one=$SRCROOT/build/oneui-$PLATFORM_NAME.lxar
if [ -f "$one" ]; then [ "$app/oneui.lxar" -nt "$one" ] || cp -c "$one" "$app/oneui.lxar"; else rm -f "$app/oneui.lxar"; fi
for p in "$packs"/pack*.dylib "$SRCROOT/build/gpu/$PLATFORM_NAME/libvulkan_kosmickrisp.dylib"; do
    to=$fw/$(basename "$p")
    [ "$to" -nt "$p" ] && continue
    rm -f "$to"
    if [ "$PLATFORM_NAME" = macosx ]; then xcrun vtool -set-build-version maccatalyst 26.0 26.0 -replace -output "$to" "$p" 2>/dev/null
    else cp -c "$p" "$to"; fi
    codesign -f -s "${EXPANDED_CODE_SIGN_IDENTITY:--}" --timestamp=none "$to"
done
