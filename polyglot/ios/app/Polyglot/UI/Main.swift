import SwiftUI

struct MainView: View {
    @Environment(AppModel.self) private var app
    @State private var columns = NavigationSplitViewVisibility.all

    var body: some View {
        @Bindable var app = app
        NavigationSplitView(columnVisibility: $columns) {
            SidebarView()
                .navigationSplitViewColumnWidth(min: 220, ideal: 270, max: 380)
        } detail: {
            if let w = app.workspace {
                WorkspaceView(workspace: w).id(w.project.id)
            } else {
                WelcomeView()
            }
        }
        .sheet(isPresented: $app.showNewProject) { NewProjectSheet() }
        .sheet(isPresented: $app.showLanguages) { LanguagesSheet() }
        .sheet(isPresented: $app.showSettings) { SettingsSheet() }
        .sheet(isPresented: $app.showSelfTest) { NavigationStack { SelfTestView() } }
        .overlay(alignment: .top) { if app.needsRelaunch { RelaunchBanner().padding(.top, 8) } }
    }
}

/// A program needed code memory this launch did not prepare: the next launch through StikDebug does.
struct RelaunchBanner: View {
    @Environment(AppModel.self) private var app
    @State private var hidden = false

    var body: some View {
        if !hidden {
            HStack(alignment: .top, spacing: 12) {
                Image(systemName: "arrow.clockwise.circle.fill").font(.title2).foregroundStyle(.orange)
                VStack(alignment: .leading, spacing: 4) {
                    Text("Relaunch Polyglot through StikDebug").font(.headline)
                    Text(RelaunchBanner.why + (app.pendingNames.isEmpty ? "" : " \(app.pendingNames) goes on installing then.")
                         + (app.selfTest?.unfinished == true ? " The self-test goes on then." : ""))
                        .font(.callout).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                }
                Button { hidden = true } label: { Image(systemName: "xmark") }.buttonStyle(.glass).accessibilityLabel("Hide")
            }
            .padding(16)
            .frame(maxWidth: 620)
            .glassEffect(.regular, in: .rect(cornerRadius: 22))
            .padding(.horizontal)
        }
    }

    static let why = "A program needed code memory that was not prepared at this launch. iOS lets Polyglot get code memory only "
        + "while StikDebug is attached, so Polyglot asks for all of it right at launch and then lets StikDebug go. "
        + "Close Polyglot (swipe it away) and open it again through StikDebug: the next launch prepares it."
}

struct WelcomeView: View {
    @Environment(AppModel.self) private var app
    var body: some View {
        VStack(spacing: 18) {
            Image(systemName: "square.stack.3d.up.fill").font(.system(size: 48)).foregroundStyle(.tint)
            Text("No project open").font(.title2.bold())
            Text("Pick one in the sidebar, or start a new one.").foregroundStyle(.secondary)
            GlassEffectContainer {
                HStack(spacing: 12) {
                    Button { app.showNewProject = true } label: { Label("New Project", systemImage: "plus") }.buttonStyle(.glassProminent)
                    Button { app.showLanguages = true } label: { Label("Languages", systemImage: "square.grid.2x2") }.buttonStyle(.glass)
                }
            }
            .controlSize(.large)
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }
}

// ---- sidebar

struct SidebarView: View {
    @Environment(AppModel.self) private var app
    @State private var renaming: Project?
    @State private var newName = ""
    @State private var cloneShown = false
    @State private var cloneURL = ""
    @State private var cloning = false

    var body: some View {
        List {
            Section("Projects") {
                ForEach(app.projects) { p in
                    ProjectRow(project: p, open: app.workspace?.project == p)
                        .contentShape(.rect)
                        .onTapGesture { app.open(p) }
                        .hoverEffect(.highlight)
                        .contextMenu {
                            Button { app.open(p) } label: { Label("Open", systemImage: "arrow.right.circle") }
                            Button { newName = p.name; renaming = p } label: { Label("Rename…", systemImage: "pencil") }
                            Divider()
                            Button(role: .destructive) { app.delete(p) } label: { Label("Delete", systemImage: "trash") }
                        }
                }
                if app.projects.isEmpty {
                    Text("No projects yet").foregroundStyle(.secondary)
                }
            }
            if let w = app.workspace {
                Section {
                    FileTree(workspace: w, nodes: w.tree)
                } header: {
                    HStack {
                        Text(w.project.name)
                        Spacer()
                        Menu {
                            Button { FileNamePrompt.shared.ask("New File", placeholder: "src/name.ext") { w.createFile($0) } } label: { Label("New File…", systemImage: "doc.badge.plus") }
                            Button { FileNamePrompt.shared.ask("New Folder", placeholder: "folder") { w.createFile($0, folder: true) } } label: { Label("New Folder…", systemImage: "folder.badge.plus") }
                            Button { w.refreshTree() } label: { Label("Refresh", systemImage: "arrow.clockwise") }
                        } label: { Image(systemName: "plus.circle") }
                    }
                }
            }
        }
        .listStyle(.sidebar)
        .navigationTitle("Polyglot")
        .toolbar {
            ToolbarItemGroup(placement: .topBarTrailing) {
                Menu {
                    Button { app.showNewProject = true } label: { Label("New Project…", systemImage: "plus") }
                    Button { cloneShown = true } label: { Label("Clone Git Repository…", systemImage: "arrow.down.circle") }
                } label: { Image(systemName: "plus") }
                Button { app.showLanguages = true } label: { Image(systemName: "square.grid.2x2") }.help("Languages")
                Button { app.showSettings = true } label: { Image(systemName: "gearshape") }.help("Settings")
            }
        }
        .refreshable { app.refreshProjects(); app.workspace?.refreshTree() }
        .alert("Rename Project", isPresented: Binding(get: { renaming != nil }, set: { if !$0 { renaming = nil } })) {
            TextField("Name", text: $newName).textInputAutocapitalization(.never).autocorrectionDisabled()
            Button("Rename") { if let p = renaming { app.rename(p, to: newName) }; renaming = nil }
            Button("Cancel", role: .cancel) { renaming = nil }
        }
        .alert("Clone Repository", isPresented: $cloneShown) {
            TextField("https://github.com/owner/repo.git", text: $cloneURL).textInputAutocapitalization(.never).autocorrectionDisabled().keyboardType(.URL)
            Button("Clone") { let u = cloneURL; Task { cloning = true; _ = await app.clone(url: u); cloning = false } }
            Button("Cancel", role: .cancel) {}
        } message: { Text("Private repositories: sign in on the project's Git page first.") }
        .overlay { if cloning { ProgressView("Cloning…").padding().glassEffect(.regular, in: .rect(cornerRadius: 16)) } }
        .modifier(FileNamePrompt.Host())
    }
}

struct ProjectRow: View {
    @Environment(AppModel.self) private var app
    let project: Project
    let open: Bool
    var body: some View {
        HStack(spacing: 10) {
            LanguageIcon(language: app.language(of: project), size: 22)
            VStack(alignment: .leading, spacing: 1) {
                Text(project.name).fontWeight(open ? .semibold : .regular)
                Text(app.language(of: project)?.name ?? project.config.language).font(.caption).foregroundStyle(.secondary)
            }
        }
        .padding(.vertical, 2)
    }
}

struct FileTree: View {
    let workspace: Workspace
    let nodes: [FileNode]
    var body: some View {
        ForEach(nodes) { n in
            if let children = n.children {
                DisclosureGroup {
                    FileTree(workspace: workspace, nodes: children)
                } label: {
                    Label(n.name, systemImage: "folder").contextMenu { FileMenu(workspace: workspace, node: n) }
                }
            } else {
                Label { Text(n.name).lineLimit(1) } icon: { Image(systemName: FileTree.icon(n.name)).foregroundStyle(.secondary) }
                    .padding(.vertical, 1)
                    .listRowBackground(workspace.current?.path == n.path ? Color.accentColor.opacity(0.18) : nil)
                    .contentShape(.rect)
                    .onTapGesture { workspace.open(n.path) }
                    .hoverEffect(.highlight)
                    .contextMenu { FileMenu(workspace: workspace, node: n) }
                    .draggable(n.path)
            }
        }
    }

    static func icon(_ name: String) -> String {
        switch (name as NSString).pathExtension.lowercased() {
        case "md", "txt": "doc.text"
        case "json", "toml", "yml", "yaml", "lock", "cfg", "ini": "gearshape"
        case "png", "jpg", "jpeg", "gif", "svg": "photo"
        case "sh", "bash": "terminal"
        default: name == "Makefile" || name == "CMakeLists.txt" ? "hammer" : "chevron.left.forwardslash.chevron.right"
        }
    }
}

struct FileMenu: View {
    let workspace: Workspace
    let node: FileNode
    var body: some View {
        let dir = node.children != nil ? node.path + "/" : (node.path as NSString).deletingLastPathComponent.appending(node.path.contains("/") ? "/" : "")
        Button { FileNamePrompt.shared.ask("New File", placeholder: "name.ext", prefix: dir) { workspace.createFile($0) } } label: { Label("New File…", systemImage: "doc.badge.plus") }
        Button { FileNamePrompt.shared.ask("New Folder", placeholder: "folder", prefix: dir) { workspace.createFile($0, folder: true) } } label: { Label("New Folder…", systemImage: "folder.badge.plus") }
        Button { FileNamePrompt.shared.ask("Rename", placeholder: node.name, initial: node.name) { workspace.rename(node.path, to: $0) } } label: { Label("Rename…", systemImage: "pencil") }
        Button { UIPasteboard.general.string = workspace.guestPath(node.path) } label: { Label("Copy Path", systemImage: "doc.on.doc") }
        Divider()
        Button(role: .destructive) { workspace.delete(node.path) } label: { Label("Delete", systemImage: "trash") }
    }
}

/// One text prompt for file names, shown from anywhere in the sidebar (alerts cannot live inside list rows).
@MainActor @Observable
final class FileNamePrompt {
    static let shared = FileNamePrompt()
    var title = ""
    var placeholder = ""
    var text = ""
    var shown = false
    var prefix = ""
    @ObservationIgnored var done: (String) -> Void = { _ in }

    func ask(_ title: String, placeholder: String, prefix: String = "", initial: String = "", done: @escaping (String) -> Void) {
        self.title = title; self.placeholder = placeholder; self.prefix = prefix; text = initial; self.done = done; shown = true
    }

    struct Host: ViewModifier {
        @State private var p = FileNamePrompt.shared
        func body(content: Content) -> some View {
            content.alert(p.title, isPresented: $p.shown) {
                TextField(p.placeholder, text: $p.text).textInputAutocapitalization(.never).autocorrectionDisabled()
                Button("OK") { let t = p.text.trimmingCharacters(in: .whitespaces); if !t.isEmpty { p.done(p.prefix + t) } }
                Button("Cancel", role: .cancel) {}
            } message: { if !p.prefix.isEmpty { Text("in \(p.prefix)") } }
        }
    }
}

struct LanguageIcon: View {
    @Environment(\.colorScheme) private var scheme
    let language: Language?
    var size: CGFloat = 28
    var body: some View {
        if let l = language, let url = l.logo(dark: scheme == .dark), let img = UIImage(contentsOfFile: url.path) {
            Image(uiImage: img).resizable().scaledToFit().frame(width: size, height: size)
        } else {
            Text(language?.spec.badge ?? "?")
                .font(.system(size: size * 0.42, weight: .bold, design: .rounded))
                .foregroundStyle(.white)
                .frame(width: size, height: size)
                .background(Color(hex: language?.spec.color) ?? .gray, in: .rect(cornerRadius: size * 0.25))
        }
    }
}

extension Color {
    init?(hex: String?) {
        guard var h = hex?.trimmingCharacters(in: .whitespaces) else { return nil }
        if h.hasPrefix("#") { h.removeFirst() }
        guard h.count == 6, let v = UInt32(h, radix: 16) else { return nil }
        self.init(red: Double((v >> 16) & 0xFF) / 255, green: Double((v >> 8) & 0xFF) / 255, blue: Double(v & 0xFF) / 255)
    }
}

// ---- workspace

struct WorkspaceView: View {
    @Environment(AppModel.self) private var app
    @Bindable var workspace: Workspace
    @State private var editor = EditorController()
    @State private var panelHeight: CGFloat = 280
    @State private var lineText = ""

    var body: some View {
        @Bindable var app = app
        VStack(spacing: 0) {
            if !workspace.documents.isEmpty { DocumentTabs(workspace: workspace) }
            ZStack {
                if workspace.current != nil {
                    EditorView(workspace: workspace, controller: editor)
                } else {
                    ContentUnavailableView("No file open", systemImage: "doc.text", description: Text("Choose a file in the sidebar."))
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            if workspace.panelOpen {
                PanelResizer(height: $panelHeight)
                BottomPanel(workspace: workspace).frame(height: panelHeight)
            }
            StatusBar(workspace: workspace, editor: editor)
        }
        .navigationTitle(workspace.project.name)
        .navigationBarTitleDisplayMode(.inline)
        .toolbar { WorkspaceToolbar(workspace: workspace) }
        .sheet(isPresented: $workspace.showGit) { GitSheet(workspace: workspace) }
        .alert("Go to Line", isPresented: $app.showGoToLine) {
            TextField("Line", text: $lineText).keyboardType(.numberPad)
            Button("Go") { if let n = Int(lineText) { editor.goTo(line: n) }; lineText = "" }
            Button("Cancel", role: .cancel) { lineText = "" }
        }
        .onAppear { workspace.editor = editor }
        .onChange(of: workspace.problems.count) { _, _ in editor.showProblems() }
    }
}

struct WorkspaceToolbar: ToolbarContent {
    let workspace: Workspace

    var body: some ToolbarContent {
        ToolbarItemGroup(placement: .primaryAction) {
            if workspace.running {
                Button { workspace.stop() } label: { Label("Stop", systemImage: "stop.fill") }.help("Stop (⌘.)")
            }
            Button { workspace.run(.run) } label: { Label("Run", systemImage: "play.fill") }
                .buttonStyle(.glassProminent)
                .disabled(!workspace.available(.run))
                .help("Run (⌘R)")
            Menu {
                ForEach(Action.allCases) { a in
                    Button { workspace.run(a) } label: { Label(a.rawValue, systemImage: a.symbol) }.disabled(!workspace.available(a))
                }
            } label: { Label("Actions", systemImage: "ellipsis.circle") }
        }
        ToolbarSpacer(.fixed, placement: .primaryAction)
        ToolbarItemGroup(placement: .primaryAction) {
            Button { workspace.showGit = true } label: { Label("Git", systemImage: "arrow.triangle.branch") }.help("Git")
            Button { workspace.panelOpen.toggle() } label: { Label("Panel", systemImage: "rectangle.bottomthird.inset.filled") }.help("Show or hide the panel (⌘J)")
        }
    }
}

struct DocumentTabs: View {
    @Bindable var workspace: Workspace
    var body: some View {
        ScrollView(.horizontal, showsIndicators: false) {
            GlassEffectContainer(spacing: 6) {
                HStack(spacing: 6) {
                    ForEach(workspace.documents) { d in
                        let selected = workspace.current === d
                        HStack(spacing: 6) {
                            Image(systemName: FileTree.icon(d.name)).font(.caption).foregroundStyle(.secondary)
                            Text(d.name).font(.callout).fontWeight(selected ? .semibold : .regular).lineLimit(1)
                            if !d.diagnostics.filter({ $0.severity == .error }).isEmpty { Circle().fill(.red).frame(width: 6, height: 6) }
                            Button { workspace.closeDocument(d) } label: {
                                Image(systemName: d.dirty ? "circle.fill" : "xmark").font(.system(size: d.dirty ? 7 : 10, weight: .bold))
                            }
                            .buttonStyle(.plain).foregroundStyle(.secondary)
                        }
                        .padding(.horizontal, 12).padding(.vertical, 7)
                        .glassEffect(selected ? .regular.tint(.accentColor.opacity(0.25)).interactive() : .regular.interactive(), in: .capsule)
                        .contentShape(.capsule)
                        .onTapGesture { workspace.current = d }
                        .contextMenu {
                            Button("Close") { workspace.closeDocument(d) }
                            Button("Close Others") { for o in workspace.documents where o !== d { workspace.closeDocument(o) } }
                        }
                    }
                }
                .padding(.horizontal, 10).padding(.vertical, 6)
            }
        }
    }
}

struct PanelResizer: View {
    @Binding var height: CGFloat
    @State private var start: CGFloat?
    var body: some View {
        Capsule().fill(.secondary.opacity(0.5)).frame(width: 44, height: 5)
            .frame(maxWidth: .infinity).frame(height: 14)
            .contentShape(.rect)
            .hoverEffect(.highlight)
            .gesture(DragGesture(minimumDistance: 1).onChanged { v in
                if start == nil { start = height }
                height = min(700, max(120, (start ?? height) - v.translation.height))
            }.onEnded { _ in start = nil })
            .accessibilityLabel("Resize panel")
    }
}

struct BottomPanel: View {
    @Environment(AppModel.self) private var app
    @Bindable var workspace: Workspace

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 8) {
                GlassEffectContainer(spacing: 6) {
                    HStack(spacing: 6) {
                        ForEach(workspace.terminals) { t in
                            tab(title: t.title, symbol: t.action?.symbol ?? "terminal", selected: workspace.panel == .terminal(t.id), running: t.running,
                                badge: t.exitCode.flatMap { $0 == 0 ? nil : "\($0)" }) { workspace.panel = .terminal(t.id) }
                                .contextMenu { Button("Close", role: .destructive) { workspace.closeTerminal(t) } }
                        }
                        let n = workspace.problems.count
                        tab(title: "Problems", symbol: "exclamationmark.triangle", selected: workspace.panel == .problems, running: false, badge: n > 0 ? "\(n)" : nil) {
                            workspace.panel = .problems
                        }
                    }
                }
                Spacer()
                Button { workspace.newTerminal() } label: { Image(systemName: "plus") }.buttonStyle(.glass).help("New terminal")
                if case .terminal(let id) = workspace.panel, let t = workspace.terminals.first(where: { $0.id == id }) {
                    Button { workspace.closeTerminal(t) } label: { Image(systemName: "xmark") }.buttonStyle(.glass).help("Close terminal")
                }
            }
            .padding(.horizontal, 10).padding(.vertical, 6)
            Divider()
            switch workspace.panel {
            case .terminal(let id):
                if let t = workspace.terminals.first(where: { $0.id == id }) {
                    TerminalPanelView(session: t, fontSize: CGFloat(max(11, app.settings.fontSize - 2)))
                } else { Color.clear }
            case .problems:
                ProblemsList(workspace: workspace)
            }
        }
        .background(.background.secondary)
    }

    private func tab(title: String, symbol: String, selected: Bool, running: Bool, badge: String?, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 6) {
                if running { ProgressView().controlSize(.mini) } else { Image(systemName: symbol) }
                Text(title)
                if let badge { Text(badge).font(.caption2.bold()).padding(.horizontal, 5).background(.red.opacity(0.8), in: .capsule).foregroundStyle(.white) }
            }
            .font(.callout)
            .padding(.horizontal, 10).padding(.vertical, 5)
        }
        .buttonStyle(.plain)
        .glassEffect(selected ? .regular.tint(.accentColor.opacity(0.3)).interactive() : .regular.interactive(), in: .capsule)
    }
}

struct ProblemsList: View {
    let workspace: Workspace
    var body: some View {
        let ps = workspace.problems
        if ps.isEmpty {
            ContentUnavailableView("No problems", systemImage: "checkmark.circle", description: Text("Errors and warnings from builds and the language server show here."))
        } else {
            List(ps) { p in
                Button { workspace.show(p) } label: {
                    HStack(alignment: .firstTextBaseline, spacing: 10) {
                        Image(systemName: p.severity == .error ? "xmark.octagon.fill" : p.severity == .warning ? "exclamationmark.triangle.fill" : "info.circle.fill")
                            .foregroundStyle(p.severity == .error ? .red : p.severity == .warning ? .orange : .blue)
                        VStack(alignment: .leading, spacing: 2) {
                            Text(p.message).font(.callout).foregroundStyle(.primary).lineLimit(4)
                            Text("\(p.file):\(p.line)\(p.column > 0 ? ":\(p.column)" : "")\(p.source.isEmpty ? "" : " · \(p.source)")")
                                .font(.caption.monospaced()).foregroundStyle(.secondary)
                        }
                    }
                }
                .buttonStyle(.plain)
                .hoverEffect(.highlight)
            }
            .listStyle(.plain)
        }
    }
}

struct StatusBar: View {
    @Environment(AppModel.self) private var app
    let workspace: Workspace
    let editor: EditorController
    var body: some View {
        HStack(spacing: 14) {
            if let l = workspace.language {
                Label(l.name, systemImage: "chevron.left.forwardslash.chevron.right")
                if !l.spec.isSupported { Text("not available on iPad").foregroundStyle(.orange) }
                else if app.installing.contains(l.id) { Label("installing…", systemImage: "arrow.down.circle") }
                else if app.installed[l.id] != true { Button("Install \(l.name)") { app.install(l.id) }.buttonStyle(.borderless) }
            }
            if !workspace.lspState.isEmpty {
                Label(workspace.lspState == "ready" ? (workspace.lspProgress.isEmpty ? "language server" : workspace.lspProgress) : "language server: \(workspace.lspState)",
                      systemImage: workspace.lspState == "ready" ? "bolt.fill" : "bolt.slash")
                    .lineLimit(1)
            }
            Spacer()
            if workspace.current != nil { Text(editor.cursorText).monospacedDigit() }
            if let d = workspace.current { Text(d.dirty ? "edited" : "saved") }
        }
        .font(.caption)
        .foregroundStyle(.secondary)
        .padding(.horizontal, 14).padding(.vertical, 5)
        .background(.bar)
    }
}
