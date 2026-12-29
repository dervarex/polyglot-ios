# The code plan: prepare at launch, then let StikDebug go

Since 2026-12-25. Code: `linux-layer/src/code.c` (section "the code plan"), `linux-layer/src/jit.c` ("the code
plan's JIT part"), the app's `LinuxSystem.prepareCodeMemory()`.

## Why

On iOS 26+ (TXM) code memory comes only from the attached debugger: StikDebug's `universal.js` prepares a region
when lxl asks with `brk #0xf00d` (x16 = 1). Until 2026-12-25 lxl asked whenever a program loaded a library it had
no region for. While StikDebug is attached, every host signal also goes through it.

On the iPad (iPad15,7, iOS 27.2.1, LiveContainer) Debian's setup and the Java and Rust installs crashed with
SIGTRAP at such a `brk`, with x16 = 1, after the whole app stood still for about 2 minutes. The likely cause (not
confirmed): StikDebug stops answering some time after it attached (it is suspended in the background, or stops
its script session). Every later `brk` then waits for an answer that never comes. A program that needs new code
memory a minute after launch cannot get it then.

StikJIT's own INTEGRATION.md says to prepare every region early and then detach: "A region introduced later
cannot be prepared by a script that has already detached."

## How

1. **Recording.** Every span lxl makes for a program file (its image area, stub pools, which parts are code) is
   written to the plan, `Library/Application Support/Linux/lxl-plan.txt`. So is every JVM code cache reservation
   and where code was committed in it, and the small write+exec pages. The file is written when a program ends
   (at most every 2 s), at once when something was missing, and when Polyglot goes to the background.
2. **At launch**, right after the probe, while StikDebug is surely there (`lxl_plan_prepare`):
   - every span of the plan whose file is still the same (device, inode, size and mtime) is made again. Spans
     are put back to back in one block, so neighbouring regions merge and the debugger gets fewer, bigger
     requests;
   - spans of files that are gone or changed (a rebuilt program) are made too, as spans of no file;
   - plus spans for new files ("seeds"): 1 of 32 MB code, 4 of 8 MB, 16 of 2 MB;
   - files noted as wanted (see 4) get spans predicted from their program headers;
   - the JIT reservations, each region grown a bit (code caches: by as much again, at least 4 MB), and spare
     small write+exec pages.
   Budget: `LXL_PLAN_MAX_MB` (default 1536; the app sets half of what iOS says is free at launch, 512 to 1536 MB,
   shown in Settings → "Prepared at launch" as "budget N MB of M MB free"), and at most 1024 spans (`NSPAN` in code.c; 512 until 2026-12-26, which
   a Mac run of every language reached; wanted spans beyond it are logged: "plan: N more spans wanted than …").
   Entries unused for 40 launches are dropped (10 until 2026-12-29: the self-test relaunched 16 times in 20 minutes
   and dpkg-deb was gone from the plan). Stub pools that ran out grow fourfold at the next launch (twice as big
   took the language servers two relaunches each).
   **Where**: code must stay below 64 GB (the iPad faulted on code at 0x70_0000_0000, where the system puts big
   requests). `place()` walks the VM map (`vm_region_64`), takes the lowest free range from 4 GB up where the span
   fits, and maps it at that exact address (`vm_allocate` FIXED: never over anything). The code caches' reservations
   (jit.c) use the same rule (`code_place`). Code is packed at the bottom so the rest of the low address space stays
   in one piece: the JVM wants it for its heap (ending at 32 GB, for zero-based compressed pointers) and right
   after it the 1 GB class space, else a 4 GB-aligned address. On 2026-12-27/28 `place()` instead took the
   system's offer and, if that was above 64 GB, retried with hints at 4, 6, 8 … 62 GB. The kernel takes a hint only
   when that exact range is free, so spans sat on those boundaries. Java then failed with "Could not allocate
   compressed class space: 1073741824 bytes", and once the 30 boundaries were taken even 3 MB spans found no room.
   When nothing fits, the log has "no room for N MB of code below 64 GB" and, once a launch, "address space below
   64 GB: …" (free ranges and the big regions with their VM tags). `LXL_CODE_HIGH=0x1000000000` applies the same
   limit on Linux, to test this under qemu.
   **When something cannot be made**, the rest still is: a span with no room below 64 GB, or a region the
   debugger did not make. Such entries are written back to the plan as they were (`carried` in code.c), so the
   next launch tries them again. The log line says so ("N spans (M MB) not made: …, kept in the plan"), and so
   does Settings ("NOT made: see the lxl log"). Until 2026-12-27 one failed placement stopped every debugger
   request: on the iPad a launch "prepared 1506 MB" in 0.9 s with 24 MB in use (nothing was made), its plan was
   saved from what it had, and the next launch prepared only 304 MB (Settings → Self-Test report, build 39).
3. **Then lxl lets the debugger go** (`lxl_detach`: `brk #0xf00d` with x16 = 0, which `universal.js` answers by
   detaching). From then on lxl never asks the debugger for anything (`region()` fails with ENOMEM, no `brk`).
   Code memory that is already prepared keeps working (CS_DEBUGGED stays set).
4. **After that**, a program file gets its own span back if the plan had one. If not, it is fitted into a free
   span: first those of no file, then those of a file that has another free one, last any other (the file it was
   kept for may then find none). Its code segments must fall on code memory, its data off it. If nothing fits,
   the load fails with ENOMEM, the file and everything it needs (PT_INTERP, DT_NEEDED, found as ld.so would) are
   written to the plan as wanted (`w` lines), and `lxl_missing()` counts it.
   - Every miss of a file wants one more span of it (up to 8 per launch): each live process needs its own copy
     of a library's code (its data sits at a fixed distance from it), and `make -j` or a cmake build runs many
     processes with libc and the compiler's libraries at once. A file with 16 MB of code or more (LLVM, clang,
     rustc) gets one more per launch only: a script that runs the compiler again and again would otherwise ask
     for a 100 MB copy each time (a local run reached 1.1 GB that way).
   - A young plan (under 40 spans of files: the first launches, a new Linux root; or apt-get has not run in
     its last 10 launches) also gets Debian's core programs (apt, dpkg, the shells, coreutils, perl, curl, git,
     python3, …) and their libraries, as guesses. (Until 2026-12-26 only "under 40": Debian's setup fills the
     plan with more, so the launch after it, the one that installs the base tools, got none of them.)
     Without that, apt died at the first library it missed and each launch got one step further (the base install
     took 3 relaunches on the Mac); with it the first launch ran apt, dpkg, perl, git and curl with no miss (161 MB
     in 133 spans under qemu).
   - Small files of that list get 3 copies (apt runs its helpers `sqv` and `store` three at once, each with
     its own copy of every library; with one copy the base install still took 3 relaunches on the Mac). That
     first launch prepares about 270 MB in 355 regions. On the iPad a region costs about 5-7 ms and a MB about
     1.75 ms (measured: 24 regions/12 MB 0.15 s, 40 regions/177 MB 0.59 s), so about 2.6 s; unused copies are
     dropped after 2 launches. Under qemu, from an empty plan: `apt-get update`, `apt-get install --reinstall
     tree` (dpkg, its scripts) and the program itself ran in the first launch with no miss (274 MB in 355
     regions; stub pools 62 MB, of which 5.8 MB were used: a used span's pools shrink to twice their use next
     launch).
   - Predicted spans get stub pools of code/16 a side (at least 64 KB, at most what a load with the debugger
     starts with), not that start size itself (512 KB a side at least): 130 small programs would otherwise cost
     130 MB of pools. Stubs take 0.2% (Debian's LLVM) to 4% (rustup's librustc_driver) of the code; 3% a side
     was too little for librustc_driver.
   - Programs and ld.so are loaded by lxl's own loader, which reserves just the image; libraries by glibc's,
     which reserves an alignment more. A prediction uses the right one, or the file never gets its span back.
   - A miss of a file that has a span already is another copy running at once: its libraries whose every copy
     is in use now get one more too (clippy-driver runs rustc with librustc_driver and LLVM loaded: learning
     one copy a relaunch took four).
   - A program that missed brings the other programs of its directory when there are at most 32 entries (a
     toolchain's `bin`: cargo, cargo-clippy, clippy-driver, rustc...; never `/usr/bin`). `cargo clippy` from an
     empty plan: 2 relaunches (was 4).
   - What the loading program needs next (the closure) leaves out libraries that have a span already: a
     program that loaded LLVM and then missed a small library would otherwise ask for a second LLVM.
   - A stub shortage after the detach ("needs more stub memory than was prepared at launch") counts as a miss:
     the relaunch banner comes up and the pools grow.
   - Stub pools are sized by what loads used (twice that). A pool that was used up (the load failed, or with
     the debugger needed extra pools) grows instead: twice its size, at least what a load with the debugger
     starts with. Until 2026-12-25 it shrank to twice the "used" amount, which made libLLVM fail again and
     again with "no stub memory within 128 MB".
   - A span that another file was fitted into keeps its plan entry too: its own file gets it back next launch
     (until 2026-12-25 the entry was replaced by the smaller file's, and big spans such as clang's got lost).
   - ELF files written or renamed into place in this launch (`dpkg` renames each file of a package into place)
     are noted. If a relaunch is needed anyway, they are written as guesses (`n` lines): the next launch
     prepares them too, and drops them after 2 launches if nothing ran them. That way an install whose new
     programs run during the same install (postinst scripts, the check after it) costs one relaunch, not one
     per program.
5. **Hints** (`guest/code-hints.txt`, passed as `LXL_PLAN_HINTS`): what the plan would only learn from misses,
   one relaunch each, written down ahead. `copies N <glob>` gives each matching file that the plan already has
   (it ran, or it is new and wanted) N spans; `jit N <glob> <size> <off:len>...` reserves N code caches of that
   size with those regions prepared, once the glob matches a file in the root. Globs are guest paths. The
   values come from the Mac e2e's learned plan (`logs/lxl-plan.txt`); see "Hints" below.
6. **The app** shows "Relaunch Polyglot through StikDebug" when `lxl_missing() > 0`. An install that hit this
   is kept in `pendingInstalls` and runs again after the relaunch (apt then has little to do). The languages
   whose install script or check found code memory missing are kept in `relaunchSteps`; their steps run again
   after the relaunch even if their check passes by then (`Toolchains.install(again:)`). A check that fails only
   for that does not stop the chain: build tools, then Rust, then one relaunch for the new programs of both
   (until 2026-12-26 each stopped the chain: two relaunches, and the build tools' install ran clang itself).

## JVM code caches

The JVM reserves its code cache with one no-access mmap (0xf001000 bytes for Debian's 25) and commits its code
heaps at fixed offsets in it, one after another, aborting at the first commit that fails. A reservation lxl has
never seen gets, after its first missing commit, plain read+write memory for that and every further commit
("learning"): the JVM gets past all its commits, and lxl records them all, before it crashes the first time it
runs code there. So one relaunch is enough. A code heap that cannot grow later (reservation already prepared)
gets a real ENOMEM: HotSpot then stops compiling ("CodeCache is full") and goes on interpreted. That commit is
recorded too.

In this case the JDK's install script sees `java -version` fail and switches to Zero. The app keeps the install
pending, though (something was missing during it). The rerun after the relaunch switches back to the server VM.
Until 2026-12-26 that rerun did not happen in the app: it only resumed installs whose check failed, and the
JDK's check accepts Zero, so Java stayed on the interpreter. Now the JDK is in `relaunchSteps` and its step runs
again; with the code-cache hint (`jit 2 ...polyglot-jit.sha256`) the JIT memory is there in that launch.

## Hints

Added 2026-12-26 after `e2e --plan --session --only rust,java` (steps sharing launches as in the app) needed
8 relaunches from an empty plan: install base (OpenSSL needed by more apt helpers at once than the base list
gave it copies), the JDK (its first code cache), maven test twice (the second JVM's code cache, then more of
it), build tools (clang's libclang-cpp, new), Rust (rustc, new), clippy (a second librustc_driver) and
cargo test (a second rustc). The new-file ones cannot be avoided (a file that is not there at launch has no
layout to prepare); copies and code caches can, so `guest/code-hints.txt` lists them:

| Hint | Why |
| --- | --- |
| `copies 4` libcrypto, libapt-pkg | apt runs http, store and gpgv/sqv side by side; the learned plan had 6 and 4 |
| `copies 2` rustc, librustc_driver, rustc's LLVM | cargo runs 2 compilers at once (`CARGO_BUILD_JOBS=2`), clippy-driver next to rustc |
| `copies 2` java, libjvm, the JDK's libraries | maven's JVM and surefire's for the tests |
| `jit 2` 240 MB caches, while the JIT libjvm.so is in the plan | the same two JVMs; regions as learned on the Mac |
| `copies 2` clang, libclang-cpp, Debian's LLVM | clang next to clangd, two links at once under cargo test |
| `copies 3` python3.X, libpython | Python packages' install scripts compile with several interpreters |
| `copies 3` node, libnode, ICU | npm test: node under npm and the test runner's |

Every prepared page counts in the app's memory footprint (knowledge/apple/ios-jit.md), so hints are only for
what is new: a copy hint applies to files new to the plan (wanted, no span yet), its extra spans are guesses
(gone after 2 launches unused), and a file the plan knows keeps the copies it learned (kept while used). A
code-cache hint applies while the JIT build's libjvm.so is in the plan (Java ran in the last 10 launches, or it
is new). A first version (11c07c4) gave known files their copies at every launch: the Mac run then prepared
1179 MB at its last launch.

Result (Mac, `--plan --session --only rust,java`, all 21 steps pass): 8 relaunches without hints (run
51934143955), 5 with the first version (51936382377): install base (dpkg-deb: an e2e artifact, the setup and the
install shared a launch, fixed in the e2e), the JDK (its first code cache: unavoidable), build tools (clang,
new), Rust (rustc, new), cargo test (clang's second copy, see above). `e2e --plan --no-hints` shows what the plan learns
alone. The Mac and the iPad both have 16 KB pages, so sizes from the Mac fit the iPad (qemu runs differ).

`CARGO_BUILD_JOBS=2` (app environment, `/etc/profile.d/00-polyglot.sh`, e2e): cargo would start one compiler
per core (6 on the iPad), and each needs its own copy of librustc_driver and LLVM (about 120 MB of code
memory) and its own memory.

## What cannot work after the detach

- `mprotect` of ordinary memory to write+exec. HotSpot's PaX check only wants the call to succeed: lxl leaves
  the memory read+write and returns 0 (logged once). Code run there faults. lxl's own `test/jit.c` does this in
  one step, which fails after a detach.
- A program whose code needs more memory than any free span (e.g. rustc's `librustc_driver`, ~120 MB of code)
  the first time it runs. The relaunch prepares it.

## Testing without an iPad

`LXL_FAKE_TXM=1` imitates TXM. With `LXL_PLAN=<file>` the CLI prepares the plan before the program and saves it
after. `LXL_DETACH=1` then lets the (fake) debugger go. `LXL_STATS=1` shows how many loads were fitted and how
many found nothing. Example: a record run with the debugger, then runs prepared and detached:

```
LXL_FAKE_TXM=1 LXL_PLAN=/tmp/p lxl --root R -- /bin/sh -c 'ls | wc -l'               # record
LXL_FAKE_TXM=1 LXL_PLAN=/tmp/p LXL_DETACH=1 LXL_STATS=1 lxl --root R -- /bin/sh -c 'ls | wc -l'
```

Measured under qemu (2026-12-25):
- First launch with an empty plan, detached at once (seeds only): `sort | tr` pipelines and `ls` all ran, from
  seeds.
- A rebuilt program (stale key) went into a free span.
- A program never seen: its first run failed cleanly, noted as wanted with its libraries; the next launch ran it.
- `javac` and `java` with the JIT ran after the record run.
- From a fresh plan, Java's first run learned the JVM's three code heap commits at once.
- lxl's tests (`threads`, `spawn`, `fork*`, `fault`, `alarm`, `execsig`, `crash`) passed prepared and detached.
- rustup's Rust 1.101 from an empty plan: launch 1 notes rustc and its libraries, launch 2 compiles but the linker
  (clang, a new program) is missing, launch 3 compiles, links and runs. 478 MB prepared then (rustc, LLVM,
  clang), 0.07 s under qemu.

Failures while preparing can be imitated: `LXL_TEST_FAIL_PLACE=1,3` makes those `place()` calls of the
preparation fail (call 1 is the block all 64 KB-aligned spans share; then every span is placed alone),
`LXL_TEST_FAIL_REGION=5,6` those debugger regions. Under qemu (2026-12-27), with a 333-span plan: 2 spans not
made, the other 331 made, programs ran, and the next launch had all 333 again.

Bugs the Mac run found that qemu had hidden (fixed 2026-12-25):
- An ELF file mapped whole at offset 0 counted as a library load. rustc maps dylibs like that to read their
  metadata, and ldconfig every library for its soname. With the debugger that only wasted a span; after the
  detach the mapping failed (ldconfig then skipped libnettle, and apt's sqv failed with "version `NETTLE_8' not
  found"). Now only a private mapping exactly as long as the image (what ld.so maps) is a load
  (`code_image_len`; rustc's memmap2 and ldconfig map shared).
- lxl took a no-access anonymous mapping right after an ELF header was read for ld.so's reservation of a
  library. rustup copies its own binary (reads ELF bytes), and a thread's reservation after that became a
  library span: after the detach that failed ("a program needs code memory", no file name, so no relaunch could
  fix it) and rustup-init panicked in rayon. Now the header must be read from offset 0 and the reservation must
  be the size ld.so asks for that file (image plus up to two alignments, `code_resv_fits`).
- Stubs went into the first pool in reach, often a neighbouring span's, so what a span's pools "used" depended
  on what was loaded next to it, and the plan's pool sizes did not fit the next launch. Now the closest pool
  with room is taken (the file's own).
- A predicted span's length was rounded to 4 KB, lxl rounds ld.so's reservation to 16 KB: the file never got
  its predicted span back exactly.
- Files linked by lld (rustup's binaries, zig) start with a read-only segment. ld.so maps the whole file
  read-only, then makes the gap no-access, which made the code memory of a span prepared in advance no-access too.
  lxl then faulted reading the code there, under its loader lock: a hang. `mprotect` to read-only or no-access
  now leaves code memory alone.
- A predicted span (a file never loaded) got stub pools sized like a seed, too small for librustc_driver's
  68,573 patched instructions. It now gets what a load with the debugger gets (`pool_for`). Its length is
  worked out as glibc does (image plus one alignment).
- lld-linked files do not fit spare spans (read-only data before the code): each one needs its relaunch the
  first time.

Under qemu a program that runs code in plain memory (the learning JVM) crashes qemu itself, not only the
program. The plan is already written by then (it is saved at the miss).

### Found on the Mac with the plan (2026-12-25, later)

- **cargo caches failed compiler probes.** `target/.rustc_info.json` keeps the answers of `rustc -vV` (and of
  `clippy-driver rustc -vV`, the target-info probe), failures included, until rustc itself changes. A probe that
  found no code memory (exit 127) made every later `cargo clippy` of that project fail after the relaunch, with
  no lxl line (cargo never started the program again). The app deletes such files at launch
  (`LinuxSystem.forgetFailedCargoProbes`: a `target/.rustc_info.json` under /root holding `"success":false`), the
  e2e before each relaunch rerun. Turning the cache off (`CARGO_CACHE_RUSTC_INFO=0`) would cost two compiler
  starts per cargo command.
- **Signal frames into memory that was given back.** A thread on its way back to program code checked whether its
  process had ended and only then counted itself as running in its memory (`guest_enter`); the fault path wrote
  a signal frame without counting itself at all. A process that ended in between (the JVM's threads fault
  together in JIT memory of a learning launch; the first one ends the JVM) had its memory given back, and the
  frame write crashed lxl itself (signal 7/11 "in lxl", in memset/memcpy). Now: `guest_enter` first, then the
  check, in every path back to program code and before a fault's frame is written.
- **A malloc arena got a JVM code cache.** glibc reserves 128 MB of no-access memory for a thread's malloc arena
  and gives all but an aligned 64 MB back at once. lxl's record of the reservation only shrank on a munmap over
  JIT memory, so it kept all 128 MB; a JVM's write+exec mapping in the part given back counted as a code cache
  commit in it, and the plan got a 128 MB "code cache". The next launch handed that, with its JIT regions, to the
  next 128 MB request: a JVM thread's malloc arena, whose buffers then lay in JIT regions the host cannot write
  (`read()` into them: EFAULT, "Unable to load .../lib/modules" in maven's forked JVM). Every munmap now trims
  the records (`jit_trim_reservations`).
- **Two JVMs at once, one code cache in the plan.** maven's JVM and the one surefire starts for the tests both
  reserve 240 MB; the plan wrote a gone reservation only if no live one had its size, so surefire's JVM learned
  again at every launch. Each reservation that had nothing prepared now gets its own `j` line.
- **Code run in learning memory looped.** HotSpot's SIGSEGV handler, called for code run in the plain memory of a
  learning launch, ran into the same memory again (its error reporting calls stubs there), frame after frame,
  until lxl's next frame write hit the end of the stack (signal 11 "in lxl"). Now lxl ends the program right
  there (`jit_learning_at`, "ran code in JIT memory that was not prepared at launch").
- **The e2e is one launch per step**, so a plan ages about 50 times faster than in the app: dpkg-deb, last used
  in the base install, was gone 30 steps later at the JDK install (one more relaunch). In the app a launch is an
  app start; after 10 starts without an install the first install needs one relaunch.

### Result (2026-12-25, commit 5f4c4be)
Mac e2e with `--plan --only rust,java,c,python,bash`, from an empty plan: all 46 steps pass, 13 relaunches in
all (install base 1, build tools 1, C 2, JDK 2, maven build 1, maven test 1, Python 1, Rust 1, clippy 1,
cargo test 1, the Rust language server 1). Each step is a launch there, so the app needs fewer.
