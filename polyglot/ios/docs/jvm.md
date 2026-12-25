# Java on iPad (the JVM)

## Now: OpenJDK's Zero VM (an interpreter)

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

## Later: a JIT through the debugger

The server VM (C1/C2) and its template interpreter write machine code into a code cache at run time.
On iOS 26+ only the debugger can make memory executable (see [device.md](device.md)). lxl already gets code
memory from StikDebug's `universal.js` for the programs it loads. A JIT-capable JVM would need:
1. **Its code cache placed in debugger-prepared regions.** lxl would have to recognise the JVM's
   `mmap(PROT_READ|PROT_WRITE|PROT_EXEC)` / `mprotect` of the code cache, map it read+exec, prepare it with the
   debugger, and hand the JVM a separate writable alias. HotSpot on Linux expects to write and execute at the
   same address, though. Writes would have to be redirected, or the JVM built with a split code cache
   (something like macOS's `MAP_JIT` + `pthread_jit_write_protect_np` path, which the Linux build lacks).
2. **The JVM's own signal use**: SIGSEGV for implicit null checks and safepoint polls, SIGUSR2/SIGQUIT. lxl
   delivers signals to Linux handlers, but a fault inside generated code must reach the JVM's handler with the
   right context. That is untested.
3. **Cache flushing** after code writes (`__clear_cache`) must cover the executable view.

Where to try it: the LxlTest app (`linux-layer/app/`). Add a step to `app/tests.c` that runs `java -version`
with the server VM, and put a JDK into the test root (`ci/fetch.py`). Iterate on lxl with `LXL_FAKE_TXM=1`
on Linux/macOS first ([testing.md](testing.md)). Then try the iPad.
