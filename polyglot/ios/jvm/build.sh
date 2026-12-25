#!/bin/bash
# Builds OpenJDK's server JVM (libjvm.so) for Linux arm64 with register x18 reserved, from Debian's own source
# package of the exact version Debian 13 ships, so it fits Debian's JDK. Why: Linux HotSpot's compilers use x18
# as a scratch register; iOS and macOS clear x18 on thread switches, and lxl cannot rewrite code the JVM
# generates at run time. HotSpot's macOS/Windows builds reserve x18 (R18_RESERVED); this turns that on for Linux:
# for the C++ code (interpreter, C1, stubs) in globalDefinitions_aarch64.hpp and for C2, whose register masks adlc
# makes from aarch64.ad with its own #ifdef (the make file passes -DR18_RESERVED to adlc for macOS/Windows only;
# without it C2 allocated x18, which only failed on Apple: qemu keeps x18). Release r18 had only the first part.
# Runs as root in a debian:trixie arm64 container (.github/workflows/polyglot-jvm.yml). Output in $OUT:
# libjvm-r18.tar.gz (lib/server/libjvm.so + CDS archives made with it) and version.txt.
# Docs: polyglot/ios/docs/jvm.md
set -euxo pipefail
OUT=${OUT:-$PWD/out}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"
cat > /etc/apt/sources.list.d/src.sources <<'SRC'
Types: deb deb-src
URIs: http://deb.debian.org/debian
Suites: trixie trixie-updates
Components: main
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg

Types: deb deb-src
URIs: http://security.debian.org/debian-security
Suites: trixie-security
Components: main
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg
SRC
rm -f /etc/apt/sources.list.d/debian.sources
apt-get update
DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
  dpkg-dev openjdk-25-jdk-headless build-essential autoconf zip unzip file ca-certificates patch \
  libasound2-dev libcups2-dev libfontconfig-dev libfreetype-dev libx11-dev libxext-dev libxrender-dev \
  libxrandr-dev libxtst-dev libxt-dev libpcsclite-dev
VER=$(dpkg-query -W -f '${Version}' openjdk-25-jre-headless)
JH=/usr/lib/jvm/java-25-openjdk-arm64
mkdir -p /src && cd /src
apt-get source --download-only "openjdk-25=$VER"
dpkg-source -x openjdk-25_*.dsc jdk
cd jdk
patch -p1 < "$HERE/r18-reserved.patch"
grep -n "R18_RESERVED" src/hotspot/cpu/aarch64/globalDefinitions_aarch64.hpp
grep -n "DR18_RESERVED   # polyglot" make/hotspot/gensrc/GensrcAdlc.gmk
UPSTREAM=$(sed -n 's/^JAVA_RUNTIME_VERSION="\(.*\)"/\1/p' $JH/release)
bash configure --with-jvm-variants=server --with-boot-jdk=$JH --with-debug-level=release \
  --with-native-debug-symbols=none --disable-warnings-as-errors --enable-headless-only --with-pcsclite=system \
  --with-version-string="${UPSTREAM%%-*}-polyglot-r18.2"
make hotspot JOBS="$(nproc)"
find build -name libjvm.so -not -path '*gtest*' -exec ls -la {} +
SO=$(find build -name libjvm.so -not -path '*gtest*' -path '*modules_libs*' | head -1)
[ -n "$SO" ] || SO=$(find build -name libjvm.so -not -path '*gtest*' | head -1)
strip --strip-unneeded "$SO"
cp "$SO" "$JH/lib/server/libjvm.so"
java -server -version 2>&1 | tee "$OUT/version.txt"
grep -q polyglot-r18.2 "$OUT/version.txt"
rm -f $JH/lib/server/classes*.jsa
java -server -Xshare:dump -XX:SharedArchiveFile=$JH/lib/server/classes.jsa
java -server -XX:-UseCompressedOops -Xshare:dump -XX:SharedArchiveFile=$JH/lib/server/classes_nocoops.jsa
java -server -Xshare:on -version
echo "debian-package $VER" >> "$OUT/version.txt"
tar -C $JH -czf "$OUT/libjvm-r18.tar.gz" lib/server/libjvm.so lib/server/classes.jsa lib/server/classes_nocoops.jsa
cp "$HERE/r18-reserved.patch" "$OUT/"
ls -la "$OUT"
