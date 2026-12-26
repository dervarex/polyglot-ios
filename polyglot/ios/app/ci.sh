#!/bin/bash
# GitHub macOS runner: builds Polyglot for iPad (unsigned IPA: LiveContainer / sideloading sign it) and takes
# simulator screenshots in demo mode (-demo: canned Linux, real UI). Docs: ../docs/build.md
# usage: app/ci.sh [--no-shots]
# SELFTEST=rust,java: afterwards the real app (not the demo) runs Settings → Self-Test for these languages in the
# simulator, is closed and opened again once on the way (it must go on by itself), and its report and lxl logs go
# to out/selftest-*. (The simulator has no code plan: relaunches for code memory are not tested there.)
set -euo pipefail
cd "$(dirname "$0")"
OUT=$PWD/out
mkdir -p "$OUT/shots"
echo "::group::lxl and guest helpers"
BUILD=${GITHUB_SHA:0:7} ./build-lxl.sh
echo "::endgroup::"
echo "::group::project"
command -v xcodegen >/dev/null || brew install -q xcodegen
xcodegen generate --quiet
xcodebuild -version
echo "::endgroup::"
N=${GITHUB_RUN_NUMBER:-1}
# (the mirror's commit says which commit of the private repository it is: "Snapshot of the iPad parts at <rev> ...")
REV=$(git log -1 --format=%s 2>/dev/null | sed -n 's/.*parts at \([0-9a-f]*\).*/\1/p')
REV=${REV:-$(git rev-parse --short HEAD 2>/dev/null || echo dev)}
echo "commit $REV"
echo "::group::device build"
xcodebuild -project Polyglot.xcodeproj -scheme Polyglot -configuration Release -sdk iphoneos -destination 'generic/platform=iOS' \
    -derivedDataPath build/dd -clonedSourcePackagesDirPath build/spm -skipPackagePluginValidation -skipMacroValidation CURRENT_PROJECT_VERSION=$N POLYGLOT_COMMIT=$REV \
    CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO CODE_SIGN_IDENTITY= build | tee "$OUT/build-device.txt" | grep -E "error:|BUILD|failed" || true
APP=build/dd/Build/Products/Release-iphoneos/Polyglot.app
[ -d "$APP" ] || { grep -B2 -A6 "error:" "$OUT/build-device.txt" | head -150; exit 1; }
cp build/spm/../dd/SourcePackages/workspace-state.json "$OUT/" 2>/dev/null || true
find Polyglot.xcodeproj -name Package.resolved -exec cp {} "$OUT/Package.resolved" \; || true
codesign -f -s - --entitlements Polyglot/Resources/Polyglot.entitlements "$APP"
rm -rf build/Payload && mkdir -p build/Payload && cp -R "$APP" build/Payload/
(cd build && rm -f "$OUT/Polyglot.ipa" && zip -qry -1 "$OUT/Polyglot.ipa" Payload)
ls -la "$OUT/Polyglot.ipa"
echo "::endgroup::"
[ "${1:-}" = --no-shots ] && exit 0
echo "::group::simulator build"
xcodebuild -project Polyglot.xcodeproj -scheme Polyglot -configuration Debug -sdk iphonesimulator -destination 'generic/platform=iOS Simulator' \
    -derivedDataPath build/dd -clonedSourcePackagesDirPath build/spm -skipPackagePluginValidation -skipMacroValidation POLYGLOT_COMMIT=$REV CODE_SIGNING_ALLOWED=NO build | tee "$OUT/build-sim.txt" | grep -E "error:|BUILD" || true
SIMAPP=build/dd/Build/Products/Debug-iphonesimulator/Polyglot.app
[ -d "$SIMAPP" ] || { grep -B2 -A6 "error:" "$OUT/build-sim.txt" | head -100; exit 1; }
echo "::endgroup::"
echo "::group::screenshots"
DEV=$(xcrun simctl list devices available -j | python3 -c "
import json, sys
d = json.load(sys.stdin)['devices']
c = [x for k, v in d.items() if 'iOS' in k for x in v if 'iPad Pro 13' in x['name'] or 'iPad Air 13' in x['name']]
c = c or [x for k, v in d.items() if 'iOS' in k for x in v if 'iPad' in x['name']]
print(c[-1]['udid'])")
xcrun simctl boot "$DEV" || true
xcrun simctl bootstatus "$DEV" -b >/dev/null
xcrun simctl install "$DEV" "$SIMAPP"
xcrun simctl status_bar "$DEV" override --time 9:41 --batteryState charged --batteryLevel 100 --wifiBars 3 || true
shot() {   # shot NAME APPEARANCE SCREEN [ORIENTATION]
    xcrun simctl ui "$DEV" appearance "$2"
    xcrun simctl terminate "$DEV" com.dervarex.polyglot 2>/dev/null || true
    xcrun simctl launch "$DEV" com.dervarex.polyglot -demo -screen "$3" >/dev/null
    sleep 6
    xcrun simctl io "$DEV" screenshot "$OUT/shots/$1.png" >/dev/null
    echo "shot $1"
}
shot editor-run-dark dark run
shot editor-run-light light run
shot problems-light light problems
shot terminal-dark dark terminal
shot languages-light light languages
shot languages-dark dark languages
shot new-project-light light new
shot git-light light git
shot settings-dark dark settings
shot selftest-light light selftest
xcrun simctl spawn "$DEV" log show --last 5m --predicate 'process == "Polyglot"' --style compact > "$OUT/sim-log.txt" 2>/dev/null || true
echo "::endgroup::"
[ -n "${SELFTEST:-}" ] || exit 0

echo "::group::self-test in the simulator: $SELFTEST"
xcrun simctl terminate "$DEV" com.dervarex.polyglot 2>/dev/null || true
xcrun simctl ui "$DEV" appearance light
DATA=$(xcrun simctl get_app_container "$DEV" com.dervarex.polyglot data)
DOCS=$DATA/Documents
# Debian on a case-sensitive volume, as on the iPad (the simulator keeps app data on the Mac's case-insensitive
# APFS, where perl-modules' files that differ only in case broke dpkg: Settings → Self-Test run 52000567210)
hdiutil create -quiet -size 40g -type SPARSE -fs "Case-sensitive APFS" -volname simlinux "${RUNNER_TEMP:-/tmp}/simlinux.sparseimage"
hdiutil attach -quiet "${RUNNER_TEMP:-/tmp}/simlinux.sparseimage" -mountpoint /Volumes/simlinux
mkdir -p "$DATA/Library/Application Support" /Volumes/simlinux/Linux
rm -rf "$DATA/Library/Application Support/Linux"
ln -s /Volumes/simlinux/Linux "$DATA/Library/Application Support/Linux"
R=$DOCS/selftest-report.txt
rm -f "$R" "$DOCS/selftest.json"
xcrun simctl launch "$DEV" com.dervarex.polyglot -selftest "$SELFTEST" >/dev/null
reopened= last=
end=$((SECONDS + ${SELFTEST_MINUTES:-75} * 60))
while [ $SECONDS -lt $end ]; do
    sleep 15
    [ -f "$R" ] || continue
    n=$(grep -c '^RESULT' "$R" || true)   # (no "a && b" here: under set -e a failing b ends the script)
    if [ "$n" != "$last" ]; then
        grep '^RESULT' "$R" | tail -n +$((${last:-0} + 1)) || true
        last=$n
    fi
    if [ -z "$reopened" ] && [ "$n" -ge 4 ]; then   # (closed in the middle of a step: it has to go on with that step)
        xcrun simctl io "$DEV" screenshot "$OUT/shots/selftest-running.png" >/dev/null || true
        xcrun simctl terminate "$DEV" com.dervarex.polyglot || true
        sleep 3
        xcrun simctl launch "$DEV" com.dervarex.polyglot >/dev/null
        reopened=1
        echo "(closed Polyglot after $n results and opened it again)"
    fi
    if grep -q '^started .*, finished' "$R"; then break; fi
done
cp "$R" "$OUT/selftest-report.txt" 2>/dev/null || echo "no report" > "$OUT/selftest-report.txt"
cp "$DOCS/lxl.log" "$OUT/selftest-lxl.log" 2>/dev/null || true
cp "$DOCS/lxl-previous.log" "$OUT/selftest-lxl-previous.log" 2>/dev/null || true
xcrun simctl io "$DEV" screenshot "$OUT/shots/selftest-end.png" >/dev/null || true
xcrun simctl spawn "$DEV" log show --last 90m --predicate 'process == "Polyglot"' --style compact > "$OUT/selftest-sim-log.txt" 2>/dev/null || true
grep -E '^(launch|relaunches|[0-9]+ ok|not run|started)' "$OUT/selftest-report.txt" || true
echo "::endgroup::"
grep -q '^started .*, finished' "$OUT/selftest-report.txt" || { echo "the self-test did not finish"; exit 1; }
