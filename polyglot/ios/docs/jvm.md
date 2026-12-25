# Java on iPad (the JVM)

## Zero, the interpreter (the default before 2026-12-25, now `java -zero`)

Debian ships `openjdk-21-jre-zero` and `openjdk-25-jre-zero` for arm64. Zero is HotSpot built without any
machine-code generation: a C++ bytecode interpreter (with libffi for native calls). It needs no executable
memory at run time, so it runs under lxl like any other Linux program. `java`, `javac`, `libjli.so` and both
`libjvm.so` (server and Zero) are position-independent.

Found 2026-12-25, locally (lxl under qemu, OpenJDK 21):
- `java -zero -version` → "OpenJDK 64-Bit Zero VM (… interpreted mode)". The only lxl change it needed was
  the `getcpu` system call (168).
- `javac -J-zero Hello.java` and `java -zero Hello` (a lambda, a thread, streams) both work. Under qemu,
  javac took 124 s and the run 5 s. qemu emulates arm64 on x86, so this says nothing about iPad speed.
  Real-arm64 timings come from the Mac e2e (`polyglot-ios-e2e`, `only: java`).

The recipes end to end, locally (e2e under lxl/qemu, OpenJDK 25 Zero, 2026-12-25). Mac and iPad numbers are not
measured yet (the account's Actions minutes ran out that day); expect very roughly a tenth of these:

| Step | Under qemu | Result |
|---|---|---|
| install `jdk` (OpenJDK 25 + Zero) | 253–440 s | ok |
| install `java` (Maven) | 179–293 s | ok |
| single file: `java Main.java` | 88–93 s | ok |
| Maven `package` (first, downloads plugins) | 694 s; 348 s in a new project with the plugins cached and lxl's fork fix | ok |
| Maven run (`exec:java`, downloads its plugin) | 1468 s; 418 s likewise (which of the two made the difference was not measured) | ok |
| Maven `test` | 511 s, then qemu itself crashed (`QEMU internal SIGSEGV`) | not judged: a qemu-user bug |
| the error sample (javac's line) | 80 s | ok |

Maven downloads need HTTPS from inside Debian; on a machine with an intercepting proxy the e2e test needs
`--extra-ca` (see testing.md), the iPad does not.

How the recipes do it (`languages/jdk/ios/`, `languages/java/ios/`):
- The `jdk` component installs `openjdk-25-jre-zero` with `openjdk-25-jdk-headless`. It first writes
  `/etc/java-25-openjdk/jvm-arm64.cfg` with `-zero KNOWN` as the first line, which makes Zero the default VM,
  and sets `-server IGNORE`. dpkg keeps that file (`--force-confold`). This must happen before
  `ca-certificates-java`'s postinst runs `java` during the same install.
- Java on iPad: the single-file template (`java Main.java`) and Maven. Not Gradle (its daemon interpreted is far
  too slow) and no language server (Eclipse JDT LS indexes the whole JDK at start).

Unknown until measured on arm64: how slow javac and Maven are in practice, and whether jdtls would be usable
after a one-time warm-up. Ideas if speed is a problem:
- A CDS archive for Zero (`-XX:ArchiveClassesAtExit`, then `-XX:SharedArchiveFile`): class loading and
  verification are a big part of javac's start.
- Keep one javac running (a compile server) instead of starting it per Run.
- `-Xshare:auto` and `-XX:TieredStopAtLevel` do nothing for Zero (there is no compiler).

## HotSpot with its JIT (the default since 2026-12-25)

The server VM (C1 and C2 compilers, the template interpreter) writes machine code into its code cache while it
runs. On iOS 26+ only the debugger can make memory executable, and only read+exec: writing goes through a second
mapping of the same memory (an alias, see [device.md](device.md)). Four things make HotSpot run anyway:

1. **x18.** iOS clears x18 on thread switches, and Debian's libjvm.so (C1/C2 and its own C++ code) uses it.
   HotSpot already has a switch for platforms that reserve x18 (`R18_RESERVED`, set for macOS and Windows).
   `polyglot/ios/jvm/` builds Debian's own source package with it set for Linux too
   (`r18-reserved.patch`) on a free Linux arm64 runner of the public mirror (workflow `polyglot-jvm.yml`,
   input `tag`). It releases `libjvm-r18.tar.gz` (libjvm.so plus fresh CDS archives) as `jvm-<version>-r18.2`.
   It fits only the Debian version it was built from. `java -version` shows `polyglot-r18.2`.
   The switch is needed in two places. The header (`globalDefinitions_aarch64.hpp`) covers the C++ code: the
   interpreter, C1 and the stubs. C2's register masks are made by `adlc` from `aarch64.ad`, which has its own
   `#ifdef R18_RESERVED`, and the make file (`GensrcAdlc.gmk`) passes `-DR18_RESERVED` to adlc for macOS and
   Windows only. The first release (`jvm-25.0.5.1-r18`) had only the header part: C2 used w18 as a loop counter,
   which ran under qemu (it keeps x18) and crashed on the Mac (`SIGSEGV` in a C2 method). `LXL_JIT_X18=1` lists
   instructions naming x18 in the JIT regions when a program ends (data decodes too: look at the code, e.g.
   `mov w18, #1` then `add w18, w18, #4` in a loop is real use, `stp x18, x19, [sp, ...]` in a stub that saves
   every register is not).
2. **JIT regions in lxl** (`linux-layer/src/jit.c`). Anonymous write+exec memory (`mmap`, or `mprotect`
   to write+exec) becomes a JIT region: executable at the program's address, writable only through an alias.
   The program's stores into it fault, and lxl decodes the store and does it through the alias (every store
   form: str/stp/SIMD/release/exclusive/LSE atomics/`dc zva`). Loads and jumps need nothing. The same code
   runs everywhere: a memfd mapped twice on Linux, RX + `vm_remap` on macOS, the debugger's regions on the iPad.
   HotSpot commits its code cache in 64 KB steps inside a 240 MB reservation. The first commit gets a 2 MB
   region (only if the reservation goes on that far), and later commits inside it just zero their part.
   That keeps debugger calls and regions few. A store across two regions is split, and an uncommit
   (`PROT_NONE` over it) leaves the region.
3. **Faults reach the program's handler.** HotSpot uses SIGSEGV on purpose: implicit null checks, safepoint
   polls, stack banging. lxl now builds a Linux signal frame for a fault in program code (si_addr, si_code
   MAPERR/ACCERR, every register, the FP/SIMD state). After `rt_sigreturn` it restores every register,
   x16/x17 included (through a trap, `lxl_resume_exact`). On Apple a protection fault is SIGBUS; lxl turns it
   into Linux's SIGSEGV/ACCERR.
4. **Small things.** `mrs ctr_el0` traps on Apple (HotSpot and `__clear_cache` read it): lxl answers it.
   `mountpoint -q /proc` in OpenJDK's dpkg script: lxl writes `/proc/self/mountinfo` itself.

The recipe (`languages/jdk/ios/install.sh`) installs Debian's JDK with Zero as before. Then, if the Debian
version matches, it downloads the release, checks its SHA-256, and puts it in place with `dpkg-divert` (an apt
upgrade cannot put Debian's libjvm.so back). It holds the packages and makes the server VM the default in
`jvm.cfg`. `java -zero` still runs the interpreter. The build in place is marked by its SHA-256
(`lib/server/polyglot-jit.sha256`): installing again with a newer `JIT_SHA256` replaces it (r18 → r18.2).
If `java -version` fails at the end of the install (on the device itself, so with the debugger's memory),
Zero becomes the default again and `java -server` tries the JIT. After a new Debian JDK version: run
`polyglot-jvm.yml` for it, then update `JIT_FOR`, `JIT_URL` and `JIT_SHA256` in the recipe.

Measured 2026-12-25 under qemu (x86 emulating arm64, so only the ratios mean anything), `java Main.java` with
fib(30), 200 000 HashMap merges and a 100 000-character StringBuilder (`/root/jt` in the local test root):

| VM | fib(30) | maps/strings | whole run (incl. javac in memory) |
|---|---|---|---|
| Zero | 14 382 ms | 84 075 ms | 243 s |
| server `-Xint` | 335 ms | 3 439 ms | 17 s |
| server, C1 only | 23 ms | 244 ms | 8 s |
| server, C1+C2 | 26–35 ms | 269–326 ms | 9.5–10.4 s |
| C1+C2 with `LXL_FAKE_TXM=1` | 36 ms | 310 ms | 9.9 s |
| C1+C2, `LXL_FAKE_TXM=1`, store places patched | 28 ms | 268 ms | 7.6 s (10.5 s without, same day) |

On a GitHub Mac (M1, real arm64; e2e `--only java`, 2026-12-25), seconds per step:

| Step | Zero | server VM, plain (every store emulated) | server VM, `LXL_FAKE_TXM=1` (store places patched) |
|---|---|---|---|
| single file run (hello world) | 1.2 | 8.4 | 0.9 |
| Maven build | 15 | 18.2 | 6.6 |
| Maven run (downloads the exec plugin) | 36 | 27.3 | 23.9 |
| Maven test | 17 | 24.6 | 4.0 |

The iPad always runs in TXM mode, so the last column is the one that applies there (if the debugger's regions
behave as the imitation does).

One run of that program makes about 900 000 stores into the code cache (HotSpot assembles into buffers that
live there). Each is a fault: ~3 µs under qemu, **19.5 µs on the Mac** (a Mach exception: `test/jit.c` there).
That alone would be ~17 s per small program on Apple. So lxl patches the store places (`code_patch_store` in
`code.c`, only with TXM: the iPad or `LXL_FAKE_TXM=1`). After a store into JIT memory has been emulated, its
instruction (in libjvm.so, libc's memcpy, ...) becomes a branch to a stub. The stub saves x16, x17, x30 and the
flags, computes the address from the instruction's operands, and calls `lxl_jit_xlate` (`entry.S`). That looks
the address up in a small table jit.c publishes (`lxl_jit_xtab`: lo, size, distance to the alias per region,
rebuilt into one of four buffers on every change). Then the original store runs at the alias (or at the
address itself, for ordinary memory), with its write-back. The busiest place, `str w1, [x2]` in libjvm.so, was
135 000 stores alone. With it: **876 000 emulated stores → 3 900**, 1 545 places patched. Not patched: stores
relative to sp, exclusives, atomics, store-release (they keep the fault path). The cost for ordinary memory at
a patched place is ~20 instructions per store. `LXL_NO_STORE_PATCH=1` turns it off; `LXL_STATS=1` prints the
busiest places that still faulted. The stub is made visible to instruction fetch before the branch to it is
written; another core sees either the old store (it faults and is emulated) or the branch. Such a late fault
finds the branch at its pc, not the store: lxl keeps each place's original instruction
(`code_store_original`) and emulates that. Without it the fault went on to the JVM (SIGSEGV in a C2 compiler
thread in the local e2e; `test/jit.c` has 4 threads storing through one instruction at once for this).

Open on the iPad (not tried yet):
- The debugger's regions are never given back. So lxl keeps a JVM's code cache for the next one (`jit.c`,
  "reservations kept", TXM mode only): HotSpot reserves it with one no-access mmap of a fixed size (`0xf001000`
  bytes for Debian's 25 with 4 KB pages) and commits its three code heaps at fixed offsets inside. When the
  program ends, a big reservation (≥ 32 MB) with JIT regions in it stays reserved, its regions are taken out of
  the table, and the next no-access reservation of exactly that size gets it back with its regions: the same
  addresses, no debugger call, nothing piles up (checked under qemu: three `java -version` in a row, one
  reservation, reused twice). A commit there zeroes its part. Other programs' munmap/MAP_FIXED over a kept one
  are refused. JVMs with other code cache sizes (e.g. `-XX:TieredStopAtLevel=1`) get their own; two JVMs at the
  same time (Maven's test JVM) need two. `LXL_NO_JIT_KEEP=1` turns it off. Small write+exec regions mapped anywhere (`mmap(NULL, …,
  PROT_WRITE|PROT_EXEC)`) and given back are kept as spares (up to 16, ≤ 64 KB) for the next request of that
  size. HotSpot's PaX check is not one of them: it maps a read-write page anywhere, `mprotect`s it to
  read+write+exec (lxl turns that page into a JIT region where it is) and unmaps it. So each JVM start still
  leaves one 16 KB debugger region behind (the next one is at another address). A fix would convert such a page
  only when code first runs there. `test/jit.c` runs two child programs with both and checks the second gets the
  same addresses in TXM mode; each child also runs code in a small page that gets the spare. (A first version
  lost the spare's executable view: `jit_unmap` found the parts that are not JIT memory, which the caller
  unmaps on the host, after it had taken the region out, so the region itself counted as one. They are found
  first now. Seen only when programs run one after another in one process: the LxlTest sequence, `jit` then
  `fault`.)
- Code above 64 GB does not run: lxl refuses JIT regions up there. Where iOS puts the JVM's 240 MB reservation
  is not known. lxl places it like a library span (`mmap(NULL)`), and those landed below 64 GB on the iPad; on a
  Mac with `LXL_FAKE_TXM=1` the check applies too and the Java e2e passed, so it landed low there.
- Faults in JIT code go through lxl's per-thread exception ports (`src/mach.c`), never the debugger.

Tests: `linux-layer/test/jit.c` (stores, atomics, patching while another thread runs the code, HotSpot's commit
pattern, mprotect to write+exec) and `test/fault.c` (a handler that moves pc or unprotects memory, every
register kept), both in the Mac CI. To try HotSpot locally, see [testing.md](testing.md) and the e2e
`--only java`.
