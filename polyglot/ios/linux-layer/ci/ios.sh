#!/bin/bash
# Builds the iPad test app (LxlTest.ipa) on a macOS runner: lxl + app/ for iphoneos arm64, the Linux root
# packed inside, ad-hoc signed (LiveContainer / sideloading sign it again).
# usage: ci/ios.sh ROOTFS_TAR_GZ OUTDIR
set -euo pipefail
cd "$(dirname "$0")/.."
TGZ=$1; OUT=$2
SDK=$(xcrun -sdk iphoneos --show-sdk-path)
CC="xcrun -sdk iphoneos clang -arch arm64 -miphoneos-version-min=16.0 -isysroot $SDK"
ci/capstone.sh "$OUT/capstone-ios" "$CC"
APP="$OUT/Payload/LxlTest.app"
rm -rf "$OUT/Payload"
mkdir -p "$APP"
BUILD=${LXL_BUILD:-dev}
FLAGS="-O2 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter -DLXL_NO_MAIN -DLXL_BUILD=\"$BUILD\" -I$OUT/capstone-ios/include"
mkdir -p "$OUT/obj"
OBJS=() FAILED=0
for f in app/main.m app/tests.c app/untar.c src/main.c src/code.c src/sys.c src/net.c src/events.c src/tty.c src/path.c src/mem.c src/mach.c src/jit.c src/entry.S; do
    o="$OUT/obj/$(basename "$f").o"
    extra=; [[ $f == *.m ]] && extra=-fobjc-arc
    $CC $FLAGS $extra -c "$f" -o "$o" || { echo "FAILED: $f"; FAILED=1; }   # every file, so one run shows all errors
    OBJS+=("$o")
done
[ $FAILED = 0 ] || exit 1
$CC -o "$APP/LxlTest" "${OBJS[@]}" "$OUT/capstone-ios/lib/libcapstone.a" -framework UIKit -framework Foundation -lz
sed "s/BUILD_NUMBER/${GITHUB_RUN_NUMBER:-1}/" app/Info.plist > "$APP/Info.plist"
plutil -lint "$APP/Info.plist"
cp "$TGZ" "$APP/rootfs.tar.gz"
codesign -f -s - --entitlements app/entitlements.plist "$APP"
rm -f "$OUT/LxlTest.ipa"
(cd "$OUT" && zip -qry -1 LxlTest.ipa Payload)
ls -la "$OUT/LxlTest.ipa"
