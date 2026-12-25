# Languages on iPad

The iPad uses the Android app's recipes (`polyglot/app/src/main/assets/languages/<id>/`: `language.json`,
`install.sh`, `uninstall.sh`, templates, logos). A folder `ios/` next to them changes a recipe for the iPad. The
same merge runs in the app (`Core/Spec.swift`, `Languages.merge`) and in the e2e test (`e2e/e2e.py`): keep
both in step.

## `ios/override.json`

Merged over `language.json`:
- **Keys replace keys** (`install`, `check`, `runFile`, `description`, …).
- **Objects merge one level deep** (`packages`, `selftest`, …): the override's fields replace the base's.
  Exception: **`lsp` is replaced whole**.
- **`templates` merge by `id`.** Fields replace fields, `{"id": "x", "remove": true}` drops one, and a new id
  is added at the end. A template's `"overlay": "ios/templates/<dir>"` copies those files over the template's
  own when a project is made (TypeScript uses it for an iOS `package.json`/`tsconfig.json`).
- **`"unsupported": "<reason>"`**: the language is grayed out in *Languages* and *New Project*, and the reason
  is shown. Nothing else is needed for an unsupported language.
- `"install": "ios/install.sh"` / `"uninstall": "ios/uninstall.sh"`: scripts relative to the language folder.

Install scripts run in Debian through lxl as root:
```
cd /opt/polyglot/languages/<id> && POLYGLOT_LANG=<id> bash -c 'set -euo pipefail; . /opt/polyglot/lib.sh; . /opt/polyglot/ios-lib.sh; . ./<script>'
```
`lib.sh` is Android's helper library (`apt_install`, `apt_remove`, `npm_global`, `fetch`, `profile`, …).
`polyglot/ios/guest/ios-lib.sh` adds to it:
- `python_launcher [3.X]` installs the PIE launcher in place of Debian's `python3.X` (see below).
- `apt_install` is wrapped: when the packages would bring in `python3.X-minimal`, the launcher goes in first.

An iOS install script usually ends by sourcing the shared one (`. ./install.sh`) after its own preparation
(Python does this), or replaces it entirely (C, Bash, JavaScript, TypeScript, the build component).

## Status per language (2026-12-25)

| Language | iPad | How | Language server |
|---|---|---|---|
| Rust | yes | rustup (official toolchain, PIE). Links through `cc` = clang. Install, single file, cargo build/run/test/check, the error line and rust-analyzer passed in the e2e test under qemu with Rust 1.101 (2026-12-25, after four lxl fixes: epoll, fork, x18), not yet on a Mac or iPad | rust-analyzer |
| Python | yes | Debian python3 with the PIE launcher (`guest/python-launcher.c`). Every template, the error line and the language server passed under qemu (2026-12-25) | per recipe |
| JavaScript | yes | Debian node with `--jitless` (`NODE_OPTIONS`, set in `/etc/profile.d/00-polyglot.sh`). Every template, the error line and the language server passed in the e2e test under qemu (2026-12-25, after the lxl start-stack fix for npm) | typescript-language-server |
| TypeScript | yes | TypeScript **5** (JavaScript) via npm; `tsc` then node. Every template, the error line and the language server passed under qemu (2026-12-25) | typescript-language-server |
| Bash | yes | Debian bash; *Check* is `bash -n`. Install, file/project run, test, check and the error line passed in the e2e test under qemu (2026-12-25). No Node.js needed on the iPad | none: bash-language-server needs WebAssembly, which `--jitless` node lacks; ShellCheck is a fixed-address program |
| C / C++ | yes | **clang** (Debian's gcc cannot run), also under the names cc/gcc/c++/g++; make, CMake. Every template, the error line and clangd passed in the e2e test under qemu (2026-12-25), not yet on a Mac or iPad | clangd |
| Java | trial (2026-12-25) | OpenJDK 25 with the **Zero** interpreter as default VM (no JIT); single file + Maven; slow. See [jvm.md](jvm.md) | none (JDT LS too slow interpreted) |
| C# | grayed out | .NET needs a JIT; interpreter-only mode does not run the SDK | — |
| Go | grayed out | Go's tools and binaries are static, fixed-address programs | — |

The **build** component (C/C++ tools, needed by Rust and native npm/pip packages) is clang-based on iOS:
`build/ios/install.sh` installs `clang make pkg-config libc6-dev` and links `cc gcc c++ g++` to clang in
`/usr/local/bin` (ahead of `/usr/bin` in PATH).

Times from the local e2e run under qemu (2026-12-25; roughly 10x slower than native arm64, so expect about a
tenth on the iPad): build component 325 s, C 215 s, C++ 117 s to install; C single file 11 s, CMake build 80 s;
C++ single file 55 s, CMake build 195 s; clangd answers initialize in ~10 s. Rust: install (rustup, toolchain
with rust-analyzer, rustfmt, clippy, rust-src) ~150 s; single file build 66 s, cargo build 77 s, cargo test 67 s,
cargo check 54 s, run 4-5 s; rust-analyzer answers initialize in ~12 s.

The e2e workflow (`polyglot-ios-e2e`) is the source of truth for "works". Its `results.txt` lists every
install, template build/run/test, error sample and language-server start.

## What cannot run, and why

lxl runs **position-independent** Linux programs (ELF type `ET_DYN`, "PIE"), dynamically linked against
Debian's glibc. That rules out:

- **Fixed-address programs (`ET_EXEC`)**, linked to run at 0x400000. On macOS and iOS the low 4 GB of an app's
  address space are reserved (`__PAGEZERO`), so the code cannot be placed where it must be. Affected:
  - Debian's `python3.X` binary. Workaround: the same interpreter is in `libpython3.X.so`, and
    `python-launcher.c` is a tiny PIE `main` that calls `Py_BytesMain`.
  - **gcc's driver, `collect2`, `cc1`, `cc1plus`.** Workaround: clang (Debian's clang and clangd are PIE),
    and binutils' `ld.bfd` (PIE).
  - **Go**: the toolchain and every binary it builds (static, own runtime). Not fixable in recipes.
  - `rust-lld` in the official Rust tarball (rustc on aarch64 Linux links with `cc` by default, so it is not
    needed).
  - TypeScript 7 / tsx (native Go programs): use TypeScript 5.

  Check a binary before writing a recipe:
  `python3 -c "import sys;print(open(sys.argv[1],'rb').read(18)[16])" FILE` → 3 is PIE, 2 is fixed-address.
  Without a device: download the `.deb` from `deb.debian.org/debian/pool/...`, then `ar x` and `tar x`
  (the paths are in `dists/trixie/main/binary-arm64/Packages.xz`).
- **JIT compilers**: iOS gives executable memory only through the debugger (see [device.md](device.md)).
  lxl uses that for program code it loads. A program that generates machine code at run time (V8's
  optimizing tiers, HotSpot, .NET's RyuJIT) would need lxl to route its RWX/dual-mapped memory through the
  debugger too. Node works because V8 has an interpreter-only mode (`--jitless`), and Java because OpenJDK has
  the Zero VM (a pure interpreter). .NET's interpreter-only mode does not run the SDK.
- **ptrace** (gdb, strace inside Debian): not emulated.
- **Process groups / job control**: lxl has sessions but no real process groups. The terminal bash runs with
  job control off (`guest/bashrc`).

## Adding or changing a language for iOS

1. Find what the recipe installs and check each program's ELF type (above).
2. Add `languages/<id>/ios/override.json` (and `ios/install.sh` if the install differs). If it cannot run,
   `{"unsupported": "<one or two sentences a user understands>"}` is all.
3. Test the install locally first with lxl under qemu, on a Debian root (see [testing.md](testing.md)). That
   is slow, so use it for single commands, e.g. `lxl --root R -- /usr/bin/clang --version`.
4. Push. `polyglot-ios-e2e` installs it on a real arm64 Mac (manual run: input `only: <id>`).
5. Update the table above and `knowledge/languages/<id>.md` with what was learned.

Adding a brand-new language (both platforms) is the Android process: a new folder with `language.json`,
scripts and templates (`polyglot/README.md`). Then do the steps above for iOS.
