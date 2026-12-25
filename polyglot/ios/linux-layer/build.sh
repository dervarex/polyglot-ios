#!/bin/sh
# Build lxl, lxl-probe and lxl-tests (the iPad test sequence as a command) for this machine: macOS arm64, or
# Linux arm64 (test build). CC can be set, e.g. CC="zig cc -target aarch64-macos" or CC=aarch64-linux-gnu-gcc.
# CAPSTONE=dir with include/ and lib/libcapstone.a (default: build it with ci/capstone.sh into $OUT/capstone).
# ZLIB="-I... path/libz.a" if zlib is not the system's (-lz).
set -e
cd "$(dirname "$0")"
CC=${CC:-cc}
OUT=${OUT:-build}
mkdir -p "$OUT"
FLAGS="-O2 -g -Wall -Wextra -Wno-unused-parameter -std=gnu11 -DLXL_BUILD=\"${LXL_BUILD:-dev}\""
if [ -z "${CAPSTONE:-}" ]; then CAPSTONE="$OUT/capstone"; ci/capstone.sh "$CAPSTONE" "$CC"; fi
CS="-I$CAPSTONE/include $CAPSTONE/lib/libcapstone.a"
LXL="src/code.c src/sys.c src/net.c src/events.c src/tty.c src/path.c src/mem.c src/mach.c src/jit.c src/entry.S"
$CC $FLAGS -o "$OUT/lxl" src/main.c $LXL $CS -lpthread
$CC $FLAGS -o "$OUT/lxl-probe" src/probe.c src/probe_asm.S -lpthread
$CC $FLAGS -DLXL_NO_MAIN -o "$OUT/lxl-tests" app/tests-cli.c app/tests.c app/untar.c src/main.c $LXL $CS ${ZLIB:--lz} -lpthread
$CC $FLAGS -DLXL_NO_MAIN -o "$OUT/lxl-session" test/session.c src/main.c $LXL $CS -lpthread
