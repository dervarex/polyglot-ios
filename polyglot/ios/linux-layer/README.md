# lxl: Linux arm64 programs on macOS/iOS without a VM (Polyglot iOS test version)

Option B from the iPad plan: Debian's own arm64 programs (rustc, cargo, gcc, …) run directly on the Apple
CPU. lxl loads a program and Debian's dynamic linker into its own process, replaces every Linux system call
instruction (`svc #0`) with a branch to a stub, and does the call with the host's functions (paths inside a
Debian root, flags, structures and error numbers converted). No emulation: the program's code runs as it is.

**Status (test version):** Debian `ls`, threads, `rustc --version`, `rustc --emit=obj` and, since 2026-12-24,
`rustc main.rs -o main` (linking through lxl's own `cc` and binutils' `ld`, several Linux processes in one host
process) run on Linux arm64 (test build), macOS (GitHub runner) and the iPad; cargo (offline) on Linux arm64,
macOS and the iPad; cargo with crates from crates.io (network sockets, DNS) on Linux arm64, macOS and the iPad.
Since 2026-12-24 also signals between processes, terminals (`src/tty.c`), timers, and an API for apps
(`lxl_session_open`, `lxl_spawn`, …) that Polyglot for iPad (`../app`) is built on; apt/dpkg, node, python,
clang and OpenJDK's Zero VM run (see `../docs/`).

## What it does

| Part | File | |
|---|---|---|
| Loader | `src/main.c` | PIE programs only (ET_DYN: Debian builds everything so); non-PIE needs the low 4 GB, which Apple reserves. Start stack with argv, env, auxv like the kernel. Crash report with library + offset. |
| Patching | `src/code.c` | `svc #0` in executable sections → `b stub`; stubs within ±128 MB (a pool after each image, else nearby). Code from `mmap(PROT_EXEC)` of a file is copied, patched, then made executable. |
| System calls | `src/sys.c` | ~130 calls: files, directories, memory (brk emulated), time and timers (itimers, absolute sleeps), threads (`clone` → host thread, futex), processes (fork, vfork, posix_spawn, execve incl. `#!` scripts, wait4/waitid), signals (per-process handlers, delivered at system-call exit through an `rt_sigframe`; execve resets caught ones), pipes, Unix socket pairs, poll/epoll/eventfd, … |
| Terminals | `src/tty.c` | A terminal per app session: line discipline (canonical mode, echo, erase, ^C/^Z/^\\ → signals to the foreground, a second ^C within 3 s → SIGKILL), window size (`TIOCGWINSZ`, SIGWINCH), raw mode for readline. |
| App API | `src/lxl.h` | `lxl_session_open(root)`, `lxl_mount(guest, host)`, `lxl_spawn` (argv, env, cwd, three fds or a terminal), `lxl_wait(pid, ms, &code)`, `lxl_signal`, `lxl_dump` (every process and where each thread is, into the log: for a hang), `lxl_tty_new/input/resize/close`, `lxl_log_hook`. Several programs run side by side in one session; `test/session.c` tests it (`lxl-session`). |
| Network | `src/net.c` | TCP/UDP sockets (IPv4, IPv6, Unix paths) with Linux addresses, options and message flags converted; DNS answered by lxl with the host's resolver. |
| Processes | `src/sys.c`, `src/mem.c` | See [Processes](#processes). |
| Memory | `src/mem.c` | What each process mapped (and whether it is private writable memory), given back when it ends. |
| `cc` | `tools/cc.c` | A Linux program put into the root as `/usr/local/bin/cc`: links like gcc by running `ld` (see [Linking](#linking)). |
| Paths | `src/path.c` | The root directory is `/`; symlinks resolved inside it (absolute ones too). |
| Entry | `src/entry.S` | Saves/restores every register around a call (as the kernel does); thread start. |
| Probe | `src/probe.c` | Questions about the host: can written memory be made executable (mprotect / MAP_JIT)? Do `TPIDR_EL0` (Linux thread pointer) and `x18` (a normal register for Linux code, reserved on Apple) survive thread switches and system calls? |

## Build and test

```sh
brew install capstone && ./build.sh         # on a Mac: build/lxl, build/lxl-probe
python3 ci/fetch.py rootfs                   # Debian 13 arm64: coreutils, dash, binutils, libc6-dev + rustc, cargo 1.85 (~900 MB)
build/lxl --root rootfs -- ls -la /
build/lxl --root rootfs -- /opt/rust/bin/rustc --version
build/lxl --trace ...                        # every system call on stderr
```

Here (x86_64 Linux) the Linux build runs under qemu-user:
`CAPSTONE=<dir with include/ and lib/libcapstone.a> CC=aarch64-linux-gnu-gcc OUT=build-linux ./build.sh` (Capstone from
Debian's arm64 `libcapstone-dev`) then `qemu-aarch64 -L /usr/aarch64-linux-gnu build-linux/lxl --root rootfs -- …`.
`CC="python3 -m ziglang cc -target aarch64-macos" OUT=build-mac ./build.sh` checks that the macOS build compiles.
`aarch64-linux-gnu-gcc -fsyntax-only test/abi_check.c` checks every Linux number in `src/linux_abi.h` against the real headers.

`ci/macos.sh` (run by `.github/workflows/polyglot-linux-layer.yml` on a macOS arm64 runner) builds, runs the
probes and the Linux programs, and prints `RESULT` lines.

## Processes

All Linux processes of a run live in the one host process (iOS allows no other). Each has its own file table
(Linux fd → host fd, close-on-exec flags), working directory, pid and memory space; threads know their process.
- `vfork` and `posix_spawn` (`clone` with `CLONE_VM|CLONE_VFORK`): the child runs on a new host thread in the
  parent's memory; the parent waits until it calls `execve` or ends (as on Linux).
- `fork`: an address space cannot be copied inside one process, so fork works like vfork, plus: the parent's
  private writable memory (heap, data, all thread stacks, libraries' data, also inside TXM code memory) is saved
  before the child runs and put back afterwards, so a child that runs code and exits without exec (dash's builtins
  in a pipeline) leaves no trace. Only pages in memory are copied (`mincore`; 1–10 MB for cargo and rustc); pages
  that were not and that the child wrote become zeros again. Over 256 MB: only the used stack comes back, and
  glibc's `__environ` (found in libc.so.6's dynamic symbols): Rust's `Command` sets it in the child before
  `execvp`, and the parent would keep the child's array, which it frees right after.
  One fork at a time per process (another forking thread waits), and none while a vfork child runs on it.
- `fork` in a program with several threads (cargo starts each rustc from one of its job threads): the program's
  other threads are held until the child calls `execve` or ends, since for the child they do not exist and glibc's
  fork changes their locks in the child (see `knowledge/linux/glibc.md`). A thread in program code is stopped with
  a signal (it waits on its signal stack); one in a system call waits when the call returns. What a call that
  is still waiting meanwhile (`read`, `wait4`, `ppoll`, …) writes is not undone when the memory is put back, nor
  is a thread's own exit (its thread id cleared for `pthread_join`). `test/forkstress.c` checks this: 4 threads
  fork + exec at once while 2 others start and join threads. Those waiting calls are listed in `waits_writing`
  (`sys.c`) with what they write; a thread in any other call is waited for, at most 2 s ("fork: other threads did
  not stop within 2 s; going on"), and then runs alongside the child and loses what it wrote. A call that can
  wait long must be in that list: `epoll_pwait` was missing until 2026-12-25 (tokio's idle threads; cargo and
  rustup lost epoll events, `test/forkepoll.c`).
- `execve` gives the process a new memory space with the new program (`#!` scripts: their interpreter).
- A memory space is given back (its memory, its code; with TXM its library spans are kept for reuse) once no
  process uses it and no thread runs in it.

## Linking

Debian's gcc driver, `collect2` and `cc1` are fixed-address programs (ET_EXEC), which cannot run here (nor can
`rust-lld`); binutils' `ld.bfd` is position-independent. `tools/cc.c` is a link-only `cc`: it adds what gcc would
(`Scrt1.o crti.o crtbeginS.o … -lgcc -lgcc_s -lc … crtendS.o crtn.o`, `-pie`, the dynamic linker) and runs `ld`.
That is what rustc needs (`rustc main.rs` → `cc` → `ld`); compiling C needs `cc1` and is not possible this way.
The root carries `binutils`, `libc6-dev` and `libgcc-14-dev` for it, not gcc.

## cargo

The official cargo 1.85 (position-independent) is in `/opt/rust/bin`, with `rustc`, `rustdoc` and `cargo` linked
into `/usr/local/bin`. `test/cargo-test` (a package with a path dependency, a build script and a unit test) is
built, run, tested and built with `--release`, offline (macOS runner: build 2.9 s, `--release` 1.4 s).
`test/cargo-net` depends on `itoa` from crates.io: cargo downloads the index entry and the crate over HTTPS into
an empty `CARGO_HOME`, builds and runs it (see Network).

## Network

`src/net.c`: the program's sockets are host sockets; Linux socket addresses (16-bit family, AF_INET6 = 10), option
levels and names (`SOL_SOCKET` 1, `SO_*`, `TCP_KEEPIDLE`, …), message flags and `struct msghdr` are converted, and
`SO_ERROR` values become Linux error numbers. `AF_NETLINK` is refused (glibc then assumes IPv4 and IPv6 exist).
- DNS: the root's `/etc/resolv.conf` names `127.0.0.53`. A UDP socket the program connects there is answered by
  lxl: a host thread reads the DNS questions (A and AAAA), asks the host's `getaddrinfo` and writes the answers,
  so names resolve as the system does (VPN, private relay, …) without a resolver file from the host.
- HTTPS: the root has Debian's `ca-certificates` as `/etc/ssl/certs/ca-certificates.crt` (made by `ci/fetch.py`,
  as its install script would). Behind a proxy: `https_proxy` and, for its CA, `CARGO_HTTP_CAINFO`.
- `test/net.c`: TCP (non-blocking connect, poll, `SO_ERROR`, accept4, sendmsg/recvmsg, refused), UDP, names
  (`--strict`, used on the Mac CI: a made-up name must be unknown; networks whose DNS answers every name exist).

## Status (2026-12-22, GitHub macos-15 runner, M2)

Debian 13 arm64 programs run unmodified on macOS: a C hello world (static and dynamic), an 8-thread test,
`ls -la`, `rustc --version` and `rustc --emit=obj` of a hello world (plain, `-O`, 5 repeats: 7 of 7 ok, ~0.6 s
each). For rustc lxl rewrites 482 system calls, 5,197 thread-pointer and 57,041 x18 instructions at load time.
Since 2026-12-24 also `test/spawn.c` (processes), `rustc main.rs -o main` with the result run, and cargo
(build, run, test, `--release`), and cargo downloading a crate from crates.io. Signals between processes and
terminals came on 2026-12-24 (`test/alarm.c`, `execsig.c`, `sleepabs.c`, `lxl-session`).

## iPad (2026-12-24, iPad A16, iOS 27.2.1, LiveContainer + StikDebug `universal.js`)

The same Debian programs run on the iPad: hello, threads, `ls`, `rustc --version` and `rustc --emit=obj`
(plain and `-O`), six rustc runs in one launch, 0.4 s per compile once its code memory exists (the first rustc
run waits ~0.4 s for the debugger to prepare 165 MB). A crashing program ends with its signal and the app goes on.
Linking works too (2026-12-24, build 44b3cb3): `rustc main.rs -o main` 0.71 s the first time (0.15 s of it waiting
for the debugger to prepare ld's libraries), 0.56 s after that, and the program it made runs; the process tests
(posix_spawn, fork, vfork, scripts, a dash pipeline) pass. Footprint after the whole run: 437 MB, 2.6 GB left.
cargo works on the iPad too (2026-12-24, build 9723593): `cargo build` of `test/cargo-test` 3.86 s (0.59 s of it
waiting for the debugger to prepare 177 MB of code memory), `cargo run` 0.12 s, `cargo test` 0.81 s,
`--release` 1.69 s; `test/forkstress.c` passes. Footprint after the whole run 823 MB, 2.2 GB left.
Network too (2026-12-24, build b4f9a48): `cargo run` of `test/cargo-net` downloads `itoa` from crates.io into an
empty `CARGO_HOME`, builds and runs it in 3.19 s; `test/net.c`'s sockets and a TCP connection to crates.io work.
On that iPad every name resolved, a made-up one too, crates.io to a private address (172.19.0.91) that forwarded
the connection: a VPN or proxy with its own DNS, presumably; lxl passes on what iOS answers. Footprint after the
run 816 MB, 2.2 GB left. (Signals between processes were added after these iPad runs.)

How, on iOS 26+ with TXM (only a debugger can make memory executable):
- Code memory: `brk #0xf00d` with x16 = 1 asks StikDebug's `universal.js` to prepare a region; lxl maps the
  range read+exec itself and passes its address, and writes code through a `vm_remap` alias.
- Only code goes there: nothing can be mapped over a prepared region later (EPERM). Each library's span is
  ordinary reserved memory; its stub pools and code segments become regions, its data stays ordinary.
- Regions are never given back by iOS (the range stays taken), so spans are kept when a program ends (data
  emptied) and reused for the next load of the same file: no new address space, nothing to prepare.
- Code above 64 GB does not run even when prepared (0x70_0000_0000 faults), so lxl refuses it.
- Faults of program threads go to lxl's own Mach exception port per thread (`src/mach.c`): a fault that
  reaches StikDebug stalls the app ~134 s and the debugger leaves.
- Guest `brk` becomes `udf` (the script retries unknown brk forever); `access(X_OK)` is answered from the mode
  bits (iOS refuses it in the app's data).

## iPad test app (`app/`)

`LxlTest.ipa` (built by `ci/ios.sh` on the macOS runner, workflow artifact `LxlTest-ipa`, ~190 MB because it
carries the Linux root with rustc as `rootfs.tar.gz`) runs the test sequence of `app/tests.c` on launch and
shows a report to copy. Run it in LiveContainer with "Run with JIT", script `universal.js`, StikDebug as the
JIT enabler. Each step is recorded before it starts, so a step that ended the app is reported and skipped at the
next launch (Reset tries it again). `LXL_FAKE_TXM=1` imitates the debugger's code memory without one (on Linux
with a memfd mapped twice), which is how it is tested here and on the Mac runner.

`build/lxl-tests BUNDLE_DIR DOCS_DIR` runs the same sequence from the command line (BUNDLE_DIR holds
`rootfs.tar.gz` from `ci/pack-rootfs.py`).

## What macOS changes, and how lxl copes

The first macOS run (GitHub, Darwin 24.6, M2) showed that XNU keeps neither register Linux code relies on:

- **TPIDR_EL0** (Linux thread pointer) holds the CPU number and changes on thread switches. lxl rewrites every
  `mrs`/`msr tpidr_el0` into a stub that uses a per-thread slot (a pthread key, reached through
  `TPIDRRO_EL0 & ~7`; checked at start).
- **x18** is cleared after every sleep and sometimes on preemption (Linux code uses it freely: 189,000 of rustc's
  26 million instructions). lxl rewrites every instruction using it: the stub saves two free registers below sp,
  loads x18's value from a per-thread slot into one, runs the instruction with that register in place of x18,
  stores it back. Which bits are register fields is checked with Capstone: of the fields that hold 18 (bits 0,
  5, 10, 16), the set whose swap makes the disassembly read exactly as before with the new register for x18.
  Every subset is tried, since 18 may also be an immediate (`ror w18, w18, #0x12` is `extr` with Rn = Rm = 18
  and a shift of 18; until 2026-12-25 it was left as it is and cargo 1.101 crashed) and aliases name one
  register for two fields. `test/x18.c` checks such forms. PC-relative forms and branches are rebuilt by hand.
  "x18 left as it is in <file>" in the log means an instruction could not be rewritten: on Apple hosts that
  program can compute wrong values; under qemu too, since the other instructions use the slot.
  Branches through x18: `blr x18`, `ret x18` and a `br x18` that leaves the function go through x16 (free there
  by the call standard). A `br x18` that stays inside its function (a jump table) must change no register, so
  that function gets a block of two-instruction trampolines, one per instruction (`ldur x16, [sp, #-240]; b`
  there), and the stub jumps to the target's trampoline (2026-12-25: cargo 1.101 kept a table base in x16).
  They cost twice the function's size: 1.4 MB for librustc_driver 1.101 (one 534 KB function), whose stubs are
  3.8 MB in all; under TXM its pools hold ~4.9 MB (span / 32 on each side). `--trace` shows each file's stub
  memory ("stubs N KB"); without room lxl logs it and that `br x18` goes through x16.
  `mrs x18, tpidr_el0` / `msr tpidr_el0, x18` go through x18's slot as well (rustc 1.101 reads the thread
  pointer into x18 for thread-local variables).
  Finding a wrong rewrite: `LXL_X18_ONLY=lo:hi` (below) bisects in a few seconds per try when the program
  fails fast (`stress`-style script: run, grep "program crashed"); a crash inside a stub prints the stub's
  instructions and where its branch back goes (`pc is in an lxl stub:`); `LXL_X18_OUTSIDE=1` lists x18
  instructions outside the functions the unwind table knows (those stay as they are).
  Debugging: `LXL_X18_ONLY=lo:hi` rewrites only candidates lo..hi-1 and mirrors the real x18 (under qemu, where
  x18 survives), to bisect a wrong rewrite. A program that works with `LXL_X18_ONLY=0:100000000` (all rewritten,
  mirrored) but crashes without it has something that writes the real x18 behind the slot's back (that is how
  the `mrs x18, tpidr_el0` case showed); `LXL_X18_STOREBOTH=1` (stubs write both, read the slot) tells whether
  something reads the real x18 instead.
  Only words inside a function are rewritten (x18, and `brk` under TXM): the function ranges come from the
  unwind table (`.eh_frame_hdr` → FDEs). Hand-written assembly keeps data in `.text`: OpenSSL's SHA-256 constant
  `0x3956c25b` reads as `ldrb w27, [x18, #0x5b0]`, and rewriting it broke cargo's TLS ("bad record mac").
  Files without that table are rewritten everywhere, as before.

Stubs need memory within 128 MB of the code: lxl puts 64 MB of address space before and after each library.

Open: `br x18` uses x16 for the jump (fine for calls and tail calls; a jump table keeping a live value in x16
would break). Executable memory on iOS: macOS allows read+exec after writing for unsigned processes, and
MAP_JIT works but MAP_JIT|MAP_FIXED does not (EINVAL), so placing code next to its stubs on iOS needs another way.
