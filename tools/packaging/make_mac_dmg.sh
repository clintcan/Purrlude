#!/usr/bin/env bash
# Makes Purrlude's macOS disk image from a Release build: signed with a Developer ID,
# notarised by Apple and stapled, so it opens on other Macs without a warning:
#
#     tools/packaging/make_mac_dmg.sh build/Purrlude_artefacts/Release out/
#
# The DMG holds Purrlude.app, an Applications shortcut to drag it onto, and LICENSE.txt. The
# model for separating instruments isn't included (development builds copy it into the app;
# the app downloads it when asked, and its weights are for scientific use only).
#
# The app and its libraries are signed with the hardened runtime and Purrlude.entitlements
# (recording, third-party plugins), then the DMG is signed, notarised and stapled.
#
# Needs, once per Mac:
# - a "Developer ID Application" certificate in the keychain (PURRLUDE_SIGN_ID picks one
#   when there are several);
# - notarytool credentials saved under the profile PURRLUDE_NOTARY_PROFILE (default
#   purrlude-notary), with an app-specific password from account.apple.com:
#       xcrun notarytool store-credentials purrlude-notary --apple-id <Apple ID> --team-id <team>
#
# PURRLUDE_NOTARIZE=0 skips notarising (the DMG is then signed but warns on other Macs).
set -euo pipefail

[[ $# -eq 2 ]] || { echo "Usage: $0 <build folder> <output folder>" >&2; exit 1; }
build=$(cd "$1" && pwd)
out=$(mkdir -p "$2" && cd "$2" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

[[ -d "$build/Purrlude.app" ]] || { echo "No Purrlude.app in $build" >&2; exit 1; }
version=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$build/Purrlude.app/Contents/Info.plist")
arch=$(lipo -archs "$build/Purrlude.app/Contents/MacOS/Purrlude" | tr ' ' '-')
[[ "$arch" == "arm64-x86_64" || "$arch" == "x86_64-arm64" ]] && arch=universal

identity=${PURRLUDE_SIGN_ID:-}
if [[ -z "$identity" ]]; then
    identity=$(security find-identity -v -p codesigning | sed -nE 's/.*"(Developer ID Application: [^"]+)".*/\1/p' | head -1)
    [[ -n "$identity" ]] || { echo "No Developer ID Application certificate in the keychain" >&2; exit 1; }
fi
profile=${PURRLUDE_NOTARY_PROFILE:-purrlude-notary}
echo "Signing Purrlude $version ($arch) as $identity"

stage="$work/Purrlude $version"
mkdir "$stage"
app="$stage/Purrlude.app"
ditto "$build/Purrlude.app" "$app"
rm -rf "$app/Contents/Resources/models"
xattr -cr "$app"

# Everything inside first (libraries, then any helper executables), the app last.
while IFS= read -r -d '' f; do
    if [[ "$f" != "$app/Contents/MacOS/Purrlude" ]] && file -b "$f" | grep -q Mach-O; then
        codesign --force --timestamp --options runtime -s "$identity" "$f"
    fi
done < <(find "$app/Contents" -type f \( -name '*.dylib' -o -perm -u+x \) -print0)
codesign --force --timestamp --options runtime --entitlements "$here/Purrlude.entitlements" \
    -s "$identity" "$app"
codesign --verify --deep --strict "$app"

ln -s /Applications "$stage/Applications"
cp "$root/LICENSE" "$stage/LICENSE.txt"
dmg="$out/Purrlude-$version-macOS-$arch.dmg"
rm -f "$dmg"
hdiutil create -quiet -volname "Purrlude $version" -srcfolder "$stage" -fs HFS+ \
    -format UDZO -imagekey zlib-level=9 "$dmg"
codesign --timestamp -s "$identity" "$dmg"

if [[ "${PURRLUDE_NOTARIZE:-1}" != 0 ]]; then
    echo "Notarising (usually a few minutes)..."
    result=$(xcrun notarytool submit "$dmg" --keychain-profile "$profile" --wait)
    echo "$result" | tail -2
    if ! grep -q 'status: Accepted' <<<"$result"; then
        id=$(sed -nE 's/^ *id: ([0-9a-f-]+).*/\1/p' <<<"$result" | head -1)
        [[ -n "$id" ]] && xcrun notarytool log "$id" --keychain-profile "$profile" >&2
        exit 1
    fi
    xcrun stapler staple -q "$dmg"
    spctl -a -t open --context context:primary-signature "$dmg"
fi

echo "$dmg"
shasum -a 256 "$dmg"
