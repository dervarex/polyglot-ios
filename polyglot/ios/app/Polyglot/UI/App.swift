import SwiftUI

@main
struct PolyglotApp: App {
    @State private var model = AppModel(demo: ProcessInfo.processInfo.arguments.contains("-demo"))
    @Environment(\.scenePhase) private var scenePhase

    var body: some Scene {
        WindowGroup {
            RootView()
                .environment(model)
                .task { await model.start() }
        }
        .onChange(of: scenePhase) { _, phase in if phase == .background { model.willLeave() } }
        .commands { AppCommands(model: model) }
    }
}

/// The menu bar (⌘ shortcuts; hold ⌘ on a hardware keyboard to see them).
struct AppCommands: Commands {
    let model: AppModel
    private var w: Workspace? { model.workspace }
    private var e: EditorController? { model.workspace?.editor }

    var body: some Commands {
        CommandGroup(replacing: .newItem) {
            Button("New Project…") { model.showNewProject = true }.keyboardShortcut("n", modifiers: [.command, .shift])
            Button("New Terminal") { w?.newTerminal(); w?.panelOpen = true }.keyboardShortcut("t", modifiers: [.command, .control]).disabled(w == nil)
        }
        CommandGroup(replacing: .saveItem) {
            Button("Save") { w?.saveCurrent() }.keyboardShortcut("s").disabled(w?.current == nil)
            Button("Save All") { w?.saveAll() }.keyboardShortcut("s", modifiers: [.command, .option]).disabled(w == nil)
            Button("Close File") { if let d = w?.current { w?.closeDocument(d) } }.keyboardShortcut("w").disabled(w?.current == nil)
        }
        CommandMenu("Code") {
            Button("Show Completions") { e?.requestCompletions(trigger: nil, manual: true) }.keyboardShortcut(.space, modifiers: .control)
            Button("Show Info") { e?.showInfo() }.keyboardShortcut("i", modifiers: [.command, .option])
            Button("Go to Definition") { e?.goToDefinition() }.keyboardShortcut("j", modifiers: [.command, .control])
            Button("Format File") { e?.format() }.keyboardShortcut("f", modifiers: [.option, .shift])
            Divider()
            Button("Toggle Comment") { e?.toggleComment() }.keyboardShortcut("/")
            Button("Indent") { e?.indent() }.keyboardShortcut("]")
            Button("Outdent") { e?.outdent() }.keyboardShortcut("[")
            Button("Move Line Up") { e?.moveUp() }.keyboardShortcut(.upArrow, modifiers: .option)
            Button("Move Line Down") { e?.moveDown() }.keyboardShortcut(.downArrow, modifiers: .option)
            Button("Duplicate Line") { e?.duplicateLine() }.keyboardShortcut("d", modifiers: [.command, .shift])
            Button("Go to Line…") { model.showGoToLine = true }.keyboardShortcut("l")
        }
        CommandMenu("Product") {
            ForEach(Action.allCases) { a in
                Button(a.rawValue) { w?.run(a) }
                    .keyboardShortcut(a.key, modifiers: a == .check ? [.command, .shift] : .command)
                    .disabled(w?.available(a) != true)
            }
            Button("Stop") { w?.stop() }.keyboardShortcut(".").disabled(w?.running != true)
            Divider()
            Button("Show Problems") { w?.panel = .problems; w?.panelOpen = true }.keyboardShortcut("p", modifiers: [.command, .shift]).disabled(w == nil)
            Button(w?.panelOpen == true ? "Hide Panel" : "Show Panel") { w?.panelOpen.toggle() }.keyboardShortcut("j").disabled(w == nil)
            Button("Git…") { w?.showGit = true }.keyboardShortcut("g", modifiers: [.command, .option]).disabled(w == nil)
            Button("Languages") { model.showLanguages = true }.keyboardShortcut("l", modifiers: [.command, .shift])
        }
        CommandGroup(replacing: .appSettings) {
            Button("Settings…") { model.showSettings = true }.keyboardShortcut(",")
        }
    }
}

extension Action {
    var key: KeyEquivalent {
        switch self { case .run: "r"; case .build: "b"; case .test: "u"; case .check: "k" }
    }
}

struct RootView: View {
    @Environment(AppModel.self) private var app

    var body: some View {
        @Bindable var app = app
        Group {
            switch app.phase {
            case .ready: MainView()
            default: SetupView()
            }
        }
        .alert("Polyglot", isPresented: Binding(get: { app.message != nil }, set: { if !$0 { app.message = nil } })) {
            Button("OK") { app.message = nil }
        } message: { Text(app.message ?? "") }
    }
}

/// The first start: what Polyglot needs (JIT, Debian), with progress.
struct SetupView: View {
    @Environment(AppModel.self) private var app

    var body: some View {
        ZStack {
            LinearGradient(colors: [.indigo.opacity(0.35), .teal.opacity(0.25), .clear], startPoint: .topLeading, endPoint: .bottomTrailing)
                .ignoresSafeArea()
            VStack(spacing: 22) {
                Image(systemName: "chevron.left.forwardslash.chevron.right")
                    .font(.system(size: 54, weight: .semibold))
                    .foregroundStyle(.tint)
                    .padding(24)
                    .glassEffect(.regular, in: .circle)
                Text("Polyglot").font(.largeTitle.bold())
                Text("Write, build and run code in Debian Linux, right on the iPad.")
                    .font(.title3).foregroundStyle(.secondary).multilineTextAlignment(.center)
                content.frame(maxWidth: 560)
            }
            .padding(40)
        }
    }

    @ViewBuilder private var content: some View {
        switch app.phase {
        case .starting:
            VStack(spacing: 12) {
                ProgressView().controlSize(.large)
                Text("Preparing memory for Linux programs").font(.callout).foregroundStyle(.secondary)
            }
        case .needsJit(let why):
            card {
                Label("JIT is needed", systemImage: "bolt.slash.fill").font(.headline).foregroundStyle(.orange)
                Text("Linux programs run inside Polyglot as generated code, which iOS only allows while a debugger is attached. Open Polyglot with JIT enabled (StikDebug; in LiveContainer, launch it with JIT using StikDebug's script).")
                Text(why).font(.callout).foregroundStyle(.secondary)
                Button("Check Again") { app.checkJit(force: true); if case .starting = app.phase { Task { await app.start() } } }
                    .buttonStyle(.glassProminent)
            }
        case .needsDebian:
            card {
                Label("Debian Linux", systemImage: "shippingbox.fill").font(.headline)
                Text("Polyglot downloads Debian 13 for arm64 (about 30 MB, from Docker Hub) and sets it up. Languages are installed into it afterwards with apt, one by one, when you need them.")
                Button("Download and Set Up") { Task { await app.setUpDebian() } }.buttonStyle(.glassProminent).controlSize(.large)
            }
        case .installing(let step, let p):
            card {
                Text(step).font(.headline)
                if let p { ProgressView(value: p) } else { ProgressView().frame(maxWidth: .infinity) }
                Text("Keep Polyglot open until this is done.").font(.callout).foregroundStyle(.secondary)
                if !app.lxlLog.isEmpty {   // (where it is, if a step hangs; also in Files: Polyglot → lxl.log)
                    Text(app.lxlLog.suffix(6).joined(separator: "\n")).font(.caption2.monospaced()).foregroundStyle(.secondary)
                        .lineLimit(6).frame(maxWidth: .infinity, alignment: .leading)
                    ShareLink(item: app.lxlLog.joined(separator: "\n")) { Label("Share Log", systemImage: "square.and.arrow.up") }
                        .buttonStyle(.glass)
                }
            }
        case .failed(let msg) where app.needsRelaunch:
            card {
                Label("Relaunch Polyglot through StikDebug", systemImage: "arrow.clockwise.circle.fill").font(.headline).foregroundStyle(.orange)
                Text(RelaunchBanner.why + " Setting up Debian goes on then.")
                DisclosureGroup("What happened") {
                    ScrollView { Text(msg).font(.system(.caption, design: .monospaced)).textSelection(.enabled).frame(maxWidth: .infinity, alignment: .leading) }
                        .frame(maxHeight: 160)
                }
                ShareLink(item: app.lxlLog.joined(separator: "\n")) { Label("Share Log", systemImage: "square.and.arrow.up") }.buttonStyle(.glass)
            }
        case .failed(let msg):
            card {
                Label("Something went wrong", systemImage: "exclamationmark.triangle.fill").font(.headline).foregroundStyle(.red)
                ScrollView { Text(msg).font(.system(.callout, design: .monospaced)).textSelection(.enabled).frame(maxWidth: .infinity, alignment: .leading) }
                    .frame(maxHeight: 220)
                HStack {
                    Button("Try Again") { Task { await app.setUpDebian() } }.buttonStyle(.glassProminent)
                    ShareLink(item: app.lxlLog.joined(separator: "\n")) { Label("Share Log", systemImage: "square.and.arrow.up") }.buttonStyle(.glass)
                }
            }
        case .ready:
            EmptyView()
        }
    }

    private func card<C: View>(@ViewBuilder _ c: () -> C) -> some View {
        VStack(alignment: .leading, spacing: 14, content: c)
            .padding(24)
            .frame(maxWidth: .infinity, alignment: .leading)
            .glassEffect(.regular, in: .rect(cornerRadius: 26))
    }
}
