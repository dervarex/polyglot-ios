import Foundation
#if canImport(CryptoKit)
import CryptoKit
#endif

/// Debian arm64 inside the app, run by lxl (linux-layer/): the root folder, the download that makes it, and the
/// ways to run programs in it (a script, a terminal, a language server).
final class LinuxSystem: LinuxRunner {
    static let image = "library/debian", tag = "trixie-slim"

    let root: URL            // Library/Application Support/Linux/rootfs
    let projectsDir: URL     // Documents/Projects (in the Files app), /root/projects inside
    let resources: URL       // the app bundle's resources: languages/, guest/, guest-bin/
    private let fm = FileManager.default
    private(set) var sessionOpen = false
    private(set) var jitMode: Int32 = 0
    private(set) var jitMessage = ""

    init(support: URL, documents: URL, resources: URL) {
        root = support.appendingPathComponent("Linux/rootfs", isDirectory: true)
        projectsDir = documents.appendingPathComponent("Projects", isDirectory: true)
        self.resources = resources
        try? fm.createDirectory(at: projectsDir, withIntermediateDirectories: true)
    }

    var extracted: Bool { fm.fileExists(atPath: root.appendingPathComponent(".polyglot-extracted").path) }
    var setUp: Bool { fm.fileExists(atPath: root.appendingPathComponent(".polyglot-rootfs").path) }
    /// when this Debian was set up (its marker file's date): saved language status belongs to one Debian
    var setUpDate: Date? { (try? fm.attributesOfItem(atPath: root.appendingPathComponent(".polyglot-rootfs").path))?[.creationDate] as? Date }

    func hostURL(_ guest: String) -> URL {
        if guest == Paths.guestProjects || guest.hasPrefix(Paths.guestProjects + "/") {
            let rest = guest.dropFirst(Paths.guestProjects.count).drop { $0 == "/" }
            return rest.isEmpty ? projectsDir : projectsDir.appendingPathComponent(String(rest))
        }
        return root.appendingPathComponent(String(guest.drop { $0 == "/" }))
    }

    // ---- executable memory

    /// Asks lxl for a way to run generated code. `probe`: try the debugger's code memory (with StikDebug's
    /// script missing the app would end here, so the caller marks the attempt and skips it after a crash).
    @discardableResult
    func prepareJit(probe: Bool) -> Bool {
        var msg = [CChar](repeating: 0, count: 256)
        jitMode = pg_jit_prepare(probe ? 1 : 0, &msg, msg.count)
        jitMessage = String(cString: msg)
        return jitMode != 0
    }

    var debuggerAttached: Bool { pg_debugger_attached() != 0 }

    /// Library/Application Support/Linux/lxl-plan.txt: the code memory earlier launches used (lxl keeps it up to date)
    var planURL: URL { root.deletingLastPathComponent().appendingPathComponent("lxl-plan.txt") }
    private(set) var planMessage = ""
    private(set) var detached = false

    /// With the debugger's code memory (TXM): asks for everything the plan says programs will need, in one go
    /// right at launch while StikDebug is surely there, and then lets the debugger go. From then on nothing
    /// depends on StikDebug (it may be suspended or end); a program that needs code memory that was not
    /// prepared fails and is noted (`missingCode`), and the next launch through StikDebug prepares it.
    /// The Linux root, if there is one, is opened first: the plan names its files.
    func prepareCodeMemory() {
        guard jitMode == 1, !detached else { return }
        if extracted { try? copyGuestFiles(); try? openSession() }
        var msg = [CChar](repeating: 0, count: 256)
        // what the plan would otherwise learn one relaunch at a time (copies of rustc, the JVM's code caches)
        if let res = Bundle.main.resourceURL?.appendingPathComponent("guest/code-hints.txt"),
           FileManager.default.fileExists(atPath: res.path) {
            setenv("LXL_PLAN_HINTS", res.path, 1)
        }
        // prepared code memory stays resident (it counts in the app's footprint, ~3 GB on the A16 iPad): with little
        // free at launch, prepare less (the plan keeps what was used last; the rest needs a relaunch when used)
        var budget = ""
        // programs see the app's limit as the machine's memory (the JVM's heap is a quarter of it, rustup sizes its
        // unpacking by it), not the iPad's 6 GB: footprint now + what iOS still allows
        if getenv("LXL_RAM_MB") == nil, pg_available_mb() > 0, pg_footprint_mb() > 0 {
            setenv("LXL_RAM_MB", String(pg_footprint_mb() + pg_available_mb()), 1)
        }
        if getenv("LXL_PLAN_MAX_MB") == nil, pg_available_mb() > 0 {
            let mb = max(512, min(1536, pg_available_mb() / 2))
            setenv("LXL_PLAN_MAX_MB", String(mb), 1)
            budget = " (budget \(mb) MB of \(pg_available_mb()) MB free; programs see \(getenv("LXL_RAM_MB").map { String(cString: $0) } ?? "?") MB)"
        }
        _ = pg_plan_prepare(planURL.path, &msg, msg.count)
        planMessage = String(cString: msg) + budget
        pg_detach()
        detached = true
        if extracted { forgetFailedCargoProbes() }
    }

    /// cargo keeps what `rustc -vV` and its other compiler probes answered in `target/.rustc_info.json`, failures
    /// too, and does not ask again until rustc changes. A probe that found no code memory (exit 127) would fail
    /// every later build of that project, relaunch or not: such a file goes (cargo writes a new one).
    func forgetFailedCargoProbes() {
        let home = root.appendingPathComponent("root")
        guard let it = fm.enumerator(at: home, includingPropertiesForKeys: [.isDirectoryKey]) else { return }
        for case let url as URL in it {
            if it.level > 4 || [".rustup", ".cargo", ".cache", "node_modules", ".git"].contains(url.lastPathComponent) {
                it.skipDescendants()
                continue
            }
            guard url.lastPathComponent == "target" else { continue }
            it.skipDescendants()
            let info = url.appendingPathComponent(".rustc_info.json")
            if let d = try? Data(contentsOf: info), String(decoding: d, as: UTF8.self).contains("\"success\":false") {
                try? fm.removeItem(at: info)
            }
        }
    }

    /// Programs that found no code memory since this launch (0 when the debugger is still attached).
    var missingCode: Int { detached ? Int(pg_missing()) : 0 }
    func savePlan() { if detached { pg_plan_save() } }

    // ---- the root

    /// Downloads Debian (Docker Hub's trixie-slim for arm64), unpacks it and prepares it for Polyglot.
    func install(progress: @escaping (String, Double?) -> Void) async throws {
        if !extracted {
            progress("Looking up Debian", nil)
            let layers = try await RegistryClient(image: LinuxSystem.image, tag: LinuxSystem.tag).layers()
            let partial = root.deletingLastPathComponent().appendingPathComponent("rootfs.partial")
            try? fm.removeItem(at: partial)
            try? fm.removeItem(at: root)
            try fm.createDirectory(at: partial, withIntermediateDirectories: true)
            for (i, layer) in layers.enumerated() {
                let file = try await layer.download { done, total in
                    progress("Downloading Debian (\(ByteCountFormatter.string(fromByteCount: done, countStyle: .file)))", total > 0 ? Double(done) / Double(total) : nil)
                }
                progress("Unpacking Debian\(layers.count > 1 ? " (\(i + 1)/\(layers.count))" : "")", nil)
                try await Task.detached { try LinuxSystem.untar(file, into: partial) }.value
                try? fm.removeItem(at: file)
            }
            try fm.moveItem(at: partial, to: root)
            fm.createFile(atPath: root.appendingPathComponent(".polyglot-extracted").path, contents: Data())
        }
        try copyGuestFiles()
        try openSession()
        if !setUp {
            // It takes a second, and running it again is harmless. On the Mac test machine it hung twice (2026-12-25,
            // cause not found yet; docs/testing.md): a try that takes a minute is stopped and the next one starts.
            var r = ExecResult(code: -1, output: "")
            for attempt in 1...3 {
                progress(attempt == 1 ? "Setting up Debian" : "Setting up Debian (try \(attempt) of 3)", nil)
                r = await exec("bash /opt/polyglot/ios/setup.sh", login: false, timeout: 60, onOutput: nil)
                if r.ok && setUp { break }
            }
            guard r.ok, setUp else {
                throw LinuxError("Setting up Debian failed (exit \(r.code)\(r.timedOut ? ", stopped after a minute" : "")):\n"
                                 + r.output.suffix(2000))
            }
        }
        progress("Ready", 1)
    }

    static func untar(_ file: URL, into dir: URL) throws {
        var st = untar_stats()
        var err = [CChar](repeating: 0, count: 512)
        if untar_gz(file.path, dir.path, &st, &err, err.count) != 0 { throw LinuxError("unpacking: " + String(cString: err)) }
    }

    /// lib.sh, the iOS scripts and helper programs: copied at every start (an app update brings new ones).
    func copyGuestFiles() throws {
        let opt = root.appendingPathComponent("opt/polyglot")
        let ios = opt.appendingPathComponent("ios"), bin = ios.appendingPathComponent("bin")
        try fm.createDirectory(at: bin, withIntermediateDirectories: true)
        func put(_ src: URL, _ dst: URL, exec: Bool = false) throws {
            // (unchanged files are left alone: a program's file staying the same lets lxl's plan find it again)
            if let a = try? Data(contentsOf: src), let b = try? Data(contentsOf: dst), a == b { return }
            try? fm.removeItem(at: dst)
            try fm.copyItem(at: src, to: dst)
            if exec { try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dst.path) }
        }
        let guest = resources.appendingPathComponent("guest"), guestBin = resources.appendingPathComponent("guest-bin")
        try put(resources.appendingPathComponent("languages/lib.sh"), opt.appendingPathComponent("lib.sh"))
        try put(guest.appendingPathComponent("ios-lib.sh"), opt.appendingPathComponent("ios-lib.sh"))
        for f in ["setup.sh", "bashrc"] { try put(guest.appendingPathComponent(f), ios.appendingPathComponent(f)) }
        for f in ["dpkg-deb", "python-launcher"] { try put(guestBin.appendingPathComponent(f), bin.appendingPathComponent(f), exec: true) }
    }

    func openSession() throws {
        if sessionOpen { return }
        guard jitMode != 0 else { throw LinuxError("No way to run Linux programs: " + jitMessage) }
        guard pg_session_open(root.path) == 0 else { throw LinuxError("lxl could not open the Linux root (see the log)") }
        try? fm.createDirectory(at: root.appendingPathComponent("root/projects"), withIntermediateDirectories: true)
        guard pg_mount(Paths.guestProjects, projectsDir.path) == 0 else { throw LinuxError("lxl could not show the projects folder inside Linux") }
        sessionOpen = true
    }

    /// Removes Debian (everything installed in it). Only before a session was opened, or followed by a restart.
    func removeRoot() throws {
        try? fm.removeItem(at: root.deletingLastPathComponent().appendingPathComponent("rootfs.partial"))
        if fm.fileExists(atPath: root.path) { try fm.removeItem(at: root) }
    }

    // ---- programs

    static let baseEnv: [String: String] = [
        "PATH": "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "HOME": "/root", "USER": "root",
        "LOGNAME": "root", "SHELL": "/bin/bash", "LANG": "C.UTF-8", "TMPDIR": "/tmp", "TERM": "dumb",
        "NODE_OPTIONS": "--jitless", "DEBIAN_FRONTEND": "noninteractive", "POLYGLOT": "ios",
        // (each compiler cargo runs at once needs its own copy of rustc's ~200 MB of code memory and its memory:
        // the iPad's 6 cores would mean 6; guest/setup.sh sets the same for shells)
        "CARGO_BUILD_JOBS": "2",
    ]

    private static func env(_ extra: [String: String]) -> [String] {
        baseEnv.merging(extra) { $1 }.map { "\($0.key)=\($0.value)" }.sorted()
    }

    /// Starts a program. fds: host fds for its stdin/stdout/stderr (-1: /dev/null). pid, or nil (see the log).
    func spawn(_ argv: [String], env extra: [String: String], cwd: String, fds: (Int32, Int32, Int32), tty: OpaquePointer? = nil) -> Int? {
        guard sessionOpen else { return nil }
        let a = LinuxSystem.packed(argv), e = LinuxSystem.packed(LinuxSystem.env(extra))
        let pid = a.withUnsafeBufferPointer { ap in
            e.withUnsafeBufferPointer { ep in
                pg_spawn(ap.baseAddress, Int32(argv.count), ep.baseAddress, Int32(LinuxSystem.env(extra).count), cwd,
                         fds.0, fds.1, fds.2, tty)
            }
        }
        return pid > 0 ? Int(pid) : nil
    }

    private static func packed(_ strings: [String]) -> [CChar] {
        var out: [CChar] = []
        for s in strings { out += s.utf8CString }   // (utf8CString ends in \0)
        return out
    }

    func exec(_ script: String, cwd: String, env: [String: String], timeout: TimeInterval?, onOutput: ((String) -> Void)?) async -> ExecResult {
        await exec(script, cwd: cwd, env: env, login: true, timeout: timeout, onOutput: onOutput)
    }

    func exec(_ script: String, cwd: String = "/root", env: [String: String] = [:], login: Bool, timeout: TimeInterval?,
              onOutput: ((String) -> Void)?) async -> ExecResult {
        // (a cancelled task stops the program, as a timeout does: the self-test's Stop)
        let stop = StopFlag()
        return await withTaskCancellationHandler {
            await withCheckedContinuation { c in
                DispatchQueue.global(qos: .userInitiated).async {
                    c.resume(returning: self.execSync(script, cwd: cwd, env: env, login: login, timeout: timeout, stop: stop, onOutput: onOutput))
                }
            }
        } onCancel: { stop.set() }
    }

    private func execSync(_ script: String, cwd: String, env: [String: String], login: Bool, timeout: TimeInterval?, stop: StopFlag,
                          onOutput: ((String) -> Void)?) -> ExecResult {
        var p: [Int32] = [0, 0]
        guard pipe(&p) == 0 else { return ExecResult(code: -1, output: "pipe: \(String(cString: strerror(errno)))") }
        let argv = ["/bin/bash"] + (login ? ["-l"] : []) + ["-c", script]
        guard let pid = spawn(argv, env: env, cwd: cwd, fds: (-1, p[1], p[1])) else {
            close(p[0]); close(p[1])
            return ExecResult(code: -1, output: sessionOpen ? "the program did not start (see the log)" : "Linux is not ready")
        }
        close(p[1])
        let reader = OutputReader(fd: p[0])
        var all = Data(), timedOut = false
        let deadline = timeout.map { Date().addingTimeInterval($0) }
        var code: Int32 = -1
        var ended = false
        var killedAt: Date?
        while true {
            let chunk = reader.read(waitMs: ended ? 0 : 200)
            if !chunk.isEmpty {
                all.append(chunk)
                if let onOutput, let s = reader.text(chunk) { onOutput(s) }
                continue
            }
            if ended { break }
            if pg_wait(pid, 0, &code) == 0 { ended = true; continue }
            if let deadline, !timedOut, Date() > deadline { timedOut = true; killedAt = Date(); pg_dump(); pg_signal(pid, 9) }
            if killedAt == nil, stop.isSet { killedAt = Date(); pg_signal(pid, 9) }
            if let killedAt, Date().timeIntervalSince(killedAt) > 20 {   // killed, but it does not end: give up on it
                pg_dump()
                all.append(Data("\n(the program did not end when it was stopped; see the lxl log)".utf8))
                break
            }
        }
        close(p[0])
        return ExecResult(code: code, output: String(decoding: all, as: UTF8.self), timedOut: timedOut)
    }

    /// A program with pipes for stdin and stdout (a language server). stderr goes to `onError` line by line.
    func process(_ command: String, cwd: String, env: [String: String] = [:], onError: @escaping (String) -> Void) -> LinuxProcess? {
        var inp: [Int32] = [0, 0], out: [Int32] = [0, 0], err: [Int32] = [0, 0]
        guard pipe(&inp) == 0, pipe(&out) == 0, pipe(&err) == 0 else { return nil }
        // (exec only before one plain command: Python's is "if [ -d .venv ]; then ...; fi; exec pylsp", and "exec if"
        // is a syntax error; until 2026-12-29 its language server never started on the iPad)
        let simple = command.range(of: #"[;&|\n]|^\s*((if|for|while|until|case|exec)\b|[{(])"#, options: .regularExpression) == nil
        let pid = spawn(["/bin/bash", "-l", "-c", simple ? "exec " + command : command], env: env, cwd: cwd, fds: (inp[0], out[1], err[1]))
        close(inp[0]); close(out[1]); close(err[1])
        guard let pid else { close(inp[1]); close(out[0]); close(err[0]); return nil }
        let errHandle = FileHandle(fileDescriptor: err[0], closeOnDealloc: true)
        let t = Thread {
            var buf = Data()
            while true {
                let d = errHandle.availableData
                if d.isEmpty { break }
                buf.append(d)
                while let nl = buf.firstIndex(of: 10) {
                    onError(String(decoding: buf[buf.startIndex..<nl], as: UTF8.self))
                    buf.removeSubrange(buf.startIndex...nl)
                }
            }
        }
        t.start()
        return LinuxProcess(pid: pid, stdin: FileHandle(fileDescriptor: inp[1], closeOnDealloc: true),
                            stdout: FileHandle(fileDescriptor: out[0], closeOnDealloc: true))
    }

    /// A terminal running `argv` (by default the interactive bash). Output arrives on a background thread.
    func terminal(_ argv: [String] = ["/bin/bash", "--rcfile", "/opt/polyglot/ios/bashrc", "-i"], cwd: String, env: [String: String] = [:],
                  rows: Int, cols: Int) -> TerminalProcess? {
        var p: [Int32] = [0, 0]
        guard sessionOpen, pipe(&p) == 0 else { return nil }
        guard let tty = pg_tty_new(p[1]) else { close(p[0]); close(p[1]); return nil }
        close(p[1])
        pg_tty_resize(tty, Int32(rows), Int32(cols))
        var e = env
        e["TERM"] = "xterm-256color"
        e["COLORTERM"] = "truecolor"
        guard let pid = spawn(argv, env: e, cwd: cwd, fds: (-1, -1, -1), tty: tty) else {
            pg_tty_close(tty); close(p[0]); return nil
        }
        return TerminalProcess(pid: pid, tty: tty, readFD: p[0])
    }
}

struct LinuxError: LocalizedError {
    var message: String
    init(_ m: String) { message = m }
    var errorDescription: String? { message }
}

/// Reads a pipe with a wait; text() turns chunks into strings without splitting a UTF-8 character.
final class OutputReader {
    let fd: Int32
    private var pending = Data()
    init(fd: Int32) { self.fd = fd }

    func read(waitMs: Int32) -> Data {
        var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
        guard poll(&pfd, 1, waitMs) > 0 else { return Data() }
        var buf = [UInt8](repeating: 0, count: 65536)
        let n = Foundation.read(fd, &buf, buf.count)
        return n > 0 ? Data(buf[0..<n]) : Data()
    }

    func text(_ chunk: Data) -> String? {
        pending.append(chunk)
        var cut = pending.count
        // keep an unfinished UTF-8 sequence at the end for the next chunk
        var i = pending.count - 1, back = 0
        while i >= 0 && back < 4 {
            let b = pending[pending.startIndex + i]
            if b & 0xC0 == 0x80 { i -= 1; back += 1; continue }
            let need = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1
            if need > back + 1 { cut = i }
            break
        }
        let s = String(decoding: pending.prefix(cut), as: UTF8.self)
        pending = Data(pending.suffix(from: pending.startIndex + cut))
        return s.isEmpty ? nil : s
    }
}

/// Set from any thread (a task's cancellation), read by exec's loop.
final class StopFlag: @unchecked Sendable {
    private let lock = NSLock()
    private var on = false
    func set() { lock.lock(); on = true; lock.unlock() }
    var isSet: Bool { lock.lock(); defer { lock.unlock() }; return on }
}

final class LinuxProcess {
    let pid: Int
    let stdin: FileHandle
    let stdout: FileHandle
    init(pid: Int, stdin: FileHandle, stdout: FileHandle) { self.pid = pid; self.stdin = stdin; self.stdout = stdout }
    var running: Bool { var c: Int32 = 0; return pg_wait(pid, 0, &c) == 1 }
    func stop() { pg_signal(pid, 15); DispatchQueue.global().asyncAfter(deadline: .now() + 2) { [pid] in pg_signal(pid, 9) } }
}

/// A program on an lxl terminal. Output comes on a reader thread until the program ended.
final class TerminalProcess {
    let pid: Int
    private let tty: OpaquePointer
    private let readFD: Int32
    private let lock = NSLock()
    private var closed = false
    var onOutput: (Data) -> Void = { _ in }
    var onExit: (Int32) -> Void = { _ in }
    private(set) var exitCode: Int32?

    init(pid: Int, tty: OpaquePointer, readFD: Int32) {
        self.pid = pid; self.tty = tty; self.readFD = readFD
    }

    /// Call once the handlers are set.
    func start() {
        let t = Thread { [self] in
            let reader = OutputReader(fd: readFD)
            var ended = false, code: Int32 = 0
            while true {
                let d = reader.read(waitMs: ended ? 0 : 100)
                if !d.isEmpty { onOutput(d); continue }
                if ended { break }
                if pg_wait(pid, 0, &code) == 0 { ended = true }
            }
            lock.lock()
            closed = true
            lock.unlock()
            pg_tty_close(tty)
            close(readFD)
            exitCode = code
            onExit(code)
        }
        t.name = "terminal \(pid)"
        t.start()
    }

    private func withTty(_ body: (OpaquePointer) -> Void) {
        lock.lock()
        defer { lock.unlock() }
        if !closed { body(tty) }
    }

    func send(_ bytes: [UInt8]) { withTty { t in bytes.withUnsafeBytes { pg_tty_input(t, $0.baseAddress, $0.count) } } }
    func send(_ text: String) { send(Array(text.utf8)) }
    func resize(rows: Int, cols: Int) { withTty { pg_tty_resize($0, Int32(rows), Int32(cols)) } }
    func interrupt() { send([3]) }
    func kill() { pg_signal(pid, 9) }
    var running: Bool { lock.lock(); defer { lock.unlock() }; return !closed }
}
