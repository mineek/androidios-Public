#!/bin/bash
# device.sh sign|install: sign the built iOS app for development and install it.
#   P12=cert.p12 P12_PASSWORD=... PROFILE=dev.mobileprovision BUNDLE_ID=... DEVICE=udid
# The certificate only goes into a temporary keychain. BUNDLE_ID can differ from the
# profile's application identifier, which stays in the entitlements.
set -euo pipefail
cd "$(dirname "$0")/.."
src=${APP:-build/xcode/Build/Products/Release-iphoneos/Androidios.app}
out=build/device/Androidios.app

sign() {
    : "${P12:?}" "${P12_PASSWORD?}" "${PROFILE:?}" "${BUNDLE_ID:?}"
    local tmp secret identity prefix
    umask 077; tmp=$(mktemp -d); secret=$(uuidgen)
    # shellcheck disable=SC2064
    trap "security delete-keychain '$tmp/k.keychain-db' 2>/dev/null || true; rm -rf '$tmp'" EXIT
    security create-keychain -p "$secret" "$tmp/k.keychain-db"
    security set-keychain-settings -t 3600 "$tmp/k.keychain-db"
    security unlock-keychain -p "$secret" "$tmp/k.keychain-db"
    # macOS cannot import files with a SHA-256 MAC. Encode a private copy the old way.
    export P12_PASSWORD SECRET=$secret
    /usr/bin/openssl pkcs12 -in "$P12" -passin env:P12_PASSWORD -nodes -out "$tmp/id.pem" 2>/dev/null
    /usr/bin/openssl pkcs12 -export -in "$tmp/id.pem" -passout env:SECRET -out "$tmp/id.p12"
    security import "$tmp/id.p12" -k "$tmp/k.keychain-db" -P "$secret" -T /usr/bin/codesign >/dev/null
    security import app/AppleWWDRCAG3.cer -k "$tmp/k.keychain-db" >/dev/null 2>&1 || true
    security set-key-partition-list -S apple-tool:,apple: -s -k "$secret" "$tmp/k.keychain-db" >/dev/null
    identity=$(security find-identity -p codesigning "$tmp/k.keychain-db" | awk '/[0-9]+\) /{print $2; exit}')
    [ -n "$identity" ] || { echo "no signing identity in $P12" >&2; exit 1; }

    security cms -D -i "$PROFILE" > "$tmp/profile.plist"
    prefix() { plutil -extract "Entitlements.$1" raw "$tmp/profile.plist"; }
    cp app/androidios.entitlements "$tmp/ent.plist"
    plutil -replace application-identifier -string "$(prefix application-identifier)" "$tmp/ent.plist"
    plutil -insert 'com\.apple\.developer\.team-identifier' -string "$(plutil -extract TeamIdentifier.0 raw "$tmp/profile.plist")" "$tmp/ent.plist"
    plutil -insert get-task-allow -bool "$(prefix get-task-allow)" "$tmp/ent.plist"

    umask 022; mkdir -p build/device; rm -rf "$out"; cp -Rc "$src" "$out"
    plutil -replace CFBundleIdentifier -string "$BUNDLE_ID" "$out/Info.plist"
    cp "$PROFILE" "$out/embedded.mobileprovision"
    # Unchanged libraries keep their signature between builds.
    local cache=build/device/signed lib done
    mkdir -p "$cache"
    for lib in "$out"/Frameworks/*.dylib; do
        done=$cache/$(basename "$lib")
        if [ "$(cat "$done.id" 2>/dev/null)" != "$identity $(stat -f '%z %m' "$src/Frameworks/$(basename "$lib")")" ]; then
            cp -c "$lib" "$done.tmp"
            codesign -f -s "$identity" --keychain "$tmp/k.keychain-db" --timestamp=none "$done.tmp"
            mv "$done.tmp" "$done"
            echo "$identity $(stat -f '%z %m' "$src/Frameworks/$(basename "$lib")")" > "$done.id"
        fi
        cp -c "$done" "$lib"
    done
    codesign -f -s "$identity" --keychain "$tmp/k.keychain-db" --timestamp=none --entitlements "$tmp/ent.plist" --generate-entitlement-der "$out"
    codesign --verify --deep --strict "$out"
    echo "$out"
}

case ${1:-} in
    sign) sign ;;
    install) xcrun devicectl device install app --device "${DEVICE:?}" "$out" ;;
    *) echo "usage: $0 sign|install" >&2; exit 2 ;;
esac
