# Troubleshooting

Each entry: what you see → why → what fixed it (or what to do). Newest first within a section.

## lxl messages

**`lxl: … needs code memory that was not prepared at launch`**, **`JIT memory … was not prepared at launch`**,
banner "Relaunch Polyglot through StikDebug"
Normal after something new (a language install, a program never run before): lxl prepares code memory only at
launch ([code-plan.md](code-plan.md)). Close Polyglot and open it through StikDebug again; the launch log
(Settings → lxl log) then says "prepared N MB … in M spans". If the same program keeps failing after relaunches,
look in `Application Support/Linux/lxl-plan.txt` for its `s` or `w` lines (and `LXL_PLAN_MAX_MB`, default 1536:
the budget may be used up).

**SIGTRAP (signal 5) at `brk #0xf00d` with x16 = 1**, the app frozen for about 2 minutes before
A request to the debugger got no answer. Since the code plan this can only happen at launch. If it does: is
StikDebug still in the foreground while Polyglot starts, and is its script assigned to Polyglot?

**`lxl: program crashed: … pc = … (host libsystem_pthread.dylib: …)`**, the whole launch ends
A crash in the host's own code (lxl or the system's libraries), not in a program: the report names the host
library and symbol and lists the callers (`#1`, `#2`, …). Seen once on the Mac (2026-12-26, JDK install after a
relaunch: in libpthread, writing to another thread's structure). Cause not found yet; send the lxl log.

**rustup-init (or another program that forks) crashes in `getenv`** with a garbage fault address
Was: a forking parent with more than 256 MB of memory gets no snapshot (lxl's fork runs the child on the parent's
memory) and Rust's child set `environ` before `execvp`. lxl now puts `__environ` back after such a fork
(2026-12-26). If it happens again, `LXL_TRACE=1` shows "fork: more than 256 MB to save".

**`lxl: system call N not supported (ENOSYS)`**
The program used a Linux system call lxl does not implement. The program usually copes (falls back) or fails.
Look up N in `src/linux_abi.h` or the kernel's `include/uapi/asm-generic/unistd.h` (arm64 uses the generic
table), then implement it in `src/sys.c` (`lxl_syscall`'s switch). Test it with a small C program
([testing.md](testing.md)). Examples fixed this way: 84 `sync_file_range` (dpkg), 232 `mincore` (apt),
102/103 `getitimer`/`setitimer`, 115 `clock_nanosleep` with `TIMER_ABSTIME` (python's `time.sleep` got
EINVAL, so ^C never reached it).

**`lxl: <path>: not a position-independent 64-bit arm program`**
A fixed-address (`ET_EXEC`) program. It cannot be loaded on macOS/iOS. See
[languages.md](languages.md#what-cannot-run-and-why). Known cases: `python3.X` (use the launcher), gcc's driver
and `cc1` (use clang), Go programs, `rust-lld`.

**`lxl: child: not found`** after `execve("/proc/self/exe", …)`
`/proc/self/exe` as an execve path is not supported. Still open. A program doing this needs it added to
`src/path.c`/`sys_execve`.

**A crash report with a library and offset**, e.g. `pc = 0x4001... (cargo+0x819660)`
lxl prints where the program crashed; the offset is the file's own address (since 2026-12-25; before, it was the
file offset, which differs by 0x10000 in rustup's binaries), so `objdump -d --start-address=0x819660 FILE` and
`nm FILE | sort` name the function. Since 2026-12-26 the report also lists the callers from the frame records
(`#1 = … (libc.so.6+0x2225c)`; a program built without frame pointers gives fewer or wrong ones) and names host
code as `(host LIBRARY: SYMBOL+off)`. A label after the fault address says where it happened: none for a program
thread in program code, "(in lxl)" for a program thread inside lxl, and none with the whole launch ending
("lxl exit -11") for a thread of lxl's own (the kicker, a thread that already left its program). How the Rust 1.101 crashes were found, in this order (each step a few
seconds to a minute under qemu):
1. Run the same program under plain qemu without lxl (`qemu-aarch64 -L ROOT ROOT/path/prog args`, `HOME` set).
   If it works there, the bug is lxl's.
2. `LXL_X18_ONLY=0:100000000` (every x18 rewrite, with the real x18 kept in step) and `LXL_X18_ONLY=0:0` (none).
   Works with none: a wrong x18 rewrite; bisect lo:hi with a script that prints crash/ok (the rewrite that
   breaks it is logged when hi = lo + 1). Works with all mirrored but not normally: something uses the real
   x18 behind the slot (that was `mrs x18, tpidr_el0`).
3. `pc is in an lxl stub:` in the report: the stub's instructions and its branch back (`-> lib+0x...`) say which
   program instruction it stands for.
4. `--trace` for the system calls before the crash (e.g. which config files cargo read, getuid before
   OpenSSL started).
Then a small C program in `linux-layer/test/` that reproduces it (inline asm for instruction forms), failing
before the fix and passing after, added to `ci/macos.sh` and `app/tests.c`.

**node/npm crashes at once in `memset` called from libuv (`uv_set_process_title`)**
libuv overwrites the argv area with the process title and expects Linux's start-stack layout (argv[0] lowest,
strings one after another). lxl laid them out the other way round until 2026-12-25 (`start_stack` in
`src/main.c`); `test/misc.c` run with arguments checks it.

**`lxl: fork: other threads did not stop within 2 s; going on`**
A program with threads forked while one of its threads was in a system call that lxl's fork does not know as
waiting (`waits_writing` in `sys.c`). The fork waits 2 s, then the child runs while that thread is still loose,
and what the call writes may be undone. Add the call (with the memory it writes) to `waits_writing`. Was
`epoll_pwait` (tokio in rustup/cargo, fixed 2026-12-25, `test/forkepoll.c`).

**A step hangs with no output under qemu**
With `E2E_TIME_FACTOR=10` a hanging install waits up to 4 hours for lxl's thread dump. Run the step alone with
`--timeout 600` (see [testing.md](testing.md)); the dump lists each process and the call each thread waits in.

## Install / apt / dpkg

**An install ends at once with exit 100 and prints nothing** (found with `e2e --session`, 2026-12-26)
An earlier `apt-get update` was cut off (a method that needed a relaunch), leaving some package lists but not
all. `ios-lib.sh`'s `apt_install` wrapper took "any list there" as ready, skipped the update and ran
`apt-get -s install` to see whether Python comes along; that failed on the missing lists, and under
`set -euo pipefail` (with its errors sent to /dev/null) the whole script ended. Now both use `apt_lists` from
`lib.sh` (lists complete and from the last day: our stamp, touched only after an update that worked), and the
simulated install may fail without ending the script.

**`dpkg: dependency problems prevent configuration of …`**, `Package … is not installed`, at the start of an install
(iPad, 2026-12-26)
An earlier install was cut off (a program that needed a relaunch, the app closed) after dpkg had unpacked some
packages but not their dependencies. `apt_install` ran `dpkg --configure -a`, which fails on exactly that, and
stopped, so every later install failed the same way. Now it runs `apt-get install -f` when the configure fails
(fetches and installs the missing ones, then configures), and shows that as "finishing an install that was cut off".

**`E: Release file for … InRelease is expired (invalid since …)`**, after `Hit:` lines (iPad, 2026-12-25)
Debian's image ships apt lists of its build day (2026-12-17 here). The app's unpacker (`linux-layer/app/untar.c`)
did not keep file times, so they had the time of unpacking; apt asks the server "changed since <the list's
time>?", the server said no, and apt kept the image's lists for good, until they expired a week after the image
was built. Found with `date -u` (right) and the lists' `Date:` lines (2026-12-17, files dated that day's
evening). Fixed: untar keeps modification times (files, directories, links, pax `mtime`); `apt_update` in
`lib.sh` removes lists apt cannot use (expired, not valid yet, broken) and fetches them again once (that
repairs a Debian unpacked before the fix), and says which time Linux sees if they still look expired. The Mac
e2e never showed it: it unpacks with Python's tarfile, which keeps times.

**`/usr/bin/python3.13: not a position-independent 64-bit arm program` in a postinst** (installing node,
cmake, …)
A package pulled in `python3.X-minimal` as a dependency, and its postinst ran Debian's python before the
launcher existed. Fix (2026-12-25): `ios-lib.sh` wraps `apt_install`, simulates the install, and puts the
launcher in first. If it still happens, run `python_launcher 3.X` by hand, then
`dpkg --configure -a && apt-get -f install`.

**`E: Unlocking the slave of master fd 12 failed! - unlockpt (22: Invalid argument)`**
apt/dpkg wanted a pseudo-terminal for its log. lxl's tty is not a real pty. Fix: `Dpkg::Use-Pty "0";` in
`/etc/apt/apt.conf.d/99polyglot` (`guest/setup.sh`).

**dpkg's debconf postinst scripts die with SIGSEGV/SIGILL** (ca-certificates, …)
`sh` set a SIGCHLD handler, then exec'd perl. lxl kept the handler's address, which pointed into sh's old
memory, so the next SIGCHLD jumped there. Fix (2026-12-24): `execve` resets caught handlers to default, keeps
ignored ones, and clears the sigaltstack, as Linux does (`test/execsig.c`).

**dpkg hangs unpacking a package**
Debian's `dpkg-deb` forks a child that writes into a pipe the parent reads, without exec. lxl runs a forked
child until it execs or exits while the parent waits, so that deadlocks. Fix: `guest/dpkg-deb.c` does the same
in one process (`dpkg-divert`ed over the original, which stays as `dpkg-deb.distrib`).

**Everything after one failed language fails too** (e2e)
dpkg was left half-configured. e2e retries `dpkg --configure -a && apt-get -y -f install` once. Read the first
FAIL in `results.txt`, not the later ones.

**Files that differ only in case go missing** (e2e on macOS)
APFS on macOS is case-insensitive by default, while Debian (`linux-libc-dev`'s netfilter headers) has such
files. `e2e/ci.sh` makes a case-sensitive volume. iOS app containers are case-sensitive.

## Terminal

**An interactive bash runs builtins but hangs on every external command**
bash with job control puts each command in its own process group and waits for the terminal. lxl has no real
process groups, so the child stops. `set +m` in an rcfile does not help: bash turns job control back on after
reading its startup files. Fix: `guest/bashrc` sets `PROMPT_COMMAND="set +m…"`. It runs before every prompt,
after the startup files (checked with strace on Linux bash 5.2: no more `setpgid` in the children).

**^C does nothing in a program**
Check the program has a SIGINT handler or default action (`--trace` shows the `rt_sigaction`). The tty sends
SIGINT to the foreground program. For a shell without job control that is the whole session minus the shell.
A second ^C within 3 s sends SIGKILL.

## The app

**The screen hangs during an install or while Debian is set up** (iPad, until 2026-12-26)
With `LXL_LOG_EXEC=1` lxl logs every program started (hundreds a second while dpkg works). Each line went to the
main thread on its own, and the setup screen built its Share button's text by joining the whole log (2000 lines)
at every redraw. Now the lines come in batches a few times a second (`LineBatch`, `lxlLogLines`) and Share
shares `Documents/lxl.log`. (Whether that was all of the hang is not confirmed on the iPad yet.)

**A build hangs in the app but passes from the command line (cmake, until 2026-12-29)** → The dump showed cmake
in system call 22 (`epoll_pwait`) and its child clang already ended. Program threads had inherited a GCD
thread's signal mask, so lxl's wake-up signal (SIGUSR1) never reached them. Fixed in `lxl_thread_altstack`; lxl
logs "program threads were started with SIGUSR1 blocked" when it unblocks them. A program that waits in
epoll/poll/futex for something that has already happened: think of signals first.

**"JIT is needed"** → No debugger attached. Launch through StikDebug with `universal.js` ([device.md](device.md)).
**"Polyglot ended while asking the debugger for code memory last time"** → The probe's `brk #0xf00d` killed the
app (the debugger was attached without the script). Attach with the script, then *Check Again*.
**App stuck ~2 minutes, then Linux programs fail** → A fault reached the debugger (seen in the test app before
per-thread exception ports). Should not happen now; if it does, note the step and look at the lxl log.
**"program crashed: signal 5 (Trace/breakpoint trap) … (in lxl)" with x16 = 1** → lxl asked the debugger for code
memory (`brk #0xf00d`: x0 = address, x1 = size) and nobody answered: StikDebug no longer serves the app. Seen on
the owner's iPad (2026-12-25) during the Java install, after long UI freezes during installs (while the debugger
works on a breakpoint the whole app stands still). Why the debugger stopped is not known yet; the log file has times
and "the debugger took N s" lines since c32c531. Relaunch through StikDebug.
**"Setting up Debian (try 2 of 3)" for minutes** → Seen on the owner's iPad (2026-12-25, build 32084fc): try 1
hung or failed, and try 2 hung past its minute, because the app waited for a killed program that did not end.
Cause not known yet (also hung twice on the Mac before). Since then a killed step is given up after 20 s, the
setup card shows the last log lines and *Share Log*, and every log line is written to `lxl.log` in the app's
Documents (Files app, next to Projects; the previous start's is `lxl-previous.log`), so it survives closing the
app by force. Read the dump at the end (`lxl: process … thread …: last call …`) for where it hung.

## Building

**`Validate plug-in "SwiftTermBuildInfoPlugin"`, BUILD FAILED** → xcodebuild needs
`-skipPackagePluginValidation` (`app/ci.sh` passes it).
**`KeyError: 'build'` in e2e** → The `build` component's folder was git-ignored (an old `build/` rule) and
never committed. `polyglot/.gitignore` now has `!app/src/main/assets/languages/build/`.
**Swift compile errors in UI files only on the Mac** → Type-check Core/Platform on Linux first
([build.md](build.md#checking-on-linux)). For UI files, read the package sources: required protocol members
(Runestone `Theme`, SwiftTerm `TerminalViewDelegate`) have no default.
**Safety check refuses a command** with an inline `bash -c "… rm …"` → Put the script in a file instead of
inlining it.
