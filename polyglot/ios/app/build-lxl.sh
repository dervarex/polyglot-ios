#!/bin/bash
# Builds what the Xcode project links and bundles but cannot build itself (macOS, Xcode):
#   build/lxl-iphoneos/liblxl.a, build/lxl-iphonesimulator/liblxl.a   lxl + untar + Capstone, one static library each
#   build/guest-bin/{dpkg-deb,python-launcher}                         Linux arm64 helpers copied into Debian (zig cc)
# usage: ./build-lxl.sh   (BUILD=<short sha> for lxl's version string)
set -euo pipefail
cd "$(dirname "$0")"
L=../linux-layer
BUILD=${BUILD:-dev}
for sdk in iphoneos iphonesimulator; do
    OUT=build/lxl-$sdk
    SYS=$(xcrun -sdk $sdk --show-sdk-path)
    if [ $sdk = iphoneos ]; then T=arm64-apple-ios26.0; else T=arm64-apple-ios26.0-simulator; fi
    CC="xcrun -sdk $sdk clang -target $T -isysroot $SYS"
    $L/ci/capstone.sh "$OUT/capstone" "$CC"
    mkdir -p "$OUT/obj"
    FLAGS="-O2 -g -std=gnu11 -Wall -Wno-unused-parameter -DLXL_NO_MAIN -DLXL_BUILD=\"$BUILD\" -I$OUT/capstone/include"
    objs=()
    for f in $L/src/main.c $L/src/code.c $L/src/sys.c $L/src/net.c $L/src/events.c $L/src/tty.c $L/src/path.c $L/src/mem.c $L/src/mach.c $L/src/jit.c $L/src/entry.S $L/app/untar.c; do
        o="$OUT/obj/$(basename "$f").o"
        $CC $FLAGS -c "$f" -o "$o"
        objs+=("$o")
    done
    rm -f "$OUT/liblxl.a"
    libtool -static -o "$OUT/liblxl.a" "${objs[@]}" "$OUT/capstone/lib/libcapstone.a" 2>&1 | grep -v "has no symbols" || true
    ls -la "$OUT/liblxl.a"
done
if [ ! -x build/guest-bin/python-launcher ] || [ ../guest/python-launcher.c -nt build/guest-bin/python-launcher ] || [ ../guest/dpkg-deb.c -nt build/guest-bin/dpkg-deb ]; then
    [ -d build/venv ] || { python3 -m venv build/venv && build/venv/bin/pip -q install ziglang; }
    mkdir -p build/guest-bin
    ZIG="build/venv/bin/python -m ziglang cc -target aarch64-linux-gnu.2.36 -O2 -fPIE -pie"
    $ZIG -o build/guest-bin/dpkg-deb ../guest/dpkg-deb.c -ldl
    $ZIG -o build/guest-bin/python-launcher ../guest/python-launcher.c -ldl
fi
ls -la build/guest-bin
