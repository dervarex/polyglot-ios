# Polyglot for iPad

The iPad version of [Polyglot](../README.md): write, build and run code in Debian Linux on the iPad. The Android app
runs Debian under proot. iOS allows neither proot nor a second process, so here Linux programs run inside the
app's own process through **lxl** (`linux-layer/`). lxl is a Linux system-call layer: Debian's own arm64
programs (rustc, node, python, clang, apt, bash …) run directly on the CPU, with no virtual machine and no
emulation.

| Folder | What |
|---|---|
| [`app/`](app/) | The iPad app: SwiftUI, Liquid Glass, keyboard and pointer, Runestone editor, SwiftTerm terminals. XcodeGen project. |
| [`linux-layer/`](linux-layer/README.md) | lxl: loads Linux programs, rewrites their system calls, runs many Linux processes in one iOS process. Also the **LxlTest** app (`linux-layer/app/`), kept for experiments (a JVM, for example). |
| [`guest/`](guest/) | What goes into Debian: `setup.sh` (first start), `ios-lib.sh` (install helpers), `bashrc` (terminal), `dpkg-deb.c` and `python-launcher.c` (replacements for two Debian programs lxl cannot run as they are). |
| [`e2e/`](e2e/) | End-to-end test without the app: installs every language through lxl and builds/runs/tests its templates (Mac CI). |
| [`docs/`](docs/) | Everything below in detail. |
| [`public/`](public/) | `sync.sh`: copies the iPad parts to the public mirror `dervarex/polyglot-ios` for free Mac runs, and that repository's README. |

Shared with Android: the language recipes in `../app/src/main/assets/languages/<id>/`. A recipe's
`ios/override.json` changes it for the iPad (see [docs/languages.md](docs/languages.md)).

## Status (2026-12-25)

- **Languages on iPad:** Rust, Python, JavaScript (Node.js without JIT), TypeScript 5, Bash, C and C++ (clang),
  and Java as a trial (OpenJDK's Zero interpreter: no JIT, slow, no language server). **Grayed out** (the reason
  is shown in the app): C# (.NET needs a JIT) and Go (its tools are static, fixed-address programs). See
  [docs/languages.md](docs/languages.md#what-cannot-run-and-why). Bash comes without a language server and
  without ShellCheck (neither can run here; *Check* is `bash -n`).
- **End-to-end under qemu (2026-12-25):** Rust, C, C++, Python, JavaScript, TypeScript and Bash pass install,
  every template (build/run/test/check), the error line and their language server, after five lxl fixes that
  day (fork during epoll_pwait, `br x18` jump tables, `mrs x18, tpidr_el0`, an x18 immediate, the order of
  argv/env strings for npm). Java: single file, Maven build and run pass. Not yet repeated on a Mac or iPad.
- **lxl** runs Debian's rustc, cargo (crates from crates.io too), node, python, apt/dpkg, bash with a real
  terminal (job control off, ^C, window size), signals between processes, timers. It has been tested on
  Linux arm64 (qemu), on macOS runners, and on an iPad (A16, iOS 27.2.1) with LiveContainer and StikDebug.
- **The app** is new (2026-12-25). It builds on GitHub's macos-26 runner as an unsigned IPA and takes
  simulator screenshots in demo mode. It has not run on an iPad yet. Check the latest
  `polyglot-ios-app` workflow run.

## Quick start

- **Use it:** install `Polyglot.ipa` (artifact of the `polyglot-ios-app` workflow) in LiveContainer, launch it
  "with JIT" through StikDebug, then tap *Download and Set Up*. Details: [docs/device.md](docs/device.md).
- **Build it:** commit, then `public/sync.sh --run app`: it copies the iPad parts to the public mirror
  `dervarex/polyglot-ios` (free Mac minutes) and starts `polyglot-ios-app` there, which runs `app/ci.sh` on
  macos-26. See [docs/build.md](docs/build.md#mac-runs-through-the-public-mirror). On a Mac:
  `cd app && ./build-lxl.sh && xcodegen generate && open Polyglot.xcodeproj`.
  Details: [docs/build.md](docs/build.md).
- **Test it:** [docs/testing.md](docs/testing.md). In short: a small C program per system call, then
  `qemu-aarch64` locally, then the Mac CI.

## Docs

| | |
|---|---|
| [architecture.md](docs/architecture.md) | How the app, lxl and Debian fit together; the app's code layout; what happens on first start, install, run, terminal, language server |
| [build.md](docs/build.md) | Building the app, lxl and the guest helpers; XcodeGen; CI workflows; what can be checked on Linux |
| [device.md](docs/device.md) | Running on an iPad: LiveContainer, StikDebug, JIT on iOS 26+ (TXM), what the user sees |
| [code-plan.md](docs/code-plan.md) | Code memory prepared at launch from what earlier launches used, then StikDebug let go; relaunching for new programs |
| [languages.md](docs/languages.md) | The iOS override format, adding or changing a language, what cannot run and why |
| [testing.md](docs/testing.md) | lxl's test programs, the session/terminal test, the e2e run, the LxlTest app, screenshots |
| [troubleshooting.md](docs/troubleshooting.md) | Known failures with their cause and fix |
| [jvm.md](docs/jvm.md) | Java on iPad: HotSpot with its JIT through lxl (since 2026-12-25), the Zero interpreter as `java -zero` |

Related knowledge (facts found along the way): `knowledge/apple/` (iOS JIT, TXM, arm64 registers, iOS builds),
`knowledge/linux/` (Debian, glibc, ELF), `knowledge/languages/`.
