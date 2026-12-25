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

    var phase: Phase = .starting
    let demo: Bool
    let linux: LinuxSystem?
    let runner: LinuxRunner
    let languages: Languages
    let toolchains: Toolchains
    let resources: URL

    var installed: [String: Bool] = [:]
    var lspInstalled: [String: Bool] = [:]
    var versions: [String: String] = [:]
    var installing: Set<String> = []
    var installLog: [String: String] = [:]
    var projects: [Project] = []
    var workspace: Workspace?
    var showNewProject = false
    var showLanguages = false
    var showSettings = false
    var showGoToLine = false
    var message: String?            // an alert
    var lxlLog: [String] = []
    var settings = EditorSettings.load()

    static let jitProbeKey = "jitProbeRunning"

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
        setenv("LXL_LOG_EXEC", "1", 1)   // every program started and every request to the debugger, into the log
        pg_set_log_handler { line in
            guard let line else { return }
            let s = String(cString: line)
            Task { @MainActor in AppModel.current?.appendLog(s) }
        }
        checkJit()
        guard case .starting = phase else { return }
        if linux.extracted && linux.setUp {
            await setUpDebian()
        } else {
            phase = .needsDebian
        }
    }

    func appendLog(_ s: String) {
        lxlLog.append(s)
        if lxlLog.count > 2000 { lxlLog.removeFirst(lxlLog.count - 2000) }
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
            await refreshStatus()
        } catch {
            phase = .failed(error.localizedDescription)
        }
    }

    func refreshStatus() async {
        installed = await toolchains.status()
        lspInstalled = await toolchains.lspStatus()
        for l in languages.supported where installed[l.id] == true && versions[l.id] == nil {
            let v = await toolchains.version(l.id)
            versions[l.id] = v.components(separatedBy: "\n").first ?? v
        }
    }

    // ---- languages

    func install(_ id: String) {
        guard !installing.contains(id) else { return }
        installing.insert(id)
        installLog[id] = ""
        // apt prints a lot: the page showing the log is updated a few times a second, not for every piece
        let batch = OutputBatch { text in
            var log = (self.installLog[id] ?? "") + text
            if log.count > 400_000 { log = String(log.suffix(300_000)) }
            self.installLog[id] = log
        }
        Task {
            let ok = await toolchains.install(id) { text in batch.add(text) }
            batch.flushNow()
            installing.remove(id)
            versions[id] = nil
            await refreshStatus()
            if !ok { message = "Installing \(languages[id]?.name ?? id) failed. The log is on the language's page." }
            workspace?.toolchainInstalled()
        }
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
