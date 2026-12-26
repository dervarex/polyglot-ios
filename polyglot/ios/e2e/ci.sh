#!/bin/bash
# GitHub macOS arm64 runner: the iPad's language installs end to end through lxl (see ../docs/testing.md).
# Builds lxl and the guest helpers, then e2e.py on a case-sensitive volume (iOS file systems are case-sensitive,
# macOS's is not: Debian has files that differ only in case, e.g. linux-libc-dev's netfilter headers).
# usage: e2e/ci.sh [--only python,rust] [--plan [--session]]
set -euo pipefail
cd "$(dirname "$0")/.."
IOS=$PWD
WORK=/Volumes/e2e/work
if [ ! -d /Volumes/e2e ]; then
    hdiutil create -quiet -size 40g -type SPARSE -fs "Case-sensitive APFS" -volname e2e "${RUNNER_TEMP:-/tmp}/e2e.sparseimage"
    hdiutil attach -quiet "${RUNNER_TEMP:-/tmp}/e2e.sparseimage" -mountpoint /Volumes/e2e
fi
mkdir -p "$WORK" out
echo "::group::build lxl"
(cd linux-layer && LXL_BUILD=${GITHUB_SHA:0:7} ./build.sh)
echo "::endgroup::"
echo "::group::guest helpers (zig cc for aarch64 Linux)"
python3 -m venv "$WORK/venv" && "$WORK/venv/bin/pip" -q install ziglang
mkdir -p "$WORK/helpers"
ZIG="$WORK/venv/bin/python -m ziglang cc -target aarch64-linux-gnu.2.36 -O2 -fPIE -pie"
$ZIG -o "$WORK/helpers/dpkg-deb" guest/dpkg-deb.c -ldl
$ZIG -o "$WORK/helpers/python-launcher" guest/python-launcher.c -ldl
file "$WORK/helpers/"*
echo "::endgroup::"
python3 -u e2e/e2e.py --lxl "$IOS/linux-layer/build/lxl" --helpers "$WORK/helpers" --work "$WORK" --logs out/logs "$@" 2>&1 | tee out/e2e.txt
code=${PIPESTATUS[0]}
grep '^RESULT' out/e2e.txt > out/results.txt || true
{ echo '```'; cat out/results.txt; echo '```'; } >> "${GITHUB_STEP_SUMMARY:-/dev/null}"
exit "$code"
