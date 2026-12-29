import Foundation
import Observation
import UIKit

/// The self-test (Settings → Self-Test): what the Mac e2e does (e2e/e2e.py), inside the app, with the app's own
/// code for installs (AppModel.installNow), projects (Projects.create) and actions (Projects.command/script). For
/// each chosen language: install it and what it needs, its version, every template's build/run/test/check, a
/// broken sample whose error line must be reported, the language server's answer to initialize; Java also starts
/// 8 x 2 JVMs side by side, Rust also builds with a crate from crates.io. Projects go to /root/selftest, not to
/// the project list.
///
/// A step that finds code memory missing (lxl's plan) stops the test: after the relaunch through StikDebug it goes
/// on by itself with that step. So does a step the app was closed in. A step is started at most 3 times.
/// State: Documents/selftest.json. Report: Documents/selftest-report.txt, rewritten after each step (RESULT lines
/// as the e2e writes them, then each failure's output and the end of the lxl log). Docs: docs/testing.md
@MainActor @Observable
final class SelfTestRunner {
    enum Kind: Hashable {
        case install(String), version(String), javaStress, action(String, String, Action), errorSample(String), lsp(String), crate
    }
    struct Step: Hashable { var kind: Kind; var name: String }

    struct Result: Codable, Identifiable {
        var id = UUID()
        var name: String
        var status: String       // ok, FAIL, relaunch
        var detail: String
        var details: String?     // a failure: its output and the end of the lxl log
    }

    struct State: Codable {
        var languages: [String]
        var next = 0             // the step to run
        var tries = 0            // starts of that step so far (a relaunch or a closed app runs it again)
        var started = Date()
        var finished: Date?
        var stopped = false
        var results: [Result] = []
        var launches: [String] = []
        var relaunches: [String] = []
    }

    static let guestDir = "/root/selftest"
    static let maxTries = 3
    static let launchArgument = "-selftest"   // -selftest rust,java: start at launch (CI in the simulator)

    unowned let app: AppModel
    private(set) var state: State?
    private(set) var current: String?
    private(set) var running = false { didSet { app.keepAwake() } }
    @ObservationIgnored private var task: Task<Void, Never>?
    /// when the running step started, and its own task (Skip cancels only that)
    private(set) var stepStarted: Date?
    @ObservationIgnored private var stepTask: Task<(Bool, String), Never>?
    @ObservationIgnored private var skipped = false

    /// stops the running step and goes on with the next; the report gets where every program was (a step that hangs)
    func skipStep() {
        guard let t = stepTask, !skipped else { return }
        pg_dump()
        skipped = true
        t.cancel()
    }
    let stateURL: URL
    let reportURL: URL

    init(app: AppModel) {
        self.app = app
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        stateURL = docs.appendingPathComponent("selftest.json")
        reportURL = docs.appendingPathComponent("selftest-report.txt")
        if let d = try? Data(contentsOf: stateURL) { state = try? JSONDecoder().decode(State.self, from: d) }
    }

    /// started, not finished, not stopped: it goes on once Debian is ready
    var unfinished: Bool { state.map { $0.finished == nil && !$0.stopped } ?? false }
    var steps: [Step] { state.map { SelfTestRunner.steps($0.languages, app.languages) } ?? [] }

    static func steps(_ ids: [String], _ ls: Languages) -> [Step] {
        var out: [Step] = [], installs = Set<String>()
        for id in ids {
            guard let l = ls[id] else { continue }
            for d in ls.withDependencies(id) where installs.insert(d.id).inserted {
                out.append(Step(kind: .install(d.id), name: "install \(d.id)"))
            }
            out.append(Step(kind: .version(id), name: "version \(id)"))
            if id == "java" { out.append(Step(kind: .javaStress, name: "java stress: 8 x 2 JVMs at once")) }
            for t in l.spec.templateList {
                for a in [Action.build, .run, .test, .check] where command(t, l, a) != nil {
                    out.append(Step(kind: .action(id, t.id, a), name: "\(id)/\(t.id) \(a.rawValue.lowercased())"))
                }
            }
            if let st = l.spec.selftest { out.append(Step(kind: .errorSample(id), name: "\(id) error on line \(st.errorLine)")) }
            if l.spec.lsp != nil { out.append(Step(kind: .lsp(id), name: "\(id) language server answers")) }
            if id == "rust" { out.append(Step(kind: .crate, name: "rust: build with a crate from crates.io")) }
        }
        return out
    }

    static func command(_ t: Template, _ l: Language, _ a: Action) -> String? {
        switch a {
        case .build: t.build
        case .run: t.run ?? l.spec.runFile
        case .test: t.test
        case .check: t.check
        }
    }

    // ---- start, go on, stop

    func start(_ ids: [String]) {
        guard !running, app.linux != nil, !ids.isEmpty else { return }
        try? FileManager.default.removeItem(at: app.runner.hostURL(SelfTestRunner.guestDir))
        state = State(languages: ids)
        save()
        run()
    }

    /// once Debian is ready at launch: an unfinished test goes on
    func resume() { if unfinished && !running { run() } }

    func stop() {
        task?.cancel()
        state?.stopped = true
        save()
        writeReport()
    }

    /// demo mode (screenshots): a test that went halfway
    func demo() {
        var s = State(languages: ["rust", "java"])
        s.next = 9
        s.launches = ["launch 1 at 2026-12-26 09:41:00: prepared at launch: 412 spans, 980 MB; memory: 1210 MB in use, iOS allows 1780 MB more"]
        s.relaunches = ["install rust [rustc]"]
        let r: [(String, String, String)] = [
            ("install base", "ok", "41.2s"), ("install build", "ok", "2 min 3 s"),
            ("install rust", "relaunch", "1 min 40 s, code memory missing (rustc): runs again after the relaunch"),
            ("install rust", "ok", "12.0s"), ("version rust", "ok", "1.6s, rustc 1.101.0 (2026-12-24)"), ("rust/file run", "ok", "3.4s"),
            ("rust/cargo build", "ok", "18.9s"), ("rust/cargo run", "ok", "1.2s"),
            ("rust/cargo test", "FAIL", "timed out (where programs were: in the lxl log below)")]
        s.results = r.map { Result(name: $0.0, status: $0.1, detail: $0.2) }
        state = s
    }

    func discard() {
        guard !running else { return }
        state = nil
        try? FileManager.default.removeItem(at: stateURL)
        try? FileManager.default.removeItem(at: reportURL)
    }

    private func run() {
        guard state != nil else { return }
        running = true
        if let w = app.workspace { w.close(); app.workspace = nil }   // (nothing else starts programs meanwhile)
        state!.launches.append(launchLine())
        save()
        writeReport()
        task = Task {
            while !app.installing.isEmpty { try? await Task.sleep(nanoseconds: 1_000_000_000) }   // (one already going)
            let all = steps
            while let s = state, s.next < all.count, !Task.isCancelled {
                let step = all[s.next]
                if s.tries >= SelfTestRunner.maxTries {   // each start ended in a relaunch or a closed app
                    record(step.name, "FAIL", "started \(s.tries) times without finishing", logTail(200))
                    advance()
                    continue
                }
                if let failed = installFailed(for: step) {   // (it would only fail too, and fill the report)
                    record(step.name, "skip", "\(failed) failed", nil)
                    advance()
                    continue
                }
                state!.tries += 1
                save()
                current = step.name
                let before = app.linux?.missingCode ?? 0, mark = logSize()
                let t0 = Date(), out = TextSink()
                skipped = false
                stepStarted = t0
                let child = Task { await self.perform(step, out) }
                stepTask = child
                let (ok, detail) = await withTaskCancellationHandler { await child.value } onCancel: { child.cancel() }
                stepTask = nil
                stepStarted = nil
                if Task.isCancelled { break }
                let took = SelfTestRunner.duration(Date().timeIntervalSince(t0))
                if skipped {
                    try? await Task.sleep(nanoseconds: 500_000_000)   // (the dump's last lines)
                    record(step.name, "skip", "\(took), skipped by hand (where programs were: below)", failure(out.text, log: 400))
                    advance()
                    continue
                }
                var isInstall = false
                if case .install = step.kind { isInstall = true }   // (a package script may have failed: installs redo it)
                if (app.linux?.missingCode ?? 0) > before, ok, !isInstall {
                    // (it worked all the same, e.g. stub memory that ran short while a program ran: the plan has what
                    // was missing for the next launch, no relaunch for it; until 2026-12-29 that cost 7 of 12 on the iPad)
                    let what = missedInLog(since: mark) ?? SelfTestRunner.missing(out.text)
                    record(step.name, "ok", took + (detail.isEmpty ? "" : ", " + detail) + "; code memory was missing (\(what)): prepared at the next launch",
                           missingLines(since: mark))
                } else if (app.linux?.missingCode ?? 0) > before {
                    let what = missedInLog(since: mark) ?? SelfTestRunner.missing(out.text)
                    if state!.tries < SelfTestRunner.maxTries {
                        state!.relaunches.append("\(step.name) [\(what)]")
                        record(step.name, "relaunch", "\(took), code memory missing (\(what)): runs again after the relaunch", missingLines(since: mark))
                        stopForRelaunch()
                        return
                    }
                    record(step.name, ok ? "ok" : "FAIL", "\(took), code memory still missing (\(what))", ok ? nil : failure(out.text))
                } else {
                    record(step.name, ok ? "ok" : "FAIL", took + (detail.isEmpty ? "" : ", " + detail), ok ? nil : failure(out.text))
                }
                advance()
            }
            current = nil
            running = false
            if !Task.isCancelled, state != nil, state!.next >= all.count { state!.finished = Date() }
            save()
            writeReport()
        }
    }

    private func stopForRelaunch() {
        current = nil
        running = false
        save()
        writeReport()
        app.linux?.savePlan()
        app.message = "The self-test needs a relaunch (code memory). Close Polyglot and open it again through StikDebug: the self-test goes on by itself."
    }

    /// the failed install among those a step needs ("install build"), if one did
    private func installFailed(for step: Step) -> String? {
        let id: String
        switch step.kind {
        case .install: return nil
        case .version(let i), .action(let i, _, _), .errorSample(let i), .lsp(let i): id = i
        case .javaStress: id = "java"
        case .crate: id = "rust"
        }
        let failed = Set((state?.results ?? []).filter { $0.status == "FAIL" }.map(\.name))
        return app.languages.withDependencies(id).map { "install \($0.id)" }.first(where: failed.contains)
    }

    private func advance() {
        state!.next += 1
        state!.tries = 0
        save()
        writeReport()
    }

    private func record(_ name: String, _ status: String, _ detail: String, _ details: String?) {
        state?.results.append(Result(name: name, status: status, detail: detail, details: details))
    }

    // ---- the steps

    private func perform(_ step: Step, _ out: TextSink) async -> (Bool, String) {
        let r = app.runner
        switch step.kind {
        case .install(let id):
            let res = await app.installNow(id, timeout: 45 * 60, also: out.add)
            return (res.ok, res.timedOut ? "timed out after 45 min (where programs were: in the lxl log below)" : "")
        case .version(let id):
            guard let spec = app.languages[id]?.spec else { return (false, "unknown") }
            let v = spec.version.flatMap { $0.isEmpty ? nil : $0 } ?? "true"
            // (the check first: a version command ending in "| head" exits 0 without the program)
            let e = await r.exec("( \(spec.check) ) >/dev/null 2>&1 || { echo \"its check fails: \"\(shq(spec.check)); exit 1; }\n\(v) 2>&1",
                                 cwd: "/root", env: [:], timeout: 300, onOutput: out.add)
            return (e.ok, SelfTestRunner.firstLine(e.output))
        case .javaStress:
            let e = await r.exec("for i in $(seq 8); do java -version 2>&1 | tail -1 & java -version 2>&1 | tail -1 & wait; done",
                                 cwd: "/root", env: [:], timeout: 900, onOutput: out.add)
            let n = e.output.components(separatedBy: "64-Bit").count - 1
            return (e.ok && n == 16, "\(n) of 16 started")
        case .action(let id, let tid, let action):
            guard let l = app.languages[id], let t = l.spec.templateList.first(where: { $0.id == tid }) else { return (false, "no template \(tid)") }
            let p: Project
            do { p = try project(l, t, name: id == "rust" ? "\(id)_\(tid)" : "\(id)-\(tid)") } catch { return (false, error.localizedDescription) }
            let dir = SelfTestRunner.guestDir + "/" + p.name
            let file = p.config.open.map { dir + "/" + $0 }
            guard let cmd = Projects.command(p, l, action, file: file) else { return (false, "no command") }
            let e = await r.exec(Projects.script(cmd), cwd: dir, env: Projects.actionEnv(p, guestDir: dir, file: file), timeout: 1200, onOutput: out.add)
            let expect = t.expect.map { Projects.subst($0, Projects.placeholders(p.name)) }
            let seen = action != .run || expect == nil || e.output.contains(expect!)
            return (e.ok && seen, SelfTestRunner.why(e) ?? (seen ? "" : "no '\(expect!)' in the output"))
        case .errorSample(let id):
            guard let l = app.languages[id], let st = l.spec.selftest,
                  let t = l.spec.templateList.first(where: { $0.run == nil }) ?? l.spec.templateList.first else { return (false, "no template") }
            let p: Project
            do { p = try project(l, t, name: "\(id)_err") } catch { return (false, error.localizedDescription) }
            let open = p.config.open ?? t.open, dst = p.dir.appendingPathComponent(open)
            try? FileManager.default.removeItem(at: dst)
            do { try FileManager.default.copyItem(at: l.file(st.errorFile), to: dst) } catch { return (false, error.localizedDescription) }
            guard let cmd = st.errorCommand ?? l.spec.runFile else { return (false, "no command") }
            let dir = SelfTestRunner.guestDir + "/" + p.name
            let e = await r.exec(Projects.script(cmd), cwd: dir, env: Projects.actionEnv(p, guestDir: dir, file: dir + "/" + open), timeout: 900, onOutput: out.add)
            // (file:3: as gcc/rustc/python write it, "file.js:3" alone on a line as node does, line 3, (3,)
            let n = st.errorLine
            let re = try? NSRegularExpression(pattern: "(:\(n):|:\(n)$|line \(n)\\b|\\(\(n),)", options: [.anchorsMatchLines])
            let seen = re?.firstMatch(in: e.output, range: NSRange(e.output.startIndex..., in: e.output)) != nil
            return (!e.ok && seen, e.timedOut ? "timed out" : "exit \(e.code)" + (seen ? "" : ", line \(n) not named"))
        case .lsp(let id):
            guard let l = app.languages[id], let spec = l.spec.lsp, let linux = app.linux else { return (false, "no language server") }
            let c = await r.exec(spec.check, cwd: "/root", env: [:], timeout: 300, onOutput: out.add)
            guard c.ok else { return (false, "not installed (\(spec.check))") }
            let name = l.spec.selftest != nil ? "\(id)_err" : (id == "rust" ? "\(id)_" : "\(id)-") + (l.spec.templateList.first?.id ?? "")
            let caps = await SelfTestRunner.lspCheck(linux, spec, dir: SelfTestRunner.guestDir + "/" + name, name: name, out: out)
            return (caps != nil, caps ?? "no answer to initialize")
        case .crate:
            guard let l = app.languages["rust"], let t = l.spec.templateList.first(where: { $0.id == "cargo" }) ?? l.spec.templateList.last else { return (false, "no template") }
            let p: Project
            do { p = try project(l, t, name: "rust_crate") } catch { return (false, error.localizedDescription) }
            let dir = SelfTestRunner.guestDir + "/" + p.name
            let cmd = "cargo add itoa@1\n" + (p.config.build ?? "cargo build")
            let e = await r.exec(Projects.script(cmd), cwd: dir, env: Projects.actionEnv(p, guestDir: dir, file: nil), timeout: 1800, onOutput: out.add)
            return (e.ok, SelfTestRunner.why(e) ?? "")
        }
    }

    /// the project in /root/selftest (made from the template once; a relaunch goes on with it)
    private func project(_ l: Language, _ t: Template, name: String) throws -> Project {
        let parent = app.runner.hostURL(SelfTestRunner.guestDir), dir = parent.appendingPathComponent(name)
        if FileManager.default.fileExists(atPath: dir.appendingPathComponent(Projects.configName).path),
           let p = Projects.open(dir, languages: app.languages) { return p }
        try? FileManager.default.removeItem(at: dir)   // (made only in part)
        try FileManager.default.createDirectory(at: parent, withIntermediateDirectories: true)
        return try Projects.create(in: parent, name: name, language: l, template: t)
    }

    /// Starts the language server and asks initialize (180 s): its capabilities, or nil.
    private static func lspCheck(_ linux: LinuxSystem, _ spec: LspSpec, dir: String, name: String, out: TextSink) async -> String? {
        let env = ["PROJECT": dir, "NAME": name]
        let proc: LinuxProcess? = await withCheckedContinuation { c in   // (starting a program: never on the main thread)
            DispatchQueue.global(qos: .userInitiated).async {
                c.resume(returning: linux.process(spec.command, cwd: dir, env: env, onError: { out.add("lsp: " + $0 + "\n") }))
            }
        }
        guard let proc else { out.add("the language server did not start\n"); return nil }
        let client = LspClient(input: proc.stdout, output: proc.stdin, settings: spec.settings) { out.add($0 + "\n") }
        var caps: String?
        do {
            let res = try await client.initialize(rootPath: dir, options: spec.initializationOptions)
            let keys = (res["capabilities"]?.object?.keys).map(Array.init) ?? []
            let shown = ["completionProvider", "hoverProvider", "definitionProvider"].filter(keys.contains)
            caps = shown.isEmpty ? "\(keys.count) capabilities" : shown.joined(separator: ",")
        } catch {
            out.add("initialize: \(error.localizedDescription)\n")
        }
        await client.shutdown()
        proc.stop()
        return caps
    }

    // ---- report

    private func save() {
        guard let state, let d = try? JSONEncoder().encode(state) else { return }
        try? d.write(to: stateURL, options: .atomic)
    }

    func report() -> String {
        guard let s = state else { return "" }
        let info = Bundle.main.infoDictionary ?? [:]
        var t = "Polyglot self-test\n"
        t += "app \(info["CFBundleShortVersionString"] as? String ?? "?") (build \(info["CFBundleVersion"] as? String ?? "?")"
        t += ", commit \(info["PolyglotCommit"] as? String ?? "?")) · \(SelfTestRunner.machine()) · iPadOS \(UIDevice.current.systemVersion)\n"
        t += "languages: \(s.languages.joined(separator: ", "))\n"
        t += "started \(SelfTestRunner.time(s.started))" + (s.finished.map { ", finished \(SelfTestRunner.time($0)) (\(SelfTestRunner.duration($0.timeIntervalSince(s.started))))" } ?? "")
        t += s.stopped ? ", stopped by hand" : (s.finished == nil ? ", not finished" : "")
        t += "\n\n" + s.launches.joined(separator: "\n") + "\n\n"
        for r in s.results {
            let tag = ["ok": "ok  ", "FAIL": "FAIL", "skip": "skip"][r.status] ?? "rel "
            t += "RESULT \(tag) \(r.name)" + (r.detail.isEmpty ? "" : "  (\(r.detail))") + "\n"
        }
        let all = steps
        if s.next < all.count {
            t += "\nnot run yet: " + all[s.next...].map(\.name).joined(separator: ", ") + "\n"
        }
        let failed = s.results.filter { $0.status == "FAIL" }
        let ok = s.results.filter { $0.status == "ok" }.count
        let byHand = s.results.filter { $0.status == "skip" && $0.detail.contains("by hand") }.count
        let skipped = s.results.filter { $0.status == "skip" }.count - byHand
        t += "\nrelaunches (steps run again after code memory was missing): \(s.relaunches.count)" + (s.relaunches.isEmpty ? "" : ": " + s.relaunches.joined(separator: ", "))
        t += "\n\(ok) ok, \(failed.count) failed" + (failed.isEmpty ? "" : ": " + failed.map(\.name).joined(separator: ", "))
        t += (skipped > 0 ? ", \(skipped) skipped (an install they need failed)" : "")
            + (byHand > 0 ? ", \(byHand) skipped by hand" : "") + "\n"
        // (failures, steps skipped by hand with where programs were, and what relaunches found missing)
        for f in s.results where f.details != nil {
            t += "\n\n=== \(f.status) \(f.name) (\(f.detail))\n" + f.details!
        }
        return t
    }

    func writeReport() { if state != nil { try? Data(report().utf8).write(to: reportURL, options: .atomic) } }

    private func launchLine() -> String {
        let n = (state?.launches.count ?? 0) + 1, l = app.linux
        let plan = (l?.detached ?? false) ? "prepared at launch: \(l?.planMessage ?? "")" : "no code plan (\(l?.jitMessage ?? ""))"
        var line = "launch \(n) at \(SelfTestRunner.time(Date())): \(plan); memory: \(pg_footprint_mb()) MB in use, iOS allows \(pg_available_mb()) MB more"
        // what went wrong while preparing (lxl.log starts anew at each launch, and preparing is at its start)
        let problems = logHead(2_000_000).filter { $0.range(of: SelfTestRunner.prepareTrouble, options: .regularExpression) != nil }
        for p in problems.prefix(8) { line += "\n    " + p }
        return line
    }

    static let prepareTrouble = #"not made|no room for|debugger answered|cannot make|debugger is gone|no writable alias|could not be made|^\S+ plan: |more than 2048"#

    private func logSize() -> UInt64 {
        guard let url = app.lxlLogFile, let h = try? FileHandle(forReadingFrom: url) else { return 0 }
        defer { try? h.close() }
        return (try? h.seekToEnd()) ?? 0
    }

    private func logHead(_ bytes: Int) -> [Substring] {
        guard let url = app.lxlLogFile, let h = try? FileHandle(forReadingFrom: url) else { return [] }
        defer { try? h.close() }
        return String(decoding: (try? h.read(upToCount: bytes)) ?? Data(), as: UTF8.self).split(separator: "\n")
    }

    /// lxl's lines about missing code memory while a step ran (for a relaunch: which file, how much, which pool)
    private func missingLines(since mark: UInt64) -> String? {
        guard let url = app.lxlLogFile, let h = try? FileHandle(forReadingFrom: url) else { return nil }
        defer { try? h.close() }
        let end = (try? h.seekToEnd()) ?? 0
        try? h.seek(toOffset: max(mark, end > 4_000_000 ? end - 4_000_000 : 0))
        var seen = Set<Substring>(), out: [Substring] = []
        for line in String(decoding: (try? h.readToEnd()) ?? Data(), as: UTF8.self).split(separator: "\n")
        where line.range(of: #"not prepared|stub memory|no room|no address space|fitted|cannot load code"#, options: .regularExpression) != nil {
            let text = line.drop { $0 != " " }   // (without the time: the same line from several processes once)
            if seen.insert(text).inserted { out.append(line) }
        }
        return out.isEmpty ? nil : "--- lxl log lines about missing code memory\n" + out.suffix(30).joined(separator: "\n")
    }

    /// what lxl found missing while a step ran (its log names the file; the program itself only says "failed to map")
    private func missedInLog(since mark: UInt64) -> String? {
        guard let url = app.lxlLogFile, let h = try? FileHandle(forReadingFrom: url) else { return nil }
        defer { try? h.close() }
        let end = (try? h.seekToEnd()) ?? 0
        try? h.seek(toOffset: max(mark, end > 4_000_000 ? end - 4_000_000 : 0))
        var names: [String] = []
        for line in String(decoding: (try? h.readToEnd()) ?? Data(), as: UTF8.self).split(separator: "\n") {
            var name: String?
            if let r = line.range(of: " needs code memory that was not prepared") {
                name = (String(line[..<r.lowerBound].split(separator: " ").last ?? "") as NSString).lastPathComponent
            } else if line.contains("JIT memory") && line.contains("not prepared at launch") { name = "JIT memory" }
            else if line.contains("more stub memory") { name = "stubs" }
            if let name, !name.isEmpty, !names.contains(name) { names.append(name) }
        }
        return names.isEmpty ? nil : names.prefix(4).joined(separator: ", ") + (names.count > 4 ? " and \(names.count - 4) more" : "")
    }

    private func failure(_ output: String, log: Int = 200) -> String {
        let lines = output.split(separator: "\n", omittingEmptySubsequences: false)
        // (apt's real error is often far above its last lines: "dpkg: error processing archive ...")
        let errors = lines.filter { $0.range(of: SelfTestRunner.errorWords, options: [.regularExpression, .caseInsensitive]) != nil }.suffix(60)
        return "--- output lines that look like errors (last 60)\n" + errors.joined(separator: "\n")
            + "\n--- output (last 80 lines)\n" + lines.suffix(80).joined(separator: "\n")
            + "\n--- lxl log (last \(log) lines)\n" + logTail(log)
    }

    static let errorWords = #"error|fail|fatal|denied|not permitted|segmentation|signal|killed|abort|cannot|unable|no such|lxl:|panic|exception"#

    /// the end of lxl.log without its "program started" lines (LXL_LOG_EXEC: hundreds a second while dpkg works),
    /// then the last few of those: a crash report, or where every thread was when a step timed out
    private func logTail(_ lines: Int) -> String {
        guard let url = app.lxlLogFile, let h = try? FileHandle(forReadingFrom: url) else { return "(no lxl log)" }
        defer { try? h.close() }
        let end = (try? h.seekToEnd()) ?? 0
        try? h.seek(toOffset: end > 4_000_000 ? end - 4_000_000 : 0)
        let all = String(decoding: (try? h.readToEnd()) ?? Data(), as: UTF8.self).split(separator: "\n")
        let starts = all.filter { $0.contains(": execve ") }
        let rest = all.filter { !$0.contains(": execve ") && !$0.contains("asking the debugger for") }.suffix(lines)
        return (rest.isEmpty ? "(nothing but program starts)" : rest.joined(separator: "\n"))
            + "\n--- last programs started\n" + starts.suffix(15).joined(separator: "\n")
    }

    // ---- small things

    /// what lxl found missing, from a step's output (as e2e.py's relaunch_reason)
    static func missing(_ out: String) -> String {
        for line in out.split(separator: "\n") {
            if let r = line.range(of: #"lxl: (\S+) needs (code memory|more stub memory)"#, options: .regularExpression) {
                let words = line[r].split(separator: " ")
                return (String(words[1]) as NSString).lastPathComponent + (line[r].contains("stub") ? " stubs" : "")
            }
            if line.contains("lxl: ") && line.contains("not prepared at launch") { return line.contains("JIT") ? "JIT memory" : "write+exec memory" }
        }
        return "?"
    }

    static func why(_ e: ExecResult) -> String? {
        e.timedOut ? "timed out (where programs were: in the lxl log below)" : (e.ok ? nil : "exit \(e.code)")
    }

    /// (not rustc's "<jemalloc>: MADV_DONTNEED does not work" warning, which comes first under lxl)
    static func firstLine(_ s: String) -> String {
        String(s.split(separator: "\n").first { !$0.trimmingCharacters(in: .whitespaces).isEmpty && !$0.hasPrefix("<jemalloc>") } ?? "")
            .trimmingCharacters(in: .whitespaces)
    }

    static func duration(_ s: TimeInterval) -> String {
        s < 60 ? String(format: "%.1fs", s) : (s < 3600 ? "\(Int(s) / 60) min \(Int(s) % 60) s" : "\(Int(s) / 3600) h \(Int(s) % 3600 / 60) min")
    }

    static func time(_ d: Date) -> String {
        let f = DateFormatter()
        f.dateFormat = "yyyy-MM-dd HH:mm:ss"
        return f.string(from: d)
    }

    static func machine() -> String {
        if let sim = ProcessInfo.processInfo.environment["SIMULATOR_MODEL_IDENTIFIER"] { return sim + " (simulator)" }
        var u = utsname()
        uname(&u)
        return withUnsafeBytes(of: &u.machine) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
    }
}

/// Text from any thread (a step's output), the newest ~200 KB.
final class TextSink: @unchecked Sendable {
    private let lock = NSLock()
    private var buf = ""
    func add(_ s: String) {
        lock.lock()
        buf += s
        if buf.utf8.count > 400_000 { buf = String(buf.suffix(200_000)) }
        lock.unlock()
    }
    var text: String { lock.lock(); defer { lock.unlock() }; return buf }
}
