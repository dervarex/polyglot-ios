# Building

There is no Mac in the cloud session. Everything Apple builds on GitHub's macOS runners. Locally (Linux x86_64)
lxl builds for aarch64 Linux and runs under `qemu-aarch64`, and the non-UI Swift type-checks.

## The app (`app/`)

| File | What |
|---|---|
| `project.yml` | XcodeGen spec. `xcodegen generate` makes `Polyglot.xcodeproj` (git-ignored). |
| `build-lxl.sh` | Builds what Xcode links/bundles but cannot build itself: `build/lxl-iphoneos/liblxl.a`, `build/lxl-iphonesimulator/liblxl.a` (lxl + `untar.c` + Capstone, one static library each), `build/guest-bin/{dpkg-deb,python-launcher}` (aarch64 Linux, zig cc). |
| `ci.sh` | The whole CI run: build-lxl → xcodegen → device build (unsigned) → `out/Polyglot.ipa` → simulator build → screenshots in `out/shots/`. |
| `Polyglot/Resources/` | `Info.plist`, `Polyglot.entitlements` (`get-task-allow`), `Assets.xcassets` (icon drawn from the Android icon, accent color). |

On a Mac:
```sh
cd polyglot/ios/app
./build-lxl.sh                 # needs Xcode; makes a venv with ziglang for the guest helpers
brew install xcodegen && xcodegen generate
open Polyglot.xcodeproj        # or: xcodebuild -scheme Polyglot -sdk iphonesimulator -skipPackagePluginValidation build
```

Bundled resources (folder references):
- `languages/`: `../../app/src/main/assets/languages`, shared with Android.
- `guest/`: `../guest`.
- `guest-bin/`: `build/guest-bin`.

`LinuxSystem.copyGuestFiles` copies them into Debian.

### Packages (Swift Package Manager)

| Package | Pinned | Why this way |
|---|---|---|
| Runestone (editor) | `branch: main` | TreeSitterLanguages' main branch requires Runestone `branch: "main"`, and Runestone's 0.5.2 release lacks API used here. SPM refuses to mix a version with a branch. |
| TreeSitterLanguages | `branch: main` | Products `TreeSitter<X>Runestone` for every grammar used (`Editor.swift` imports them). |
| SwiftTerm | `exactVersion: 1.18.0` | The last release before SwiftTerm's build-info plugin (added 2026-08-10, in 1.19.0+). In an Xcode project, xcodebuild looks for the plugin's generator tool in `Products/Debug/` and fails ("Did you forget to declare this file as an output…"). |

Read for the code: Runestone `7a6d485f`, TreeSitterLanguages `ad84a73d`, SwiftTerm 1.18.0 (`7691f85b`). If main
moves and breaks the build, pin `revision:` to those. Newer SwiftTerm would need the plugin's two generated files
(`SwiftTermBuildInfo.swift`, the terminfo table) made by running its generator, and a local package copy without
the plugin. The CI copies `Package.resolved` into the artifact, which
records the exact commits of a build that worked.

xcodebuild needs `-skipPackagePluginValidation` (SwiftTerm has a build-tool plugin). Without it, the build
stops at "Validate plug-in SwiftTermBuildInfoPlugin".

### Signing

The CI builds with `CODE_SIGNING_ALLOWED=NO`, then signs ad hoc (`codesign -s -`) with the entitlements.
LiveContainer and sideloading tools sign it again. `get-task-allow` must stay: the debugger (StikDebug) can
only attach to apps that have it.

## CI workflows

All three run **only when started by hand** (since 2026-12-25: starting on every push used up the account's
included Actions usage for December). They are normally run in the public mirror, where they cost nothing
(next section). In this private repository they still work but use the account's minutes (10× for macOS):
`gh api -X POST repos/dervarex/claude-working/actions/workflows/<file>/dispatches -f ref=<branch>`
(e2e: add `-f inputs[only]=rust,c` for a few languages).

### Mac runs through the public mirror

[`dervarex/polyglot-ios`](https://github.com/dervarex/polyglot-ios) (public, created 2026-12-25) holds a copy of
`polyglot/ios/`, the language recipes and these three workflows, in the same layout, with its own short history.
Standard GitHub runners are free in public repositories, so Mac runs go there. Work, commits and docs stay in
the private `claude-working`; the mirror is only written by `public/sync.sh`:

```sh
polyglot/ios/public/sync.sh --run lxl,app,e2e            # copy HEAD's files over, push, start the runs
polyglot/ios/public/sync.sh --run e2e --only rust,java   # e2e for a few languages
```

- It copies **committed** files only (`git archive HEAD`) and only those paths, and refuses `.env`-like files,
  key files and token-like strings. Commit first, then sync.
- The session needs the mirror attached (`add_repo dervarex/polyglot-ios`, push access) and cloned to
  `/home/user/polyglot-ios` (or pass `--mirror DIR`). Its README comes from `polyglot/ios/public/README.md`.
- Results: the same `gh api` commands as below with `repos/dervarex/polyglot-ios/...`. Caches
  (`actions/cache`) are per repository, so the mirror's first runs are slower.
- Everything there is public: code, run logs and artifacts (the IPAs). Never sync other folders into it.

| Workflow | Runner | What it checks (start it after changing) | What |
|---|---|---|---|
| `polyglot-ios-app.yml` | macos-26 | `polyglot/ios/app/**`, `guest/**`, `linux-layer/src/**`, languages | `app/ci.sh`. Artifacts `Polyglot-ipa` and `polyglot-ios-app-out` (build logs, screenshots, Package.resolved, simulator log). |
| `polyglot-ios-e2e.yml` | macos-26 | `e2e/**`, `guest/**`, `linux-layer/src/**`, languages | `e2e/ci.sh`: every iPad language installed through lxl, templates built/run/tested. Artifact `ios-e2e` (`results.txt`, `logs/NNN-step.txt`). Manual run with `only` input for a few languages. |
| `polyglot-linux-layer.yml` | macos-15 | `linux-layer/**` | `linux-layer/ci/macos.sh` (lxl's own tests on macOS) and `ci/ios.sh` (the **LxlTest** IPA, artifact `LxlTest-ipa`). |

Runner facts (2026-12): macos-26 has Xcode 26.x, iOS 26 simulators, Homebrew, Python 3.15. macOS
minutes cost 10× in a private repository. Send a run there only when it answers something a local qemu run
cannot, and batch changes into one run instead of one per commit.

Reading results from the cloud session (only `gh api` works):
```sh
gh api "repos/dervarex/claude-working/actions/runs?per_page=5" --jq '.workflow_runs[] | "\(.id) \(.name) \(.status) \(.conclusion) \(.head_sha[0:7])"'
j=$(gh api repos/dervarex/claude-working/actions/runs/<run>/jobs --jq '.jobs[0].id'); gh api repos/dervarex/claude-working/actions/jobs/$j/logs
id=$(gh api repos/dervarex/claude-working/actions/runs/<run>/artifacts --jq '.artifacts[0].id'); gh api repos/dervarex/claude-working/actions/artifacts/$id/zip > a.zip
```
(`.artifacts[]` lists them all; pick by `.name`.)

## lxl alone (`linux-layer/`)

```sh
# Linux arm64 build, run under qemu-user (here: x86_64 cloud session)
CAPSTONE=<dir with include/ and lib/libcapstone.a> ZLIB="-I<zlib>/include <zlib>/libz.a" \
  CC=aarch64-linux-gnu-gcc OUT=build-linux ./build.sh        # build-linux/lxl, lxl-session, test programs
qemu-aarch64 -L /usr/aarch64-linux-gnu build-linux/lxl --root ROOT [--trace] [--env K=V] [--timeout S] -- PROG ARGS
# macOS compile check without a Mac
python3 -m ziglang cc -target aarch64-macos -O2 -Wall -std=gnu11 -DLXL_NO_MAIN -I<capstone>/include -c src/sys.c -o /tmp/x.o
```
Capstone for aarch64 Linux comes from Debian's arm64 `libcapstone-dev`; zlib from `zlib1g-dev`, both
unpacked with `dpkg -x`. The first program lxl starts must be an ELF file (run scripts as `/bin/sh script`).

## Checking on Linux

- **Core and Platform Swift** type-check with a Linux Swift toolchain (swift.org tarball, unpacked):
  ```sh
  cd polyglot/ios/app/Polyglot
  swiftc -typecheck -swift-version 5 -import-objc-header Platform/Bridge.h Core/*.swift Platform/*.swift
  ```
  `Registry.swift` imports `FoundationNetworking` when it can (Linux only). Model and UI need SwiftUI and
  UIKit, so they compile only on the Mac.
- **Bridge.c** compiles for macOS with zig: `python3 -m ziglang cc -target aarch64-macos -c Platform/Bridge.c`.
- **Third-party Swift API**: clone the packages (`git clone --depth 1`) and read the source. Runestone's
  `Theme` and `TextViewDelegate` and SwiftTerm's `TerminalViewDelegate` have required members without
  defaults, and the compiler only reports them on the Mac.
