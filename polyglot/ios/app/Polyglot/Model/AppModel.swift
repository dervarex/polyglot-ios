import Foundation
import Observation
import UIKit

/// Everything the app shows: the Linux system's state, languages, projects and the open project.
@MainActor @Observable
final class AppModel {
    enum Phase: Equatable {
        case starting
        case needsJit(String)              // no executable memory: how to get it
        case needsDebian                   // the first start: Debian is downloaded on request
        case installing(String, Double?)   // setting up Debian: step and progress
        case ready
        case failed(String)
    }

    var phase: Phase = .starting { didSet { keepAwake() } }
    let demo: Bool
    let linux: LinuxSystem?
    let runner: LinuxRunner
    let languages: Languages
    let toolchains: Toolchains
    let resources: URL

    var installed: [String: Bool] = [:]
    var lspInstalled: [String: Bool] = [:]
    var versions: [String: String] = [:]
    /// (while something installs the screen stays on: a locked iPad suspends the app, and with it the downloads)
    var installing: Set<String> = [] { didSet { keepAwake() } }
    /// Settings → Self-Test (it goes on by itself after a relaunch)
    private(set) var selfTest: SelfTestRunner!
    func keepAwake() {
        var settingUp = false
        if case .installing = phase { settingUp = true }
        UIApplication.shared.isIdleTimerDisabled = settingUp || !installing.isEmpty || selfTest?.running == true
    }
    var installLog: [String: String] = [:]
    var projects: [Project] = []
    var workspace: Workspace?
    var showNewProject = false
    var showLanguages = false
    var showSettings = false
    var showSelfTest = false        // (demo screenshots; otherwise reached through Settings)
    var showGoToLine = false
    var message: String?            // an alert
    var lxlLog: [String] = []
    var lxlLogFile: URL?             // Documents/lxl.log: the same lines, for sharing (joining 2000 lines at every redraw was slow)
    var needsRelaunch = false        // a program found no code memory: the next launch through StikDebug prepares it
    var settings = EditorSettings.load()

    static let jitProbeKey = "jitProbeRunning"
    static let pendingKey = "pendingInstalls"   // installs that stopped for a relaunch: they go on after it
    static let againKey = "relaunchSteps"       // languages whose install steps run again after the relaunch

    init(demo: Bool) {
        self.demo = demo
        let fm = FileManager.default
        resources = Bundle.main.resourceURL!
        languages = Languages(dir: resources.appendingPathComponent("languages"))
        if demo {
            let r = DemoRunner(resources: resources)
            runner = r
            linux = nil
        } else {
            let support = fm.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
            let docs = fm.urls(for: .documentDirectory, in: .userDomainMask)[0]
            let l = LinuxSystem(support: support, documents: docs, resources: resources)
            linux = l
            runner = l
        }
        let opt = runner.hostURL("/opt/polyglot")
        toolchains = Toolchains(linux: runner, languages: languages, optDir: opt,
                                libSh: resources.appendingPathComponent("languages/lib.sh"),
                                iosLibSh: resources.appendingPathComponent("guest/ios-lib.sh"))
        selfTest = SelfTestRunner(app: self)
        AppModel.current = self
    }

    static weak var current: AppModel?

    // ---- start

    func start() async {
        refreshProjects()
        if demo {
            (runner as? DemoRunner)?.seed(self)
            phase = .ready
            await refreshStatus()
            (runner as? DemoRunner)?.show(self)
            return
        }
        guard let linux else { return }
        // lxl.log next to Projects (Files app); the one from the last start is kept as lxl-previous.log
        let fm = FileManager.default
        let docs = fm.urls(for: .documentDirectory, in: .userDomainMask)[0]
        let logURL = docs.appendingPathComponent("lxl.log"), prevURL = docs.appendingPathComponent("lxl-previous.log")
        try? fm.removeItem(at: prevURL)
        try? fm.moveItem(at: logURL, to: prevURL)
        pg_set_log_file(logURL.path)
        lxlLogFile = logURL
        setenv("LXL_LOG_EXEC", "1", 1)   // every program started and every request to the debugger, into the log
        // (lxl logs every program started: hundreds a second while dpkg works. One main-thread update per line, each
        // redrawing what shows the log, kept the main thread busy and the screen stuck during installs: batched)
        pg_set_log_handler { line in
            guard let line else { return }
            lxlLogLines.add(String(cString: line))
        }
        checkJit()
        guard case .starting = phase else { return }
        // (off the main thread: from an empty plan the debugger prepares a few hundred regions, ~2-3 s)
        await Task.detached(priority: .userInitiated) { linux.prepareCodeMemory() }.value
        if linux.extracted || selfTestArgument != nil {   // (set up, or unpacked and setting up was stopped by a relaunch: it goes on)
            await setUpDebian()
        } else {
            phase = .needsDebian
        }
    }

    func appendLog(_ s: String) { appendLines([s]) }

    func appendLines(_ lines: [String]) {
        guard !lines.isEmpty else { return }
        var log = lxlLog
        log.append(contentsOf: lines)
        if log.count > 2000 { log.removeFirst(log.count - 2000) }
        lxlLog = log
        if !needsRelaunch, let linux, linux.missingCode > 0 {
            needsRelaunch = true
            linux.savePlan()   // (written now, in case Polyglot is ended rather than sent to the background)
        }
    }

    /// Polyglot goes to the background (it may be ended there): lxl's plan is written.
    func willLeave() { linux?.savePlan() }

    /// the languages a relaunch stopped installing, for the banner ("Rust and Java")
    var pendingNames: String {
        let names = pending.compactMap { languages[$0]?.name }
        return names.count < 2 ? names.joined() : names.dropLast().joined(separator: ", ") + " and " + names.last!
    }

    private var pending: [String] {
        get { UserDefaults.standard.stringArray(forKey: AppModel.pendingKey) ?? [] }
        set { UserDefaults.standard.set(newValue, forKey: AppModel.pendingKey) }
    }

    private var relaunchSteps: [String] {
        get { UserDefaults.standard.stringArray(forKey: AppModel.againKey) ?? [] }
        set { UserDefaults.standard.set(newValue, forKey: AppModel.againKey) }
    }

    /// Installs a relaunch stopped: started again once Debian is ready (also when they check out as installed: a
    /// step that found code memory missing runs again, e.g. the JDK's, which then switches from Zero to its JIT).
    private func resumePending() {
        let again = Set(relaunchSteps)
        func stopped(_ id: String) -> Bool {
            installed[id] != true || languages.withDependencies(id).contains { again.contains($0.id) }
        }
        for id in pending where languages[id] != nil && stopped(id) { install(id) }
        pending = pending.filter { installing.contains($0) }
    }

    /// Asks lxl for executable memory. The debugger's way can end the app when StikDebug's script is missing:
    /// a mark in UserDefaults says so at the next start, and then it is not tried again until asked.
    func checkJit(force: Bool = false) {
        guard let linux else { return }
        let d = UserDefaults.standard
        let crashedBefore = d.bool(forKey: AppModel.jitProbeKey)
        if force { d.set(false, forKey: AppModel.jitProbeKey) }
        let probe = force || !crashedBefore
        if probe { d.set(true, forKey: AppModel.jitProbeKey); d.synchronize() }
        let ok = linux.prepareJit(probe: probe)
        d.set(false, forKey: AppModel.jitProbeKey)
        if ok {
            if case .needsJit = phase { phase = .starting }
            return
        }
        var why = linux.jitMessage
        if crashedBefore && !force {
            why = "Polyglot ended while asking the debugger for code memory last time. Is StikDebug's script for this app set up? " + why
        }
        phase = .needsJit(why)
    }

    func setUpDebian() async {
        guard let linux else { return }
        phase = .installing("Starting", nil)
        do {
            try await linux.install { step, p in
                Task { @MainActor in self.phase = .installing(step, p) }
            }
            phase = .ready
            if !loadStatus() { await refreshStatus() }
            if selfTest.unfinished { selfTest.resume() }   // (its installs are its own steps)
            else if let ids = selfTestArgument, selfTest.state == nil { selfTest.start(ids) }
            else { resumePending() }
        } catch {
            phase = .failed(error.localizedDescription)
        }
    }

    /// -selftest rust,java (a launch argument: CI in the simulator): set up Debian and start the self-test
    var selfTestArgument: [String]? {
        let a = ProcessInfo.processInfo.arguments
        guard let i = a.firstIndex(of: SelfTestRunner.launchArgument), i + 1 < a.count else { return nil }
        return a[i + 1].split(separator: ",").map(String.init)
    }

    /// Runs the checks (and version commands) of every language, or of `ids` only (after an install: the language and
    /// what it needs). Each check may start programs (a JVM, node, rust-analyzer): on the iPad each needs code memory,
    /// so a launch does not run them but takes what the last one knew (`loadStatus`).
    func refreshStatus(_ ids: [String]? = nil) async {
        let i = await toolchains.status(ids), s = await toolchains.lspStatus(ids)
        if let ids {
            installed.merge(i) { $1 }
            lspInstalled.merge(s) { $1 }
            for id in ids { versions[id] = nil }
        } else {
            installed = i
            lspInstalled = s
            versions = [:]
        }
        for l in languages.supported where installed[l.id] == true && versions[l.id] == nil {
            let v = await toolchains.version(l.id)
            versions[l.id] = v.components(separatedBy: "\n").first ?? v
        }
        saveStatus()
    }

    /// what refreshStatus found, for the next launch, with the Debian it was found in (a new one is checked anew)
    private struct SavedStatus: Codable { var root: Date; var installed, lsp: [String: Bool]; var versions: [String: String] }
    static let statusKey = "languageStatus"

    private func saveStatus() {
        guard let root = linux?.setUpDate else { return }
        let s = SavedStatus(root: root, installed: installed, lsp: lspInstalled, versions: versions)
        UserDefaults.standard.set(try? JSONEncoder().encode(s), forKey: AppModel.statusKey)
    }

    /// at launch: the last launch's status, if it was for this Debian
    private func loadStatus() -> Bool {
        guard let root = linux?.setUpDate, let d = UserDefaults.standard.data(forKey: AppModel.statusKey),
              let s = try? JSONDecoder().decode(SavedStatus.self, from: d), s.root == root else { return false }
        installed = s.installed
        lspInstalled = s.lsp
        versions = s.versions
        return true
    }

    // ---- languages

    func install(_ id: String) {
        guard !installing.contains(id) else { return }
        Task {
            let res = await installNow(id)
            let name = languages[id]?.name ?? id
            if res.short {
                message = "\(name) needs code memory that this launch did not prepare. Close Polyglot and open it again through StikDebug: the install finishes then."
            } else if !res.ok {
                message = "Installing \(name) failed. The log is on the language's page."
            }
        }
    }

    /// Installs `id` (and what it needs) and waits for it: the Languages page and the self-test. `short`: a program of
    /// the install found no code memory; it runs again after the relaunch (apt then has nothing to do; Java, which
    /// falls back to its interpreter then, gets its JIT back). `also` gets the output too (from any thread).
    func installNow(_ id: String, timeout: TimeInterval? = nil, also: ((String) -> Void)? = nil) async -> (ok: Bool, short: Bool, timedOut: Bool) {
        installing.insert(id)
        installLog[id] = ""
        if !pending.contains(id) { pending.append(id) }
        // apt prints a lot: the page showing the log is updated a few times a second, not for every piece
        let batch = OutputBatch { text in
            var log = (self.installLog[id] ?? "") + text
            if log.utf8.count > 400_000 { log = String(log.suffix(300_000)) }   // (utf8.count: no walk over the text)
            self.installLog[id] = log
        }
        let missingBefore = linux?.missingCode ?? 0
        let again = Set(relaunchSteps)
        let res = await toolchains.install(id, again: again, timeout: timeout) { text in batch.add(text); also?(text) }
        relaunchSteps = relaunchSteps.filter { !res.done.contains($0) } + res.relaunch.filter { !relaunchSteps.contains($0) }
        batch.flushNow()
        installing.remove(id)
        await refreshStatus(languages.withDependencies(id).map(\.id))
        let short = (linux?.missingCode ?? 0) > missingBefore
        if !short { pending.removeAll { $0 == id } }
        workspace?.toolchainInstalled()
        return (res.ok, short, res.timedOut)
    }

    func uninstall(_ id: String) {
        installing.insert(id)
        let batch = OutputBatch { text in self.installLog[id, default: ""] += text }
        Task {
            _ = await toolchains.uninstall(id) { text in batch.add(text) }
            batch.flushNow()
            installing.remove(id)
            versions[id] = nil
            await refreshStatus()
        }
    }

    // ---- projects

    var projectsDir: URL { runner.projectsDir }

    func refreshProjects() {
        let fm = FileManager.default
        let dirs = (try? fm.contentsOfDirectory(at: projectsDir, includingPropertiesForKeys: [.isDirectoryKey, .contentModificationDateKey])) ?? []
        projects = dirs.filter { (try? $0.resourceValues(forKeys: [.isDirectoryKey]).isDirectory) == true && !$0.lastPathComponent.hasPrefix(".") }
            .compactMap { Projects.open($0, languages: languages) }
            .sorted { $0.name.localizedStandardCompare($1.name) == .orderedAscending }
    }

    func create(name: String, language: Language, template: Template) throws {
        let p = try Projects.create(in: projectsDir, name: name, language: language, template: template)
        refreshProjects()
        open(p)
        if installed[language.id] != true && language.spec.isSupported { install(language.id) }
    }

    func open(_ p: Project) {
        if workspace?.project == p { return }
        workspace?.close()
        workspace = Workspace(app: self, project: p)
    }

    func delete(_ p: Project) {
        if workspace?.project == p { workspace?.close(); workspace = nil }
        try? FileManager.default.removeItem(at: p.dir)
        refreshProjects()
    }

    func rename(_ p: Project, to name: String) {
        guard Projects.validName(name) else { message = ProjectError.badName.localizedDescription; return }
        let dst = projectsDir.appendingPathComponent(name)
        guard !FileManager.default.fileExists(atPath: dst.path) else { message = ProjectError.exists(name).localizedDescription; return }
        let wasOpen = workspace?.project == p
        if wasOpen { workspace?.close(); workspace = nil }
        do { try FileManager.default.moveItem(at: p.dir, to: dst) } catch { message = error.localizedDescription }
        refreshProjects()
        if wasOpen, let np = projects.first(where: { $0.name == name }) { open(np) }
    }

    func clone(url: String) async -> Bool {
        let name = Git.nameFor(url)
        let r = await Git(runner).clone(into: projectsDir, url: url, name: name)
        refreshProjects()
        if r.ok, let p = projects.first(where: { $0.name == name }) { open(p); return true }
        message = "Clone failed:\n" + r.output.suffix(1500)
        return false
    }

    func language(of p: Project) -> Language? { languages[p.config.language] }
}

/// Editor preferences (UserDefaults).
struct EditorSettings: Codable, Equatable {
    var fontSize: Double = 15
    var wrapLines = false
    var showInvisibles = false
    var tabWidth = 4
    var autosave = true
    var completions = true

    static func load() -> EditorSettings {
        guard let d = UserDefaults.standard.data(forKey: "editorSettings"), let s = try? JSONDecoder().decode(EditorSettings.self, from: d) else { return EditorSettings() }
        return s
    }
    func save() { UserDefaults.standard.set(try? JSONEncoder().encode(self), forKey: "editorSettings") }
}

/// Output from a background thread, handed to the main thread in pieces at most ~3 times a second.
/// lxl's log lines (from its threads), handed to the main thread a few times a second
let lxlLogLines = LineBatch { lines in AppModel.current?.appendLines(lines) }

/// Lines from any thread, delivered on the main thread at most ~4 times a second (the newest 4000 if they pile up)
final class LineBatch: @unchecked Sendable {
    private let lock = NSLock()
    private var pending: [String] = []
    private var scheduled = false
    private let deliver: @MainActor ([String]) -> Void

    init(_ deliver: @escaping @MainActor ([String]) -> Void) { self.deliver = deliver }

    func add(_ line: String) {
        lock.lock()
        pending.append(line)
        if pending.count > 8000 { pending.removeFirst(pending.count - 4000) }
        let schedule = !scheduled
        scheduled = true
        lock.unlock()
        if schedule { DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { MainActor.assumeIsolated { self.flushNow() } } }
    }

    @MainActor func flushNow() {
        lock.lock()
        let lines = pending
        pending = []
        scheduled = false
        lock.unlock()
        deliver(lines)
    }
}

final class OutputBatch: @unchecked Sendable {
    private let lock = NSLock()
    private var pending = ""
    private var scheduled = false
    private let deliver: @MainActor (String) -> Void

    init(_ deliver: @escaping @MainActor (String) -> Void) { self.deliver = deliver }

    func add(_ text: String) {
        lock.lock()
        pending += text
        let schedule = !scheduled
        scheduled = true
        lock.unlock()
        if schedule { DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) { MainActor.assumeIsolated { self.flushNow() } } }
    }

    @MainActor func flushNow() {
        lock.lock()
        let text = pending
        pending = ""
        scheduled = false
        lock.unlock()
        if !text.isEmpty { deliver(text) }
    }
}
