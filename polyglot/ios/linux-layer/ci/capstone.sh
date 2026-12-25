#!/bin/sh
# Builds Capstone (AArch64 only) as a static library from Debian's source tarball.
# usage: ci/capstone.sh OUTDIR "CC and flags"   -> OUTDIR/include/capstone/*.h, OUTDIR/lib/libcapstone.a
set -eu
OUT=$1; CCX=$2
VER=5.0.7
SHA=6427a724726d161d1e05fb49fff8cd0064f67836c04ffca3c11d6d859e719caa
[ -f "$OUT/lib/libcapstone.a" ] && exit 0
mkdir -p "$OUT/src" "$OUT/lib" "$OUT/include" "$OUT/obj"
T="$OUT/src/capstone_$VER.orig.tar.gz"
[ -f "$T" ] || curl -sSfL -o "$T" "https://deb.debian.org/debian/pool/main/c/capstone/capstone_$VER.orig.tar.gz"
echo "$SHA  $T" | shasum -a 256 -c - >/dev/null
tar -C "$OUT/src" -xzf "$T"
D="$OUT/src/capstone-$VER"
for f in cs.c Mapping.c MCInst.c MCInstrDesc.c MCRegisterInfo.c SStream.c utils.c \
         arch/AArch64/AArch64BaseInfo.c arch/AArch64/AArch64Disassembler.c arch/AArch64/AArch64InstPrinter.c \
         arch/AArch64/AArch64Mapping.c arch/AArch64/AArch64Module.c; do
    $CCX -O2 -w -DCAPSTONE_HAS_ARM64 -DCAPSTONE_USE_SYS_DYN_MEM -I"$D/include" -c "$D/$f" -o "$OUT/obj/$(basename "$f" .c).o"
done
rm -f "$OUT/lib/libcapstone.a"
ar rcs "$OUT/lib/libcapstone.a" "$OUT"/obj/*.o
cp -R "$D/include/capstone" "$OUT/include/"
