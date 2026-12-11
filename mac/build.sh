#!/bin/bash
# Builds mac/build/kumowall.app: a universal (Apple silicon + Intel), fully optimized, stripped,
# signed app. Needs the Xcode command line tools (xcode-select --install) on macOS 13 or newer.
#
#   ARCHS=arm64 mac/build.sh        build for one architecture only (smaller, slightly faster to build)
#   KUMOWALL_SIGN_ID="Developer ID Application: ..." mac/build.sh
#                                   sign with your certificate (hardened runtime + timestamp, ready
#                                   to notarize) instead of the default ad-hoc signature
set -euo pipefail
cd "$(dirname "$0")"

ARCHS="${ARCHS:-arm64 x86_64}"
MIN_OS=13.0
VERSION=$(sed -n 's/.*KUMOWALL_VERSION_STR *"\(.*\)".*/\1/p' ../src/version.h)
SDK=$(xcrun --sdk macosx --show-sdk-path)
APP=build/kumowall.app

rm -rf build
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"

# -O + whole-module optimization: the whole program is optimized as one unit (inlining and
# devirtualization across everything). -gnone: no debug info. -dead_strip: drop unused code.
for arch in $ARCHS; do
    xcrun swiftc kumowall.swift -o "build/kumowall-$arch" \
        -sdk "$SDK" -target "$arch-apple-macos$MIN_OS" -swift-version 5 -parse-as-library \
        -O -whole-module-optimization -gnone \
        -Xlinker -dead_strip -Xlinker -dead_strip_dylibs
done
lipo -create build/kumowall-* -output "$APP/Contents/MacOS/kumowall"
rm -f build/kumowall-*
strip -x "$APP/Contents/MacOS/kumowall"   # local symbols aren't needed at run time

sed "s/@VERSION@/$VERSION/g" Info.plist > "$APP/Contents/Info.plist"
printf 'APPL????' > "$APP/Contents/PkgInfo"
if [ -f ../assets/clouds.mp4 ]; then cp ../assets/clouds.mp4 "$APP/Contents/Resources/"; fi

# Apple silicon refuses to run unsigned code, so always sign; ad-hoc ("-") if no identity is given.
if [ -n "${KUMOWALL_SIGN_ID:-}" ]; then
    codesign --force --options runtime --timestamp --sign "$KUMOWALL_SIGN_ID" "$APP"
else
    codesign --force --sign - "$APP"
fi
codesign --verify --strict "$APP"

echo "Built $APP ($VERSION, $ARCHS): $(du -sh "$APP" | cut -f1)"
