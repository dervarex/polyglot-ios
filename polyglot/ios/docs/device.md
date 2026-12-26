# Running on an iPad

Tested setup (lxl test app, 2026-12-24): iPad15,7 (A16), iOS 27.2.1, LiveContainer, StikDebug with its
`universal.js` script. The Polyglot app itself has not been run on that iPad yet (2026-12-25).

## Install and launch

1. Get `Polyglot.ipa` from the latest `polyglot-ios-app` workflow run in the public mirror `dervarex/polyglot-ios` (artifact `Polyglot-ipa`). It is
   unsigned (ad-hoc), with the `get-task-allow` entitlement.
2. Install it in **LiveContainer** (it signs the app again).
3. Launch it **with JIT** through StikDebug, script **`universal.js`**. In LiveContainer that is the app's
   "Run with JIT" setting, with StikDebug as the JIT enabler. The exact menu names depend on the
   LiveContainer/StikDebug versions; follow what they show.
4. First start: *Download and Set Up*. Debian trixie-slim arm64 (about 30 MB) comes from Docker Hub and is
   set up. Then install languages from *Languages* (⌘⇧L). Each one is an apt/npm/rustup install inside Debian,
   so it takes a while and needs the network.

Without JIT the app shows the *JIT is needed* screen, with the reason from `pg_jit_prepare`. *Check Again*
retries after StikDebug has attached.

## Why the debugger: executable memory on iOS 26+ (TXM)

iOS lets an app run only code that is signed, or code in memory the system made executable for it. On iOS
26+ the Trusted Execution Monitor (TXM) decides that. A third-party app without Apple's JIT entitlement gets
executable memory only through an attached debugger. StikDebug's `universal.js` prepares a region when the app
asks with `brk #0xf00d` (x16 = 1, x0 = address or 0, x1 = size).

lxl needs executable memory for every Linux program: the program's code is copied and patched (system-call
instructions rewritten), so it is no longer the signed file. In TXM mode (`code_set_txm(1)`):
- The span of each Linux library is reserved as ordinary memory. Its code segments and stub pools are mapped
  read+exec and prepared by the debugger (`code_txm_region`). Code is written through a `vm_remap` alias.
- Data never goes into a prepared region (mapping over one fails with EPERM).
- Regions are never given back by iOS, so lxl keeps a library's span when a program ends and reuses it for the
  next load of the same file. Repeated runs need no new regions (rustc: 0.4 s per compile after the first).
- Code above 64 GB does not run even when prepared. lxl keeps code low.
- Faults of Linux threads go to lxl's own Mach exception port per thread (`linux-layer/src/mach.c`). A fault
  that reached the debugger stalled the app for ~134 s and the debugger detached.
- Guest `brk` instructions become `udf`, because `universal.js` loops forever on a brk it does not know.
- **Since 2026-12-25 lxl asks for all of it right at launch and then lets the debugger go**
  ([code-plan.md](code-plan.md)): requests minutes after launch got no answer on the iPad (SIGTRAP after the
  whole app stood still). A program that needs code memory that was not prepared fails; the app asks for a
  relaunch through StikDebug, which prepares it.
- Programs that generate code (Java's server VM) get JIT regions the same way: their write+exec memory is
  prepared by the debugger and written through an alias (`src/jit.c`, [jvm.md](jvm.md)). A JVM's code cache
  (about 7 MB for a small program) is kept when it ends and given to the next JVM, so repeated runs need no new
  regions. Not tried on an iPad yet (2026-12-25): measured on a Mac with `LXL_FAKE_TXM=1` only.

### Testing the code plan on the iPad (first time: 2026-12-25)

What to expect, and what to report back:
- Open Polyglot through StikDebug as always. Settings shows "Prepared at launch" (MB, spans, seconds) and
  "Debugger" (let go). With an empty plan (the first launches) about 270 MB in about 355 regions, which should
  take 2-3 s on the iPad (an estimate: ~5-7 ms per debugger round trip, one per region, and ~480 MB/s; the Mac
  needs 0.1 s). Later launches prepare only what was used in the last 10 (unused guesses go after 2).
- When something was missing, a banner asks for a relaunch: close Polyglot completely (app switcher), open it
  through StikDebug again. An install that hit it continues by itself after the relaunch.
- Expected relaunches (from the Mac e2e in session mode, 2026-12-26, where steps share launches as in the app):
  setting up Debian 1 (the first launch has no plan at all), base tools 0, Java 1 (its first code cache; the
  JDK's step runs again by itself after it and switches from Zero to the JIT), Rust 1 (with the build tools:
  their new programs are prepared together), and maybe 1 at the first `cargo test` that links two programs at
  once (a second copy of clang's libraries, learned then). More than 2 for one thing is a bug: the lxl log
  (Settings) and `Application Support/Linux/lxl-plan.txt` say what was missing.
- Settings → Memory: what the app uses and what iOS allows it more. Prepared code memory counts in full (every
  page is touched); with Rust, Java and the build tools in use the plan prepares about 1 GB of it (1073 MB at
  the last launch of the Mac run, "Prepared at launch"). Not measured on the iPad yet. If iOS ends Polyglot
  during a build, these two numbers are the first thing to report.
- A crash with SIGTRAP (signal 5) at `brk` must not happen any more: after the launch lxl never asks the
  debugger. If it does, that is a bug.

Details and measurements: `knowledge/apple/ios-jit.md`. Older iOS, or a debugger without the script, uses mode
2 (write, then `mprotect` to read+exec). The simulator always uses mode 2.

**Crash safety:** the probe (`pg_jit_prepare(allow_probe=1)`) issues a `brk #0xf00d`. Without the script
attached that brk ends the app. The app sets `jitProbeRunning` in UserDefaults before the probe and clears it
after. If it is still set at the next start, the probe is skipped and the user sees why. *Check Again* tries
anyway.

## Memory and performance (lxl test app, same iPad)

| What | Measured |
|---|---|
| rustc `--emit=obj` hello world | 0.4 s once its code memory exists (first run waits ~0.4 s for 165 MB of regions) |
| `rustc main.rs -o main` (with linking) | 0.71 s first, 0.56 s after |
| `cargo build` (path dep, build script, test) | 3.86 s (0.59 s preparing 177 MB code memory); `cargo test` 0.81 s |
| cargo fetching a crate from crates.io | 3.19 s download + build + run |
| Footprint after a full test run | 437 MB without cargo, 823 MB with cargo, of ~3 GB |

Kept code regions stay resident (≈ 350 MB after rustc). If the app is killed for memory, that is the first
place to look (the LxlTest app reports `phys_footprint` after its steps).

While Debian is set up or a language installs, the screen does not lock by itself (`isIdleTimerDisabled`): a
locked iPad suspends the app, and with it every download. Switching to another app still suspends it.

To test everything on the iPad at once, use Settings → Self-Test ([testing.md](testing.md#the-self-test-settings--self-test)):
it installs the chosen languages, builds, runs and tests a project of each, goes on by itself after each
relaunch, and writes one report to share.

## What the user sees

| Screen | Notes |
|---|---|
| Setup | JIT state, Debian download with progress, errors with *Share Log* |
| Sidebar | Projects (context menu: rename, delete), the open project's file tree (new file/folder, rename, copy path, delete), *+* to create or clone |
| Editor | Tabs (glass capsules), Runestone with tree-sitter highlighting, line numbers, completions (⌃Space, ↑↓, Tab/Return), hover info (⌥⌘I), go to definition (⌃⌘J), format (⌥⇧F), problems inline and in a glass banner for the cursor line |
| Bottom panel | Terminals (run output and shells; tabs with exit badges) and Problems. Drag the handle to resize, ⌘J to toggle |
| Languages | Grid of cards; unsupported languages grayed out with the reason; install/uninstall; install log |
| Git | init (with the language's .gitignore), changes, commit all, remote, pull/push, token sign-in, identity, history |
| Settings | Font size, indent width, wrap, invisibles, suggestions, autosave; JIT mode; lxl log (also the file `lxl.log` next to Projects, and `lxl-previous.log` from the start before); *Remove Debian* |

Hardware keyboard: the menu bar (hold ⌘) lists every command. Main ones: ⌘R run, ⌘B build, ⌘U test, ⌘⇧K check,
⌘. stop, ⌘S save, ⌘⇧N new project, ⌘/ comment, ⌘] ⌘[ indent, ⌥↑ ⌥↓ move line, ⌘⇧D duplicate line, ⌘L go to
line, ⌃⌘T new terminal, ⌘⇧P problems, ⌥⌘G Git, ⌘⇧L languages, ⌘, settings. Pointer: hover highlights on
rows and tabs, context menus on right click.
