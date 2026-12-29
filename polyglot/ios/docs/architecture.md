# Architecture

```
┌──────────────────────────── Polyglot.app (one iOS process) ────────────────────────────┐
│  SwiftUI (UI/)  ──  AppModel, Workspace (Model/)  ──  Core/ (specs, projects, LSP, Git) │
│                                   │                                                     │
│                       LinuxSystem (Platform/)  ── Bridge.c ──  lxl (liblxl.a)           │
│                                                                   │                     │
│     Debian 13 arm64 root (Application Support/Linux/rootfs) ◄─────┘ programs run here,  │
│     /root/projects  ◄── mounted from Documents/Projects (Files app)   one host thread    │
│                                                                      per Linux thread   │
└──────────────────────────────────────────────────────────────────────────────────────────┘
```

## lxl in one paragraph

lxl (`linux-layer/`, [README](../linux-layer/README.md)) loads a position-independent Linux program and
Debian's dynamic linker into the app's memory. It replaces every `svc #0` with a branch to a stub, and
performs the system call with the host's functions: paths inside the root, Linux flags, structures and error
numbers converted. Linux processes are emulated inside the one iOS process. Each has its own fd table, cwd,
pid, signal handlers and memory space. `fork` works like vfork plus a snapshot of the parent's writable
memory. Executable memory comes from the debugger (iOS 26+ TXM, see [device.md](device.md)).

## The app's code (`app/Polyglot/`)

| Folder | Files | Notes |
|---|---|---|
| `Core/` | `Spec.swift` (language.json + iOS override), `Projects.swift` (templates, actions, script wrapper), `Problems.swift` (compiler output → problems; port of Android's `Problems.kt`), `LspClient.swift`, `Snippet.swift` (completion filter, snippet expansion), `Git.swift`, `Toolchains.swift` (install/uninstall/status), `Runner.swift` (`LinuxRunner` protocol), `JSON.swift` | Plain Swift (Foundation only). Type-checks on Linux with the Swift toolchain, see [build.md](build.md#checking-on-linux). |
| `Platform/` | `Bridge.h/.c` (C API Swift calls: JIT setup, session, spawn, wait, signal, tty, log hook, untar), `LinuxSystem.swift` (the Debian root, `exec`, `process`, `terminal`), `Registry.swift` (Docker Hub download) | `Bridge.h` is the Swift bridging header. |
| `Model/` | `AppModel.swift` (phase, languages, projects, settings), `Workspace.swift` (open project: files, documents, terminals, problems, LSP), `SelfTestRunner.swift` (Settings → Self-Test, [testing.md](testing.md)), `DemoRunner.swift` | `@MainActor @Observable`. |
| `UI/` | `App.swift` (app, menu commands, setup screen), `Main.swift` (split view, sidebar, file tree, tabs, bottom panel, status bar), `Editor.swift` (Runestone editor, completions, line commands), `Terminal.swift` (SwiftTerm), `Sheets.swift` (languages, new project, Git, settings) | iPadOS 26 look: `.glassEffect`, `.buttonStyle(.glass/.glassProminent)`, `GlassEffectContainer`, hover effects, context menus. |

The Android app (`polyglot/app`, Kotlin) has the same parts. When something is unclear here, its Kotlin
counterpart (`polyglot/core/src/main/kotlin/...`) is the reference: `Problems.kt`, `Git.kt`, `LspClient.kt`,
`Projects.kt`.

## Life of the app

**Start** (`AppModel.start`):
1. `pg_set_log_handler`: every lxl log line goes to *Settings → lxl log*.
2. `checkJit` → `pg_jit_prepare`. In the simulator, memory is made executable with mprotect (mode 2). On a
   device a debugger must be attached (`CS_DEBUGGED`). A 16 KB debugger region is then tried (TXM, mode 1),
   falling back to mprotect (mode 2, older iOS). If that probe ended the app last time, a UserDefaults flag
   (`jitProbeRunning`) says so, and the user sees why instead of a crash loop.
3. `LinuxSystem.prepareCodeMemory` (TXM only): the session opens if Debian is there, `pg_plan_prepare` makes
   all the code memory `lxl-plan.txt` says programs need (plus spare spans for new files), then `pg_detach`
   lets StikDebug go. Nothing after this asks the debugger anything ([code-plan.md](code-plan.md)).
4. No Debian yet → *Download and Set Up*. Otherwise (also when only unpacked: a relaunch stopped the setup)
   setting up goes on and the app is ready. Installs a relaunch stopped (`pendingInstalls`) start again.
5. Which languages are installed (and their versions) comes from the last launch (UserDefaults `languageStatus`,
   kept with the date of Debian's `.polyglot-rootfs`, so a new Debian is checked anew). Checks start programs
   (a JVM, node, rust-analyzer), and on the iPad each needs code memory, so they run only after an install
   (for that language and what it needs) and from the refresh button of the Languages page. Until 2026-12-27
   every launch checked every language: on the iPad that charged the plan for all of them, and the self-test
   counted their missing code against the step that ran first.

**Relaunch**: when a program found no prepared code memory (`pg_missing() > 0`, checked on each lxl log line),
the plan is written and a banner asks for a relaunch through StikDebug. The plan is also written when the app
goes to the background.

**Debian download** (`LinuxSystem.install`):
`docker.io/library/debian:trixie-slim`, arm64 manifest, layers checked by sha256 (`Registry.swift`). They are
unpacked into `rootfs.partial` with `untar_gz` (C, `linux-layer/app/untar.c`), then moved into place. The
Polyglot files go to `/opt/polyglot` (`lib.sh`, `ios-lib.sh`, `ios/setup.sh`, `ios/bashrc`,
`ios/bin/{dpkg-deb,python-launcher}`). Then `bash /opt/polyglot/ios/setup.sh` runs through lxl. It writes
resolv.conf, apt settings, the dpkg-deb diversion and the profile (`NODE_OPTIONS=--jitless`). Two marker files
record progress: `.polyglot-extracted` and `.polyglot-rootfs`.

**Session**: `pg_session_open(root)`, then `pg_mount("/root/projects", Documents/Projects)`. The projects
are ordinary files in the app's Documents, so the Files app sees them (`UIFileSharingEnabled`,
`LSSupportsOpeningDocumentsInPlace`).

**Installing a language** (`Toolchains.install`):
1. Its dependencies are installed first (`requires`; `base` and `build` are components).
2. The language folder is copied into `/opt/polyglot/languages/<id>`.
3. Then this runs through lxl:
   `cd /opt/polyglot/languages/<id> && POLYGLOT_LANG=<id> bash -c 'set -euo pipefail; . /opt/polyglot/lib.sh; . /opt/polyglot/ios-lib.sh; . ./<install script>'`

Installs are serialized by an actor lock. `check` from the spec decides "installed". The output is kept per
language (*Languages → language → Install log*).

**Run / Build / Test / Check** (`Workspace.run`):
1. All files are saved.
2. The template's command is taken (`Projects.command`).
3. It runs as `bash -l -c <Projects.script(cmd)>` on a new **terminal session** (a tty from lxl), so
   interactive programs work.
4. When it ends, the transcript (ANSI stripped) goes through the spec's error parsers into *Problems*.

**Terminal** (`LinuxSystem.terminal`): `pg_tty_new` + `bash --rcfile /opt/polyglot/ios/bashrc -i`,
`TERM=xterm-256color`. The bashrc turns job control off through `PROMPT_COMMAND`: lxl has no process groups,
and bash with job control stops its children (see troubleshooting). Keys from SwiftTerm go to `pg_tty_input`,
size changes to `pg_tty_resize`. ^C is the tty's: SIGINT to the foreground program. A second ^C within 3 s
sends SIGKILL.

**Language server** (`Workspace.startLsp`):
1. `LinuxSystem.process` starts the spec's `lsp.command` with stdin/stdout pipes. stderr goes to the log.
2. `LspClient` speaks JSON-RPC: initialize, didOpen/didChange/didSave, publishDiagnostics, completion (+
   resolve for auto-imports), hover, signatureHelp, definition, formatting.
3. Diagnostics are merged with build problems per file.

**Demo mode** (`-demo`, optionally `-screen run|terminal|problems|languages|new|settings|git`): `DemoRunner`
stands in for Linux. It gives canned status/version answers, makes sample projects from the real templates,
and feeds a canned terminal. CI uses it for simulator screenshots. lxl itself is not exercised there.

## Threads and actors

- UI and models: main actor.
- `LinuxSystem.exec` polls pipes on a background thread and ends with `pg_wait`. A timeout first writes `pg_dump` (every Linux process and where each thread is) into the lxl log, then kills everything the program started. First start: `setup.sh` gets 3 tries of a minute (it takes a second; it hung on the Mac test machine, see testing.md).
- Each Linux thread is a host pthread created by lxl. Kicks between them use `SIGUSR1` (`KICK_SIG`). So the
  app must not use SIGUSR1 itself. A thread stopped for a fork gets `SIGUSR2` (`HOLD_SIG`).
- A new pthread starts with its creator's signal mask. The app starts programs from Swift/GCD worker threads,
  which block most signals. So `lxl_thread_altstack(1)` (the first thing every program thread does) unblocks
  SIGUSR1, SIGUSR2 and the crash signals. Before that, a kick never woke a thread waiting in epoll/poll:
  cmake (libuv) waited forever for a child that had ended (build 41 on the iPad, run 52541951606 in the
  simulator), while the command-line runs (main thread, nothing blocked) passed. `LXL_TEST_BLOCK_SIGNALS=1`
  makes the command-line lxl start that way, to test it under qemu.
- `TerminalProcess` has a reader thread on the tty's output fd. It hands bytes to the main actor
  (`TerminalSession.feed` → SwiftTerm).

## Files on the device

| Path | What |
|---|---|
| `Application Support/Linux/rootfs/` | Debian (≈ 80 MB base, several GB with languages) |
| `Documents/Projects/<name>/` | Projects (visible in Files), `.polyglot.json` per project |
| UserDefaults `editorSettings` | Editor settings (JSON) |
| UserDefaults `jitProbeRunning` | Set while the debugger probe runs (crash detection) |
