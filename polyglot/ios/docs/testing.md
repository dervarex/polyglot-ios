# Testing

Testing goes from fast and narrow to slow and broad. Start at the top, and only move down when the step above
passes:

| Level | Where | Time | Use it for |
|---|---|---|---|
| A small C program per system call | local, lxl under qemu | seconds | every new or changed system call (`test/*.c`) |
| `lxl-session` | local, qemu | 1–5 min | the app API: sessions, terminals, ^C, window size |
| A single Debian program | local, qemu | seconds to minutes | "does X start at all" (`clang --version`) |
| `polyglot-ios-e2e` | GitHub macos-26 | 10–60 min | every language installed and its templates built/run/tested, on real arm64 |
| `polyglot-ios-app` | GitHub macos-26 | ~15 min | the app compiles; screenshots in the simulator (demo mode) |
| `polyglot-ios-app` with `--selftest rust,java` | GitHub macos-26 | +20–60 min | the app's own install/project/run code with real Debian in the simulator (Settings → Self-Test) |
| Settings → Self-Test on the iPad | the owner's iPad | 30 min + | everything above with TXM code memory and relaunches; the owner shares one report |
| LxlTest / Polyglot on the iPad | the owner's iPad | — | TXM code memory, real-device timing and memory |

Lessons from earlier rounds (the cargo work took 4–5 hours, mostly waiting):
- Keep slow runs (qemu sessions, Mac CI) **in the background** and write the next part meanwhile. Never sit
  in a sleep loop.
- Test a new system call with a **small C program**, not with apt or a whole bash session. Under qemu, apt
  takes minutes, and a failure is buried in its output.
- Send heavy end-to-end runs to the **Mac runners**. They are real arm64 with no emulation, so the programs
  run fast (the setup takes a few minutes).
- But keep every Mac step **short-limited**: Mac minutes count 10x in this private repo. On 2026-12-25 two e2e
  runs hung (22 and 100 min) and used up the account's Actions minutes; after that GitHub refused to start
  any job ("spending limit needs to be increased"). The job limit is now 90 min, a setup try 1 min, and a hang
  prints where it hangs (below), so one round is enough to see it.

## lxl's test programs (`linux-layer/test/`)

| Program | Checks |
|---|---|
| `hello.c` | files, directories, memory, time |
| `threads.c` | pthreads, mutex, condvar, TLS, join |
| `crash.c` | a crashing program ends, lxl does not |
| `spawn.c` | posix_spawn with a pipe, fork+exec, vfork, a missing program, `#!` scripts, a dash pipeline |
| `forkstress.c` | threads forking + exec'ing at once while others start/join threads (cargo's pattern) |
| `net.c` | TCP/UDP on 127.0.0.1, sockopts, sendmsg/recvmsg, names via lxl's DNS (`--strict` on CI) |
| `alarm.c` | setitimer/alarm, SIGALRM handler, interval timer, default action (exit 142) |
| `execsig.c` | execve resets caught handlers, keeps ignored ones |
| `sleepabs.c` | clock_nanosleep TIMER_ABSTIME (python's `time.sleep`), EINTR on a signal |
| `epollet.c` | edge-triggered epoll with the reader on another thread (tokio): data after the read must wake the waiting thread (rustup's downloads stalled without it) |
| `forkepoll.c` | fork while another thread waits in epoll_wait (tokio's idle threads while cargo/rustup run rustc or cc): the fork must not wait for that thread, and the event it gets while the child runs must survive lxl putting the parent's memory back |
| `x18.c` | instructions that name x18 (Apple's platform register, moved to a slot by lxl): 18 also in a non-register field (`ror w18, w18, #0x12`, `add x18, x18, #18`, `madd` with x18 as accumulator), `br x18` as a jump table with x16 live and to another function, `mrs x18, tpidr_el0` / `msr tpidr_el0, x18`. Each of these broke cargo or rustc 1.101 (2026-12-25) |
| `jit.c` | write+exec memory as the JVM's code cache uses it (src/jit.c): committed with MAP_FIXED inside a PROT_NONE reservation, code written by memcpy and by every store kind (byte/half/word/double, pairs, pre/post-index, register offset, SIMD q/d, store-release, compare-and-swap, fetch-add, exchange, memset with `dc zva`), run, patched while another thread runs it, 100000 single-instruction writes timed, unmapped and mapped again as plain memory. Every store kind three times (with TXM the 2nd and 3rd go through the stubs that replace store places, x16/x17/x30 as operands, flags kept), 4 threads storing through one instruction at once (a late fault at a place patched meanwhile). Run it with `LXL_FAKE_TXM=1` too (Mac CI: `jit-txm`, `fault-txm`; LxlTest on the iPad runs both with the real debugger) |
| `fault.c` | faults the program handles (the JVM's null checks, safepoint polls, stack banging): the SIGSEGV handler gets si_addr, si_code (MAPERR/ACCERR) and every register; it moves pc or unprotects the page; the program goes on with every register as the handler left it (x16, x17, x30, SIMD); a fault in generated code; without a handler the program still ends with SIGSEGV (a crash report is expected there) |
| `misc.c` | small calls programs make at start: getcpu (HotSpot), mincore (apt), sync_file_range (dpkg), xattrs answered "not supported" (coreutils `install`) |
| `ttyraw.c` | raw terminal mode, select, 1-byte reads (readline's way) |
| `session.c` | → `lxl-session`, the app API (below) |
| `abi_check.c` | compile-only: every Linux number in `src/linux_abi.h` matches the real headers |
| `cargo-test/`, `cargo-net/` | cargo packages for macOS CI (offline build/run/test; a crate from crates.io) |

Local run (x86_64 cloud session; ROOT is a Debian arm64 root, e.g. made by `ci/fetch.py` or unpacked from the
Docker image):
```sh
aarch64-linux-gnu-gcc -O1 -fPIE -pie -o ROOT/root/alarm test/alarm.c
qemu-aarch64 -L /usr/aarch64-linux-gnu build-linux/lxl --root ROOT --timeout 60 -- /root/alarm
qemu-aarch64 -L /usr/aarch64-linux-gnu build-linux/lxl --root ROOT --trace -- /root/alarm 2>trace.txt   # every system call
```
On macOS CI, `ci/macos.sh` builds the same programs with zig cc and runs them, printing `RESULT` lines.

## The app API: `lxl-session`

`build.sh` builds `lxl-session` from `test/session.c` with lxl linked in, as the app links it:
```sh
qemu-aarch64 -L /usr/aarch64-linux-gnu build-linux/lxl-session ROOT tty         # the full terminal test
TYPE_DELAY=25 qemu-aarch64 ... build-linux/lxl-session ROOT type $'\003' /bin/sh /root/x.sh   # type into one program
```
`tty` opens a session and runs programs side by side. It then starts an interactive bash on a tty and checks:
the prompt; typed commands; `stty size`; python receiving ^C as KeyboardInterrupt; erase in a canonical read;
^C stopping `sleep`; `exit 7`. A failed check prints the screen at that moment. ROOT needs bash, python3 and
`/opt/polyglot/ios/bashrc`.

Pitfall (cost a round): wait for output that the *program* prints, never for a word in the typed command.
The terminal echoes the command line, so a match can come from the echo before the program has started.

## End to end: `e2e/` (Mac CI)

`e2e/e2e.py` does what the app does, without the app:
1. Download Debian (same image).
2. Copy the guest files and run `guest/setup.sh`.
3. Install every supported language with the merged recipe, through the `lxl` command.
4. Build, run and test each template (comparing `expect`), run the error sample, and start the language
   server (initialize must be answered).

`e2e/ci.sh` builds lxl and the guest helpers and creates a **case-sensitive** APFS volume (iOS file systems
are case-sensitive, and Debian has files differing only in case). It then runs e2e.py with `--logs out/logs`.

- Workflow `polyglot-ios-e2e`, manual input `only: rust,python` for a subset, `txm: 1` for code memory as on
  the iPad (`LXL_FAKE_TXM=1`: JIT store places get stubs only in that mode). From here:
  `public/sync.sh --run e2e --only java --txm`. A step whose JVM crashed gets its `hs_err_pid*.log` appended
  to its log (registers, si_addr, the code around pc).
- Input `plan: 1` (`sync.sh --plan`, implies `--txm`): as the app since 2026-12-25 ([code-plan.md](code-plan.md)).
  Every lxl run is a launch that prepares the code plan (`work/lxl-plan.txt`, starting empty) and lets the fake
  debugger go at once. A step that found code memory missing (any lxl line with "relaunch through StikDebug")
  runs again, up to 3 times (the relaunches); the summary lists those steps, and `logs/lxl-plan.txt` is the
  plan at the end. A step that still fails runs once more with `--trace`, for its log only (`... (traced)`). The lxl workflow (`ci/macos.sh`) does the same for
  hello, spawn, rustc, cargo, jit and fault (`*-plan`, `*-plan-2` after a relaunch). `jit-plan` fails one check
  by design: mprotect of plain memory to exec cannot work after the detach.
- Input `plan: session` (`sync.sh --session`, 2026-12-26): the same, but steps share launches as in the app. One
  lxl process (a "launch") runs a bash loop (`/opt/polyglot/e2e-session/loop.sh`) that takes step numbers from a
  FIFO and runs `cmd-N.sh`; lxl's own lines (misses, crashes) go to its stderr and belong to the step that was
  running. A step that needs a relaunch ends the launch (the loop exits, lxl saves the plan); the next step
  starts a new one. Language servers and traced reruns get a launch of their own. Why: with one launch per step
  the plan ages ~50x faster than in the app and every program starts from a freshly prepared launch, so what
  goes wrong only after many programs in one launch (spans given back and fitted again, several copies at
  once) never showed; the iPad's first installs went wrong in ways the per-step runs had passed. The summary
  says how many launches there were. Local (qemu): `E2E_TIME_FACTOR=10 e2e.py --lxl <qemu wrapper> ... --plan
  --session`.
- Artifact `ios-e2e`: `results.txt` (RESULT lines), `e2e.txt` (all output), `logs/NNN-<step>.txt` (each step's
  full output). A crashing step also shows "lxl lines:", lxl's own messages from that step.
- A failed `dpkg` step is retried once with `dpkg --configure -a && apt-get -y -f install`.
- Step limits are for the Mac: an install 25 min, a build/run/test 20 min, setup 1 min. Under qemu set
  `E2E_TIME_FACTOR=10`, but then an install may take 4 hours before its dump: longer than a background job
  in a Claude session (2 hours), which is then killed without any output from the hanging step. When a qemu
  step hangs, run that step alone with a short `--timeout` instead (`Lxl.argv` in `e2e.py` shows how the
  command line is built; an install is `cd /opt/polyglot/languages/<id> && . lib.sh; . ios-lib.sh; . ./install.sh`).
- Every step runs with lxl's own `--timeout` (the step's limit minus 20 s). When it runs out, lxl first prints
  every Linux process and what each thread waits in (`lxl: process 1002 (parent 1001): /usr/bin/dpkg-divert`,
  `thread 1002: system call, last call wait4(260) ...`), so a hang shows up in the step's log.
- `setup.sh` gets 3 tries of a minute (the third with `--trace`), as in the app. If all fail, the run stops:
  every install needs it (without its `dpkg-deb` replacement, apt hangs at the first package).
- One broken language can leave dpkg in a bad state for the next ones, so read the *first* FAIL.

### Solved: setup.sh hung on macOS (2026-12-24/25)

Two Mac runs in a row hung in `setup.sh` with no output; under qemu it passed 20 of 20 times. The thread dump
(lxl `--timeout`) showed `grep` calling `mincore` again and again, 16 MB further up each time. gnulib's c-stack
finds its stack's end that way: it waits for ENOMEM. lxl's mincore said "mapped" for any address, so on the Mac
it never stopped. Under qemu the loop ended for other reasons. Since commit ea3c485 lxl asks the host whether the
range is mapped (`mem_host_mapped`: vm_region_64 on Apple, mincore on Linux); `test/misc.c` checks it. The next
Mac run (51758688354) passed setup.

## The app: screenshots in demo mode

`app/ci.sh` installs the simulator build and launches it as `-demo -screen <name>` in light and dark mode. It
saves PNGs to `out/shots/` (artifact `polyglot-ios-app-out`). Screens: `run`, `terminal`, `problems`,
`languages`, `new`, `git`, `settings`, `selftest`. Demo mode does not run lxl. Without `-demo` the real app runs
in the simulator, with lxl in mprotect mode (no code plan) and real Debian: the self-test below does that.

## The self-test (Settings → Self-Test)

The app's own end-to-end test, for the iPad, where nothing can be run from outside (`Model/SelfTestRunner.swift`,
`UI/SelfTestView.swift`). The owner picks languages and taps Start; the runner does what `e2e/e2e.py` does, with
the app's code (installs through `AppModel.installNow`, projects through `Projects.create` into `/root/selftest`,
not the project list, actions through `Projects.command`/`script`):

| Step | Passes when |
|---|---|
| `install <id>` | for the language and everything it needs; the install script and check pass (45 min limit) |
| `version <id>` | the spec's check passes and its version command exits 0 (its first line is shown) |
| `java stress` | 8 rounds of 2 `java -version` at once: 16 of 16 started |
| `<id>/<template> build/run/test/check` | exit 0; a run also prints the template's `expect` (20 min limit) |
| (any other step of a language) | is skipped (`skip`) when an install it needs failed |
| `<id> error on line N` | the spec's `selftest.errorFile` fails and names line N |
| `<id> language server answers` | `initialize` is answered (180 s) |
| `rust: build with a crate` | `cargo add itoa@1` and the cargo template's build pass |

- **Relaunches.** A step after which lxl counted code memory as missing (`missingCode` grew) stops the test with
  a `relaunch` result and the usual banner. After the relaunch through StikDebug, `AppModel.setUpDebian` calls
  `resume()` instead of `resumePending()`, and the same step runs again. A step that was running when the app
  ended (closed, or a crash) also runs again. Each step starts at most 3 times.
- **State** is `Documents/selftest.json` (languages, next step, tries, results, one line per launch with what was
  prepared and the memory). The **report** `Documents/selftest-report.txt` is rewritten after every step: device
  and commit (`PolyglotCommit` in Info.plist, set by `ci.sh`), launches, `RESULT ok/FAIL/rel` lines like the
  e2e's, relaunches, and for each failure the output lines that look like errors, its last 80 lines, and the
  last 200 lines of `lxl.log` that are not "program started" (`LXL_LOG_EXEC`) lines, then the last 15 of those.
  A step that hits its time limit is stopped after `pg_dump`, so the log ends with where every thread was.
  A step that passes while code memory was missing is recorded as ok, with what was missing (the plan prepares it
  at the next launch); only a failed step, or an install (a package script may have failed), asks for a relaunch.
  Until 2026-12-29 every miss did: 7 of the 12 relaunches of an all-language run on the iPad were stub memory
  that ran short while language servers worked anyway.
  While a step runs, the page shows how long it has been running and a *Skip This Step* button (usable after 5 s
  of a step, so that a second tap does not skip the next one): it calls
  `pg_dump`, stops only that step (a task of its own), and records it as `skip` with the last 400 log lines.
  The report prints the details of every result that has them: failures, steps skipped by hand (with where every
  program was) and relaunches (lxl's lines about the missing code memory). It is written again whenever the page
  opens, so a run from an older build gets what the newer one adds.
  A relaunch result names what lxl's log says was missing during the step (`needs code memory that was not
  prepared`; programs themselves only say "failed to map segment"). Each launch line also lists the log's
  preparation problems (spans not made, no room below 64 GB, the debugger refusing or gone).
- Stop kills the running program (exec stops it when its task is cancelled) and keeps the results.
- In the simulator (`app/ci.sh` with `SELFTEST=rust,java`, or `public/sync.sh --run app --selftest rust,java`)
  the real app is launched with `-selftest rust,java`. It sets up Debian and starts the test by itself, is
  closed and opened again after the 4th result (it must go on with the step it was in), and the report and lxl
  logs end up in the `polyglot-ios-app-out` artifact (`selftest-*`). Debian goes on a case-sensitive volume
  there (`Application Support/Linux` is a link to it): the simulator keeps app data on the Mac's case-insensitive
  APFS, and dpkg failed on perl-modules' files that differ only in case. The simulator has no code plan, so
  relaunches for code memory are only tested on the iPad. First green run: 52002912658 (Rust and Java, 23 of 23,
  13 min, closed and opened again during `install rust`).
- `-demo -screen selftest` shows the page with made-up results (screenshot `selftest-light.png`).

## LxlTest (kept for experiments)

`linux-layer/app/` is a small Objective-C app that runs `app/tests.c` on launch and shows a copyable report,
including memory footprint. It carries a Debian root with rustc as `rootfs.tar.gz`. It is built by `ci/ios.sh`
in `polyglot-linux-layer.yml` (artifact `LxlTest-ipa`). Each step is recorded before it starts, so a step that
killed the app is reported at the next launch (Reset tries it again). `build/lxl-tests BUNDLE DOCS` runs the
same sequence on the command line.

To try something new on the device (a JVM, see [jvm.md](jvm.md)), add a step to `app/tests.c`. Put what it
needs into the root via `ci/fetch.py` / `ci/pack-rootfs.py`, push, start `polyglot-linux-layer.yml` by hand
and install the IPA from the run.
`LXL_FAKE_TXM=1` imitates the debugger's code memory (memfd mapped twice) on Linux and macOS.
