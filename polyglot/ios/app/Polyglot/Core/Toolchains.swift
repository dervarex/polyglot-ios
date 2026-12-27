import Foundation

/// Installs, checks and removes languages inside Debian, like Toolchains.kt: a language's folder is copied to
/// /opt/polyglot/languages/<id>/ and its install script (the iOS one where override.json names it) runs there as
/// root with lib.sh and ios-lib.sh loaded.
final class Toolchains {
    let linux: LinuxRunner
    let languages: Languages
    /// Host folder of /opt/polyglot (inside the root), and where lib.sh / ios-lib.sh come from.
    let optDir: URL
    let libSh: URL
    let iosLibSh: URL
    private let installLock = AsyncLock()

    init(linux: LinuxRunner, languages: Languages, optDir: URL, libSh: URL, iosLibSh: URL) {
        self.linux = linux; self.languages = languages; self.optDir = optDir; self.libSh = libSh; self.iosLibSh = iosLibSh
    }

    /// Installed state of every supported language and component (or of `ids`), with one start of bash.
    func status(_ ids: [String]? = nil) async -> [String: Bool] {
        let list = languages.all.filter { $0.spec.isSupported && (ids?.contains($0.id) ?? true) }
        guard !list.isEmpty else { return [:] }
        let script = list.map { l in
            "if ( \(l.spec.check) ) >/dev/null 2>&1; then echo \"@@ \(l.id) 1\"; else echo \"@@ \(l.id) 0\"; fi"
        }.joined(separator: "\n")
        return Toolchains.parseMarks(await linux.exec(script, timeout: 120).output)
    }

    /// Language servers installed (per language that has one; or of `ids`).
    func lspStatus(_ ids: [String]? = nil) async -> [String: Bool] {
        let list = languages.languages.filter { $0.spec.lsp != nil && $0.spec.isSupported && (ids?.contains($0.id) ?? true) }
        guard !list.isEmpty else { return [:] }
        let script = list.map { l in
            "if ( \(l.spec.lsp!.check) ) >/dev/null 2>&1; then echo \"@@ \(l.id) 1\"; else echo \"@@ \(l.id) 0\"; fi"
        }.joined(separator: "\n")
        return Toolchains.parseMarks(await linux.exec(script, timeout: 120).output)
    }

    static func parseMarks(_ out: String) -> [String: Bool] {
        var m: [String: Bool] = [:]
        for line in out.components(separatedBy: "\n") where line.hasPrefix("@@ ") {
            let p = line.split(separator: " ")
            if p.count == 3 { m[String(p[1])] = p[2] == "1" }
        }
        return m
    }

    func version(_ id: String) async -> String {
        guard let v = languages[id]?.spec.version, !v.isEmpty else { return "" }
        return await linux.exec("\(v) 2>&1 | head -5", timeout: 120).output.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    /// Copies the language folder and the helper scripts into Debian.
    func sync(_ l: Language) throws {
        let fm = FileManager.default
        let dest = optDir.appendingPathComponent("languages/\(l.id)")
        try? fm.removeItem(at: dest)
        try fm.createDirectory(at: dest.deletingLastPathComponent(), withIntermediateDirectories: true)
        try fm.copyItem(at: l.dir, to: dest)
        for (src, name) in [(libSh, "lib.sh"), (iosLibSh, "ios-lib.sh")] {
            let to = optDir.appendingPathComponent(name)
            try? fm.removeItem(at: to)
            try fm.copyItem(at: src, to: to)
        }
    }

    func script(_ l: Language, _ name: String) -> String {
        "cd \(Paths.guestLanguages)/\(l.id) && POLYGLOT_LANG=\(l.id) bash -c 'set -euo pipefail; . /opt/polyglot/lib.sh; . /opt/polyglot/ios-lib.sh; . ./\(name)'"
    }

    struct InstallResult {
        var ok = false
        /// languages whose install or check found code memory missing (not prepared at launch): their steps run
        /// again after the relaunch, also if their check passes then (the JDK checks out with Zero, the
        /// interpreter it falls back to when its JIT memory is missing)
        var relaunch: [String] = []
        /// languages whose steps ran through without that
        var done: [String] = []
        /// an install script ran longer than `timeout` and was stopped
        var timedOut = false
    }

    /// Installs `id` and what it needs that is missing, and runs the steps of those in `again` (stopped by a
    /// relaunch last time) once more. ok when it checks as installed afterwards.
    /// A check that fails only because code memory was missing does not stop the rest: the install's new programs
    /// are prepared at the next launch all together (build tools and Rust: one relaunch, not two).
    func install(_ id: String, force: Bool = false, again: Set<String> = [], timeout: TimeInterval? = nil,
                 onOutput: @escaping (String) -> Void) async -> InstallResult {
        await installLock.run(waiting: { onOutput("==> Waiting for the other install to finish\n") }) {
            // (only these: the others' checks start their programs, a JVM or node, for nothing)
            let deps = languages.withDependencies(id).map(\.id)
            var state = await status(deps)
            var res = InstallResult()
            for l in languages.withDependencies(id) {
                if state[l.id] == true && !(force && l.id == id) && !again.contains(l.id) { continue }
                let before = linux.missingCode
                guard l.spec.isSupported else { onOutput("==> \(l.name) is not available on iPad\n"); return res }
                onOutput("==> Installing \(l.name)\n")
                do { try sync(l) } catch { onOutput("==> \(l.name): \(error.localizedDescription)\n"); return res }
                let r = await linux.exec(script(l, l.spec.installScript), cwd: "\(Paths.guestLanguages)/\(l.id)", env: [:], timeout: timeout, onOutput: onOutput)
                if !r.ok {
                    res.timedOut = r.timedOut
                    if r.code == -1, !r.output.isEmpty, r.output.count < 300 { onOutput(r.output + "\n") }   // (did not start)
                    onOutput("==> \(l.name): install script failed (exit \(r.code)\(r.code == 133 ? ": a program got SIGTRAP, see Settings → lxl log" : ""))\n")
                    if linux.missingCode > before { res.relaunch.append(l.id) }
                    return res
                }
                let checked = await linux.exec(l.spec.check, timeout: 120).ok
                if linux.missingCode > before {
                    res.relaunch.append(l.id)
                    if !checked {
                        onOutput("==> \(l.name): installed; it runs once Polyglot is opened again through StikDebug (code memory)\n")
                        state.merge(await status([l.id])) { $1 }
                        continue
                    }
                } else { res.done.append(l.id) }
                if !checked {
                    onOutput("==> \(l.name): installed, but its check still fails: \(l.spec.check)\n"); return res
                }
                onOutput("==> \(l.name) ready\n")
                state.merge(await status([l.id])) { $1 }
            }
            res.ok = res.relaunch.isEmpty || state[id] == true
            return res
        }
    }

    func uninstall(_ id: String, onOutput: @escaping (String) -> Void) async -> Bool {
        guard let l = languages[id] else { return false }
        return await installLock.run(waiting: {}) {
            do { try sync(l) } catch { return false }
            guard FileManager.default.fileExists(atPath: l.file(l.spec.uninstallScript).path) else { return false }
            return await linux.exec(script(l, l.spec.uninstallScript), cwd: "\(Paths.guestLanguages)/\(l.id)", env: [:], timeout: nil, onOutput: onOutput).ok
        }
    }
}

/// One at a time (installs share apt and /usr/local).
actor AsyncLock {
    private var busy = false
    private var waiters: [CheckedContinuation<Void, Never>] = []

    func run<T>(waiting: () -> Void, _ body: () async -> T) async -> T {
        if busy {
            waiting()
            await withCheckedContinuation { waiters.append($0) }
        }
        busy = true
        defer {
            if waiters.isEmpty { busy = false } else { waiters.removeFirst().resume() }
        }
        return await body()
    }
}
