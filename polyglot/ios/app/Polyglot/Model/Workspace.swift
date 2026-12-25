import Foundation
import Observation
import UIKit

/// A file or folder of the open project (the sidebar's tree).
struct FileNode: Identifiable, Hashable {
    var path: String          // relative to the project
    var name: String
    var children: [FileNode]?  // nil: a file
    var id: String { path }
}

/// An open file.
@MainActor @Observable
final class Document: Identifiable {
    let path: String           // relative to the project
    let url: URL
    var text: String
    var saved: String
    var version = 1
    var lspOpen = false
    var language: Language?
    var diagnostics: [Problem] = []
    /// Where to put the cursor when the editor shows the document next (line, column; 1-based).
    var reveal: (Int, Int)?
    var id: String { path }
    var name: String { (path as NSString).lastPathComponent }
    var dirty: Bool { text != saved }

    init(path: String, url: URL, text: String, language: Language?) {
        self.path = path; self.url = url; self.text = text; saved = text; self.language = language
    }
}

/// A terminal in the bottom panel: the interactive shell, or a run of an action.
@MainActor @Observable
final class TerminalSession: Identifiable {
    let id = UUID()
    var title: String
    let action: Action?
    var running = true
    var exitCode: Int32?
    var started = Date()
    /// What the program wrote, without escape sequences (problems are parsed from it after a run).
    var transcript = ""
    @ObservationIgnored var process: TerminalProcess?
    /// The terminal's view (kept with the session: its screen and scrollback live in it).
    @ObservationIgnored lazy var host = TerminalHost(session: self)

    init(title: String, action: Action?) { self.title = title; self.action = action }

    func feed(_ bytes: [UInt8]) {
        host.feed(bytes)
        if action != nil {
            transcript += String(decoding: bytes, as: UTF8.self)
            if transcript.count > 1_000_000 { transcript = String(transcript.suffix(800_000)) }
        }
    }
}

enum PanelTab: Hashable { case terminal(UUID), problems }

@MainActor @Observable
final class Workspace {
    let project: Project
    unowned let app: AppModel
    var language: Language?
    var tree: [FileNode] = []
    var documents: [Document] = []
    var current: Document?
    var terminals: [TerminalSession] = []
    var panel: PanelTab = .problems
    var panelOpen = true
    var buildProblems: [Problem] = []
    var lspState = ""           // "", "starting", "ready", or a message
    var lspProgress = ""
    var showGit = false
    var showPackages = false
    @ObservationIgnored var lsp: LspClient?
    @ObservationIgnored var lspProcess: LinuxProcess?
    @ObservationIgnored var editor: EditorController?
    @ObservationIgnored private var changeTasks: [String: Task<Void, Never>] = [:]
    @ObservationIgnored private var saveTask: Task<Void, Never>?

    var runner: LinuxRunner { app.runner }
    var guestDir: String { runner.guestPath(project.dir) ?? "\(Paths.guestProjects)/\(project.name)" }
    func guestPath(_ rel: String) -> String { guestDir + "/" + rel }

    init(app: AppModel, project: Project) {
        self.app = app
        self.project = project
        language = app.language(of: project)
        refreshTree()
        let first = project.config.open ?? language?.spec.templateList.first(where: { $0.id == project.config.template })?.open
        if let first, FileManager.default.fileExists(atPath: project.dir.appendingPathComponent(first).path) { open(first) }
        else if let f = Projects.files(under: project.dir, skip: Projects.skipDirs).first(where: { app.languages.forFile($0) != nil }) { open(f) }
        newTerminal()
        startLsp()
    }

    @ObservationIgnored private var closed = false

    func close() {
        closed = true
        saveAll()
        for t in terminals { t.process?.kill() }
        stopLsp()
    }

    // ---- files

    func refreshTree() {
        let files = Projects.files(under: project.dir, skip: Projects.skipDirs).filter { $0 != Projects.configName }
        tree = Workspace.buildTree(files, dirs: Workspace.dirs(under: project.dir))
    }

    static func dirs(under dir: URL) -> [String] {
        var out: [String] = []
        guard let e = FileManager.default.enumerator(at: dir, includingPropertiesForKeys: [.isDirectoryKey]) else { return out }
        let base = dir.standardizedFileURL.path
        for case let u as URL in e {
            let name = u.lastPathComponent
            guard (try? u.resourceValues(forKeys: [.isDirectoryKey]).isDirectory) == true else { continue }
            if Projects.skipDirs.contains(name) || name.hasPrefix(".") { e.skipDescendants(); continue }
            out.append(String(u.standardizedFileURL.path.dropFirst(base.count + 1)))
        }
        return out
    }

    static func buildTree(_ files: [String], dirs: [String]) -> [FileNode] {
        final class Box { var dirs: [String: Box] = [:]; var files: [String] = [] }
        let root = Box()
        func box(_ comps: [Substring]) -> Box {
            var b = root
            for c in comps { let k = String(c); if b.dirs[k] == nil { b.dirs[k] = Box() }; b = b.dirs[k]! }
            return b
        }
        for d in dirs { _ = box(d.split(separator: "/")) }
        for f in files {
            let comps = f.split(separator: "/")
            box(Array(comps.dropLast())).files.append(String(comps.last ?? ""))
        }
        func nodes(_ b: Box, _ prefix: String) -> [FileNode] {
            let ds = b.dirs.keys.sorted { $0.localizedStandardCompare($1) == .orderedAscending }.map { k in
                FileNode(path: prefix + k, name: k, children: nodes(b.dirs[k]!, prefix + k + "/"))
            }
            let fs = b.files.sorted { $0.localizedStandardCompare($1) == .orderedAscending }.map { FileNode(path: prefix + $0, name: $0, children: nil) }
            return ds + fs
        }
        return nodes(root, "")
    }

    func open(_ path: String, line: Int? = nil, column: Int = 1) {
        if let d = documents.first(where: { $0.path == path }) {
            current = d
            if let line { d.reveal = (line, column) }
            return
        }
        let url = project.dir.appendingPathComponent(path)
        guard let data = try? Data(contentsOf: url) else { app.message = "Cannot read \(path)"; return }
        guard Projects.isText(data) else { app.message = "\(path) is not a text file"; return }
        let d = Document(path: path, url: url, text: String(decoding: data, as: UTF8.self), language: app.languages.forFile((path as NSString).lastPathComponent))
        if let line { d.reveal = (line, column) }
        documents.append(d)
        current = d
        lspOpen(d)
    }

    func closeDocument(_ d: Document) {
        save(d)
        if d.lspOpen { lsp?.didClose(guestPath(d.path)) }
        documents.removeAll { $0 === d }
        if current === d { current = documents.last }
    }

    func edited(_ d: Document, text: String) {
        guard text != d.text else { return }
        d.text = text
        d.version += 1
        if d.lspOpen, let lsp {
            changeTasks[d.path]?.cancel()
            let path = guestPath(d.path), version = d.version
            changeTasks[d.path] = Task {
                try? await Task.sleep(nanoseconds: 250_000_000)
                guard !Task.isCancelled else { return }
                lsp.didChange(path, text: text, version: version)
            }
        }
        if app.settings.autosave {
            saveTask?.cancel()
            saveTask = Task {
                try? await Task.sleep(nanoseconds: 1_000_000_000)
                guard !Task.isCancelled else { return }
                self.saveAll()
            }
        }
        // a build's problems in this file are stale once it changes
        buildProblems.removeAll { resolve($0.file) == d.path }
    }

    func save(_ d: Document) {
        guard d.dirty else { return }
        do {
            try d.text.write(to: d.url, atomically: true, encoding: .utf8)
            d.saved = d.text
            lsp?.didSave(guestPath(d.path), text: d.text)
        } catch { app.message = "Saving \(d.path) failed: \(error.localizedDescription)" }
    }

    func saveCurrent() { if let current { save(current) } }
    func saveAll() { documents.forEach(save) }

    func createFile(_ rel: String, folder: Bool = false) {
        let clean = rel.trimmingCharacters(in: CharacterSet(charactersIn: "/ "))
        guard !clean.isEmpty, !clean.contains("..") else { return }
        let url = project.dir.appendingPathComponent(clean)
        let fm = FileManager.default
        guard !fm.fileExists(atPath: url.path) else { app.message = "\(clean) already exists"; return }
        do {
            if folder { try fm.createDirectory(at: url, withIntermediateDirectories: true) }
            else {
                try fm.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
                try Data().write(to: url)
            }
        } catch { app.message = error.localizedDescription; return }
        refreshTree()
        if !folder { open(clean) }
    }

    func rename(_ path: String, to newName: String) {
        let src = project.dir.appendingPathComponent(path)
        let dst = src.deletingLastPathComponent().appendingPathComponent(newName)
        do { try FileManager.default.moveItem(at: src, to: dst) } catch { app.message = error.localizedDescription; return }
        for d in documents where d.path == path || d.path.hasPrefix(path + "/") { closeDocument(d) }
        refreshTree()
    }

    func delete(_ path: String) {
        for d in documents where d.path == path || d.path.hasPrefix(path + "/") {
            d.saved = d.text   // (nothing to save)
            closeDocument(d)
        }
        try? FileManager.default.removeItem(at: project.dir.appendingPathComponent(path))
        refreshTree()
    }

    /// A problem's file (as a compiler wrote it) as a path in the project, if it is one.
    func resolve(_ file: String) -> String? {
        var f = file
        if f.hasPrefix("file://") { f = String(f.dropFirst(7)) }
        if f.hasPrefix(guestDir + "/") { return String(f.dropFirst(guestDir.count + 1)) }
        if f.hasPrefix("/") { return nil }
        if f.hasPrefix("./") { f = String(f.dropFirst(2)) }
        return FileManager.default.fileExists(atPath: project.dir.appendingPathComponent(f).path) ? f : nil
    }

    var problems: [Problem] {
        var all = buildProblems
        for d in documents { all += d.diagnostics }
        var seen = Set<String>()
        return all.filter { seen.insert($0.id).inserted }.sorted { a, b in
            if a.severity != b.severity { return a.severity > b.severity }
            if a.file != b.file { return a.file < b.file }
            return a.line < b.line
        }
    }

    func show(_ p: Problem) {
        if let path = resolve(p.file) { open(path, line: p.line, column: max(1, p.column)) }
    }

    // ---- running

    var languageInstalled: Bool { language.map { app.installed[$0.id] == true } ?? true }

    func toolchainInstalled() {
        if lsp == nil { startLsp() }
    }

    func available(_ a: Action) -> Bool {
        Projects.command(project, language, a, file: current.map { guestPath($0.path) }) != nil
    }

    func run(_ action: Action) {
        saveAll()
        if let l = language, !l.spec.isSupported {
            app.message = "\(l.name) does not run on iPad: \(l.spec.unsupported ?? "")"
            return
        }
        if let l = language, app.installed[l.id] != true {
            app.message = "\(l.name) is not installed yet." + (app.installing.contains(l.id) ? " It is being installed." : " Install it on the Languages page.")
            if !app.installing.contains(l.id) { app.install(l.id) }
            return
        }
        let file = current.map { guestPath($0.path) }
        guard let cmd = Projects.command(project, language, action, file: file) else {
            app.message = "This project has no \(action.rawValue.lowercased()) command."
            return
        }
        // one run of an action at a time: the previous one ends
        for t in terminals where t.action != nil && t.running { t.process?.kill() }
        terminals.removeAll { $0.action != nil && !$0.running }
        let s = TerminalSession(title: action.rawValue, action: action)
        terminals.append(s)
        panel = .terminal(s.id)
        panelOpen = true
        buildProblems = []
        let env = Projects.actionEnv(project, guestDir: guestDir, file: file)
        let script = Projects.script(cmd)
        start(s, argv: ["/bin/bash", "-l", "-c", script], env: env)
    }

    func stop() {
        for t in terminals where t.action != nil && t.running { t.process?.interrupt(); let p = t.process; DispatchQueue.main.asyncAfter(deadline: .now() + 2) { if p?.running == true { p?.kill() } } }
    }

    var running: Bool { terminals.contains { $0.action != nil && $0.running } }

    func newTerminal() {
        let n = terminals.filter { $0.action == nil }.count
        let s = TerminalSession(title: n == 0 ? "Terminal" : "Terminal \(n + 1)", action: nil)
        terminals.append(s)
        panel = .terminal(s.id)
        start(s, argv: nil, env: ["PROJECT": guestDir, "NAME": project.name])
    }

    func closeTerminal(_ s: TerminalSession) {
        s.process?.kill()
        terminals.removeAll { $0.id == s.id }
        if case .terminal(let id) = panel, id == s.id { panel = terminals.last.map { .terminal($0.id) } ?? .problems }
    }

    private func start(_ s: TerminalSession, argv: [String]?, env: [String: String]) {
        if let demo = runner as? DemoRunner { demo.terminal(s, workspace: self); return }
        guard let linux = runner as? LinuxSystem else { return }
        // Starting a program can wait for the debugger to prepare code memory (the whole app stops while it does):
        // never on the main thread.
        let dir = guestDir
        DispatchQueue.global(qos: .userInitiated).async {
            let proc = argv.map { linux.terminal($0, cwd: dir, env: env, rows: 24, cols: 100) } ?? linux.terminal(cwd: dir, env: env, rows: 24, cols: 100)
            DispatchQueue.main.async { MainActor.assumeIsolated { self.started(s, proc) } }
        }
    }

    private func started(_ s: TerminalSession, _ proc: TerminalProcess?) {
        if closed || !terminals.contains(where: { $0.id == s.id }) { proc?.kill(); return }
        guard let proc else {
            s.running = false
            s.feed(Array("The terminal did not start (see Settings → lxl log).\r\n".utf8))
            return
        }
        s.process = proc
        proc.onOutput = { data in
            let bytes = [UInt8](data)
            Task { @MainActor in s.feed(bytes) }
        }
        proc.onExit = { code in
            Task { @MainActor in self.ended(s, code: code) }
        }
        proc.start()
    }

    private func ended(_ s: TerminalSession, code: Int32) {
        s.running = false
        s.exitCode = code
        guard let action = s.action else {
            s.feed(Array("\r\n[shell ended: \(code)]\r\n".utf8))
            return
        }
        let secs = Date().timeIntervalSince(s.started)
        s.feed(Array(String(format: "\r\n\u{1b}[2m[%@ %@ in %.1f s]\u{1b}[0m\r\n", action.rawValue.lowercased(), code == 0 ? "done" : "ended with \(code)", secs).utf8))
        let parsed = Problems.parse(Problems.stripAnsi(s.transcript), parsers: language?.spec.errorParsers ?? ["gcc"])
        buildProblems = parsed.map { p in var q = p; if let r = resolve(p.file) { q.file = r }; return q }
        if !buildProblems.isEmpty && code != 0 { panel = .problems }
        refreshTree()
    }

    // ---- language server

    func startLsp() {
        guard lsp == nil, !lspStarting, let l = language, let spec = l.spec.lsp, l.spec.isSupported else { return }
        guard app.lspInstalled[l.id] == true else { lspState = ""; return }
        guard let linux = runner as? LinuxSystem else { return }
        lspState = "starting"
        let env = ["PROJECT": guestDir, "NAME": project.name], dir = guestDir, command = spec.command
        lspStarting = true
        DispatchQueue.global(qos: .utility).async {   // (not on the main thread: see start)
            let proc = linux.process(command, cwd: dir, env: env, onError: { line in
                Task { @MainActor in AppModel.current?.appendLog("lsp: " + line) }
            })
            DispatchQueue.main.async { MainActor.assumeIsolated { self.lspStarted(proc, spec: spec) } }
        }
    }

    @ObservationIgnored private var lspStarting = false

    private func lspStarted(_ proc: LinuxProcess?, spec: LspSpec) {
        lspStarting = false
        if closed || lsp != nil { proc?.stop(); return }
        guard let proc else { lspState = "did not start"; return }
        lspProcess = proc
        let client = LspClient(input: proc.stdout, output: proc.stdin, settings: spec.settings) { line in
            Task { @MainActor in AppModel.current?.appendLog("lsp: " + line) }
        }
        client.onDiagnostics = { [weak self] path, problems in
            Task { @MainActor in self?.diagnostics(path, problems) }
        }
        client.onMessage = { [weak self] m in Task { @MainActor in self?.lspProgress = m } }
        client.onClose = { [weak self] in Task { @MainActor in self?.lspClosed() } }
        lsp = client
        Task {
            do {
                try await client.initialize(rootPath: guestDir, options: spec.initializationOptions)
                lspState = "ready"
                for d in documents { lspOpen(d) }
            } catch {
                lspState = error.localizedDescription
            }
        }
    }

    func stopLsp() {
        let c = lsp, p = lspProcess
        lsp = nil
        lspProcess = nil
        Task { await c?.shutdown(); p?.stop() }
    }

    private func lspClosed() {
        if lspState == "ready" { lspState = "stopped" }
        lsp = nil
        lspProcess = nil
        for d in documents { d.lspOpen = false }
    }

    private func lspOpen(_ d: Document) {
        guard let lsp, lspState == "ready", !d.lspOpen, let spec = language?.spec.lsp, d.language?.id == language?.id || d.language == nil else { return }
        d.lspOpen = true
        lsp.didOpen(guestPath(d.path), languageId: spec.languageId, text: d.text, version: d.version)
    }

    private func diagnostics(_ path: String, _ problems: [Problem]) {
        guard let rel = resolve(path), let d = documents.first(where: { $0.path == rel }) else { return }
        d.diagnostics = problems.map { var p = $0; p.file = rel; return p }
    }
}
