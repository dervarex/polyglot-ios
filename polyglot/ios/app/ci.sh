#!/bin/bash
# GitHub macOS runner: builds Polyglot for iPad (unsigned IPA: LiveContainer / sideloading sign it) and takes
# simulator screenshots in demo mode (-demo: canned Linux, real UI). Docs: ../docs/build.md
# usage: app/ci.sh [--no-shots]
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
echo "::group::device build"
xcodebuild -project Polyglot.xcodeproj -scheme Polyglot -configuration Release -sdk iphoneos -destination 'generic/platform=iOS' \
    -derivedDataPath build/dd -clonedSourcePackagesDirPath build/spm -skipPackagePluginValidation -skipMacroValidation CURRENT_PROJECT_VERSION=$N \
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
    -derivedDataPath build/dd -clonedSourcePackagesDirPath build/spm -skipPackagePluginValidation -skipMacroValidation CODE_SIGNING_ALLOWED=NO build | tee "$OUT/build-sim.txt" | grep -E "error:|BUILD" || true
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
xcrun simctl spawn "$DEV" log show --last 5m --predicate 'process == "Polyglot"' --style compact > "$OUT/sim-log.txt" 2>/dev/null || true
echo "::endgroup::"
