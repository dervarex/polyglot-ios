import SwiftUI

// ---- languages

struct LanguagesSheet: View {
    @Environment(AppModel.self) private var app
    @Environment(\.dismiss) private var dismiss
    @State private var shown: Language?

    var body: some View {
        NavigationStack {
            ScrollView {
                LazyVGrid(columns: [GridItem(.adaptive(minimum: 230), spacing: 16)], spacing: 16) {
                    ForEach(app.languages.supported) { l in LanguageCard(language: l).onTapGesture { shown = l } }
                }
                .padding(20)
                if !app.languages.unsupported.isEmpty {
                    VStack(alignment: .leading, spacing: 10) {
                        Text("Not available on iPad").font(.headline)
                        LazyVGrid(columns: [GridItem(.adaptive(minimum: 230), spacing: 16)], spacing: 16) {
                            ForEach(app.languages.unsupported) { l in LanguageCard(language: l).onTapGesture { shown = l } }
                        }
                    }
                    .padding(.horizontal, 20).padding(.bottom, 20)
                }
            }
            .navigationTitle("Languages")
            .toolbar {
                ToolbarItem(placement: .confirmationAction) { Button("Done") { dismiss() } }
                ToolbarItem(placement: .topBarLeading) { Button { Task { await app.refreshStatus() } } label: { Image(systemName: "arrow.clockwise") } }
            }
            .sheet(item: $shown) { l in LanguageDetail(language: l) }
        }
    }
}

struct LanguageCard: View {
    @Environment(AppModel.self) private var app
    let language: Language
    var body: some View {
        let ok = language.spec.isSupported
        let installed = app.installed[language.id] == true
        VStack(alignment: .leading, spacing: 10) {
            HStack(spacing: 12) {
                LanguageIcon(language: language, size: 40).saturation(ok ? 1 : 0)
                VStack(alignment: .leading, spacing: 2) {
                    Text(language.name).font(.headline)
                    Text(ok ? (installed ? (app.versions[language.id] ?? "installed") : (language.spec.size ?? "not installed")) : "not supported")
                        .font(.caption).foregroundStyle(.secondary).lineLimit(1)
                }
                Spacer()
            }
            Text(ok ? (language.spec.description ?? "") : (language.spec.unsupported ?? ""))
                .font(.callout).foregroundStyle(.secondary).lineLimit(3, reservesSpace: true)
            HStack {
                if !ok {
                    Label("Not on iPad", systemImage: "nosign").font(.callout).foregroundStyle(.secondary)
                } else if app.installing.contains(language.id) {
                    ProgressView().controlSize(.small); Text("Installing…").font(.callout)
                } else if installed {
                    Label("Installed", systemImage: "checkmark.circle.fill").font(.callout).foregroundStyle(.green)
                } else {
                    Button { app.install(language.id) } label: { Label("Install", systemImage: "arrow.down.circle") }.buttonStyle(.glassProminent)
                }
                Spacer()
            }
        }
        .padding(16)
        .glassEffect(.regular.interactive(ok), in: .rect(cornerRadius: 22))
        .opacity(ok ? 1 : 0.5)
        .contentShape(.rect(cornerRadius: 22))
        .hoverEffect(.lift)
        .accessibilityElement(children: .combine)
    }
}

struct LanguageDetail: View {
    @Environment(AppModel.self) private var app
    @Environment(\.dismiss) private var dismiss
    let language: Language

    var body: some View {
        NavigationStack {
            List {
                Section {
                    HStack(spacing: 14) {
                        LanguageIcon(language: language, size: 56).saturation(language.spec.isSupported ? 1 : 0)
                        VStack(alignment: .leading) {
                            Text(language.name).font(.title2.bold())
                            if let v = app.versions[language.id] { Text(v).font(.callout.monospaced()).foregroundStyle(.secondary) }
                        }
                    }
                    if let d = language.spec.description { Text(d) }
                }
                if let why = language.spec.unsupported {
                    Section("Why it does not run on iPad") { Text(why) }
                } else {
                    Section("Status") {
                        LabeledContent("Installed", value: app.installed[language.id] == true ? "yes" : "no")
                        if language.spec.lsp != nil { LabeledContent("Language server", value: app.lspInstalled[language.id] == true ? "installed" : "not installed") }
                        if let s = language.spec.size { LabeledContent("Download", value: s) }
                        if let r = language.spec.requires, !r.isEmpty { LabeledContent("Needs", value: r.compactMap { app.languages[$0]?.name ?? $0 }.joined(separator: ", ")) }
                    }
                    Section("Templates") {
                        ForEach(language.spec.templateList) { t in
                            VStack(alignment: .leading) { Text(t.name); if let d = t.description { Text(d).font(.caption).foregroundStyle(.secondary) } }
                        }
                    }
                    if let log = app.installLog[language.id], !log.isEmpty {
                        Section("Install log") {
                            ScrollView(.horizontal) {
                                Text(Problems.stripAnsi(String(log.suffix(20_000)))).font(.caption.monospaced()).textSelection(.enabled)
                            }
                            ShareLink(item: log) { Label("Share log", systemImage: "square.and.arrow.up") }
                        }
                    }
                }
            }
            .navigationTitle(language.name)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) { Button("Done") { dismiss() } }
                if language.spec.isSupported {
                    ToolbarItem(placement: .primaryAction) {
                        if app.installing.contains(language.id) { ProgressView() }
                        else if app.installed[language.id] == true {
                            Menu {
                                Button { app.install(language.id) } label: { Label("Reinstall", systemImage: "arrow.clockwise") }
                                Button(role: .destructive) { app.uninstall(language.id) } label: { Label("Uninstall", systemImage: "trash") }
                            } label: { Image(systemName: "ellipsis.circle") }
                        } else {
                            Button("Install") { app.install(language.id) }.buttonStyle(.glassProminent)
                        }
                    }
                }
            }
        }
    }
}

// ---- new project

struct NewProjectSheet: View {
    @Environment(AppModel.self) private var app
    @Environment(\.dismiss) private var dismiss
    @State private var language: Language?
    @State private var template: Template?
    @State private var name = ""
    @State private var error: String?

    var body: some View {
        NavigationStack {
            Form {
                Section("Language") {
                    LazyVGrid(columns: [GridItem(.adaptive(minimum: 120), spacing: 10)], spacing: 10) {
                        ForEach(app.languages.languages) { l in
                            let ok = l.spec.isSupported
                            VStack(spacing: 6) {
                                LanguageIcon(language: l, size: 34).saturation(ok ? 1 : 0)
                                Text(l.name).font(.callout).lineLimit(1)
                                if !ok { Text("not on iPad").font(.caption2).foregroundStyle(.secondary) }
                            }
                            .frame(maxWidth: .infinity).padding(.vertical, 10)
                            .glassEffect(language?.id == l.id ? .regular.tint(.accentColor.opacity(0.35)).interactive() : .regular.interactive(ok), in: .rect(cornerRadius: 16))
                            .opacity(ok ? 1 : 0.45)
                            .contentShape(.rect(cornerRadius: 16))
                            .onTapGesture {
                                guard ok else { error = "\(l.name): \(l.spec.unsupported ?? "")"; return }
                                language = l
                                template = l.spec.templateList.first
                                if name.isEmpty || app.projects.contains(where: { $0.name == name }) { name = suggestedName(l) }
                            }
                            .hoverEffect(.highlight)
                        }
                    }
                    .padding(.vertical, 4)
                }
                if let l = language {
                    Section("Template") {
                        Picker("Template", selection: $template) {
                            ForEach(l.spec.templateList) { t in
                                VStack(alignment: .leading) { Text(t.name); if let d = t.description { Text(d).font(.caption).foregroundStyle(.secondary) } }
                                    .tag(Optional(t))
                            }
                        }
                        .pickerStyle(.inline).labelsHidden()
                    }
                    Section {
                        TextField("Name", text: $name).textInputAutocapitalization(.never).autocorrectionDisabled()
                    } header: { Text("Name") } footer: {
                        Text(app.installed[l.id] == true ? "In Files: On My iPad → Polyglot → Projects." : "\(l.name) is installed after the project is made (\(l.spec.size ?? "a download")).")
                    }
                }
                if let error { Section { Text(error).foregroundStyle(.red) } }
            }
            .navigationTitle("New Project")
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("Cancel") { dismiss() } }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Create") {
                        guard let l = language, let t = template else { return }
                        do { try app.create(name: name, language: l, template: t); dismiss() } catch { self.error = error.localizedDescription }
                    }
                    .disabled(language == nil || template == nil || !Projects.validName(name))
                }
            }
        }
    }

    private func suggestedName(_ l: Language) -> String {
        let base = (l.id == "rust" ? "hello_" : "hello-") + l.id.replacingOccurrences(of: "javascript", with: "js").replacingOccurrences(of: "typescript", with: "ts")
        var n = base, i = 2
        while app.projects.contains(where: { $0.name == n }) { n = base + "\(l.id == "rust" ? "_" : "-")\(i)"; i += 1 }
        return n
    }
}

// ---- git

struct GitSheet: View {
    @Environment(AppModel.self) private var app
    @Environment(\.dismiss) private var dismiss
    let workspace: Workspace
    @State private var overview: Git.Overview?
    @State private var loading = true
    @State private var message = ""
    @State private var output = ""
    @State private var busy = false
    @State private var remote = ""
    @State private var token = ""
    @State private var tokenUser = ""
    @State private var name = ""
    @State private var email = ""

    private var git: Git { Git(app.runner) }
    private var dir: URL { workspace.project.dir }

    var body: some View {
        NavigationStack {
            Form {
                if loading { ProgressView().frame(maxWidth: .infinity) }
                else if let o = overview, o.status.repo { repoSections(o) }
                else {
                    Section {
                        Text("This project is not a Git repository yet.")
                        Button { act { await git.initRepo(dir) } } label: { Label("Initialize Repository", systemImage: "plus.circle") }
                    } footer: { Text("Adds a .gitignore for \(workspace.language?.name ?? "the language") first.") }
                }
                if !output.isEmpty {
                    Section("Output") { Text(output).font(.caption.monospaced()).textSelection(.enabled) }
                }
            }
            .navigationTitle("Git")
            .toolbar {
                ToolbarItem(placement: .confirmationAction) { Button("Done") { dismiss() } }
                ToolbarItem(placement: .topBarLeading) { if busy { ProgressView() } }
            }
            .task { await reload() }
            .disabled(busy)
        }
    }

    @ViewBuilder private func repoSections(_ o: Git.Overview) -> some View {
        Section {
            LabeledContent("Branch", value: o.status.branch ?? "?")
            if let u = o.status.upstream { LabeledContent("Upstream", value: u + (o.status.ahead > 0 ? " ↑\(o.status.ahead)" : "") + (o.status.behind > 0 ? " ↓\(o.status.behind)" : "")) }
        }
        Section("Changes (\(o.status.changes.count))") {
            if o.status.changes.isEmpty { Text("Nothing to commit").foregroundStyle(.secondary) }
            ForEach(o.status.changes) { c in
                HStack {
                    Text(c.path).font(.callout.monospaced()).lineLimit(1)
                    Spacer()
                    Text(c.kind).font(.caption).foregroundStyle(c.kind == "conflict" ? .red : .secondary)
                }
            }
            if !o.status.changes.isEmpty {
                TextField("Commit message", text: $message, axis: .vertical).lineLimit(1...4)
                Button { let m = message; act { await git.commitAll(dir, message: m) }; message = "" } label: { Label("Commit All", systemImage: "checkmark.circle") }
                    .disabled(message.trimmingCharacters(in: .whitespaces).isEmpty || o.name.isEmpty)
                if o.name.isEmpty { Text("Set your name and email below first.").font(.caption).foregroundStyle(.orange) }
            }
        }
        Section("Remote") {
            if let r = o.remote {
                LabeledContent("origin", value: r)
                HStack {
                    Button { act { await git.pull(dir) } } label: { Label("Pull", systemImage: "arrow.down") }
                    Spacer()
                    Button { act { await git.push(dir) } } label: { Label("Push", systemImage: "arrow.up") }
                }
                .buttonStyle(.glass)
            }
            TextField(o.remote == nil ? "https://github.com/owner/repo.git" : "Change remote URL", text: $remote).textInputAutocapitalization(.never).autocorrectionDisabled().keyboardType(.URL)
            Button("Set Remote") { let r = remote; act { await git.setRemote(dir, url: r) }; remote = "" }.disabled(remote.isEmpty)
        }
        if let host = o.remoteHost {
            Section {
                if o.signedIn {
                    Label("Signed in for \(host)", systemImage: "checkmark.seal.fill").foregroundStyle(.green)
                    Button("Sign Out", role: .destructive) { Task { _ = await git.forgetToken(host: host); await reload() } }
                } else {
                    TextField("User name", text: $tokenUser).textInputAutocapitalization(.never).autocorrectionDisabled()
                    SecureField("Access token", text: $token)
                    Button("Sign In") {
                        let u = tokenUser, t = token
                        Task { busy = true; _ = await git.saveToken(host: host, user: u, token: t); token = ""; output = (await git.checkAccess(dir)).output; busy = false; await reload() }
                    }
                    .disabled(tokenUser.isEmpty || token.isEmpty)
                }
            } header: { Text("Sign-in") } footer: { Text("A personal access token, kept in Debian's ~/.git-credentials for \(host).") }
        }
        Section("Identity") {
            TextField("Name", text: $name)
            TextField("Email", text: $email).textInputAutocapitalization(.never).keyboardType(.emailAddress).autocorrectionDisabled()
            Button("Save") { let n = name, e = email; Task { _ = await git.setIdentity(name: n, email: e); await reload() } }.disabled(name.isEmpty || email.isEmpty)
        }
        if !o.log.isEmpty {
            Section("History") {
                ForEach(o.log) { c in
                    VStack(alignment: .leading, spacing: 2) {
                        Text(c.subject).lineLimit(2)
                        Text("\(c.hash) · \(c.author) · \(c.date)").font(.caption.monospaced()).foregroundStyle(.secondary)
                    }
                }
            }
        }
    }

    private func act(_ op: @escaping () async -> ExecResult) {
        Task {
            busy = true
            if overview?.status.repo != true { _ = Projects.writeGitignore(workspace.project, workspace.language) }
            let r = await op()
            output = r.output
            busy = false
            await reload()
            workspace.refreshTree()
        }
    }

    private func reload() async {
        loading = overview == nil
        overview = try? await git.overview(dir)
        if let o = overview { if name.isEmpty { name = o.name }; if email.isEmpty { email = o.email } }
        loading = false
    }
}

// ---- settings

struct SettingsSheet: View {
    @Environment(AppModel.self) private var app
    @Environment(\.dismiss) private var dismiss
    @State private var confirmReset = false

    var body: some View {
        @Bindable var app = app
        NavigationStack {
            Form {
                Section("Editor") {
                    Stepper("Font size: \(Int(app.settings.fontSize))", value: $app.settings.fontSize, in: 10...28)
                    Stepper("Indent width: \(app.settings.tabWidth)", value: $app.settings.tabWidth, in: 2...8)
                    Toggle("Wrap lines", isOn: $app.settings.wrapLines)
                    Toggle("Show tabs and spaces", isOn: $app.settings.showInvisibles)
                    Toggle("Suggestions while typing", isOn: $app.settings.completions)
                    Toggle("Save automatically", isOn: $app.settings.autosave)
                }
                Section("Linux") {
                    if let l = app.linux {
                        LabeledContent("Code memory", value: l.jitMessage)
                        if l.detached {
                            LabeledContent("Prepared at launch", value: l.planMessage.isEmpty ? "–" : l.planMessage)
                            LabeledContent("Debugger", value: "let go after that" + (app.needsRelaunch ? "; a relaunch prepares more" : ""))
                        }
                        LabeledContent("Memory") {   // (read when Settings opens; the prepared code memory is in it)
                            let used = pg_footprint_mb(), more = pg_available_mb()
                            Text("\(used) MB in use" + (more >= 0 ? ", iOS allows \(more) MB more" : ""))
                        }
                        LabeledContent("Debian", value: l.setUp ? "Debian 13 (trixie), arm64" : "not set up")
                        LabeledContent("Projects", value: "Files → On My iPad → Polyglot → Projects")
                    } else {
                        LabeledContent("Mode", value: "demo (no Linux)")
                    }
                    NavigationLink("lxl log (\(app.lxlLog.count) lines)") { LogView() }
                    if app.linux != nil {
                        NavigationLink { SelfTestView() } label: {
                            LabeledContent("Self-Test", value: app.selfTest.running ? "running" : (app.selfTest.unfinished ? "goes on after a relaunch"
                                : (app.selfTest.state?.finished != nil ? "finished" : "")))
                        }
                    }
                    NavigationLink("lxl log of the launch before") { PreviousLogView() }
                }
                Section {
                    Button("Remove Debian…", role: .destructive) { confirmReset = true }
                } footer: { Text("Deletes Debian and every installed language. Projects stay. Polyglot then needs a restart.") }
                Section("About") {
                    LabeledContent("Version", value: (Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? "?") + " (" + (Bundle.main.infoDictionary?["CFBundleVersion"] as? String ?? "?") + ")")
                    Text("Linux programs run through lxl, a Linux system-call layer inside the app (no virtual machine).").font(.callout).foregroundStyle(.secondary)
                }
            }
            .navigationTitle("Settings")
            .toolbar { ToolbarItem(placement: .confirmationAction) { Button("Done") { app.settings.save(); dismiss() } } }
            .onChange(of: app.settings) { _, s in s.save() }
            .confirmationDialog("Remove Debian and all languages?", isPresented: $confirmReset, titleVisibility: .visible) {
                Button("Remove", role: .destructive) {
                    do { try app.linux?.removeRoot(); app.message = "Debian was removed. Close Polyglot and open it again to set it up anew." }
                    catch { app.message = error.localizedDescription }
                }
            }
        }
    }
}

struct LogView: View {
    @Environment(AppModel.self) private var app
    var body: some View {
        ScrollView {
            Text(app.lxlLog.suffix(1500).joined(separator: "\n")).font(.caption.monospaced()).textSelection(.enabled)
                .frame(maxWidth: .infinity, alignment: .leading).padding()
        }
        .navigationTitle("lxl log")
        .toolbar {
            // what every program and thread is doing now, into this log (a program that seems stuck)
            Button { pg_dump() } label: { Label("Where programs are", systemImage: "list.bullet.indent") }.disabled(app.linux == nil)
            LogShareLink(iconOnly: true)
        }
    }
}

/// Shares lxl.log (the file lxl writes the same lines to), not the lines joined: that string was built at every
/// redraw, and the views showing it redraw with every batch of log lines
struct LogShareLink: View {
    @Environment(AppModel.self) private var app
    var iconOnly = false
    var body: some View {
        if let url = app.lxlLogFile {
            if iconOnly { ShareLink(item: url) } else { ShareLink(item: url) { Label("Share Log", systemImage: "square.and.arrow.up") } }
        }
    }
}

/// lxl-previous.log: the log of the launch before (e.g. one that froze and was closed by force).
struct PreviousLogView: View {
    private var url: URL { FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0].appendingPathComponent("lxl-previous.log") }
    var body: some View {
        let text = (try? String(contentsOf: url, encoding: .utf8)) ?? ""
        let lines = text.split(separator: "\n", omittingEmptySubsequences: false)
        ScrollView {
            Text(text.isEmpty ? "(empty)" : lines.suffix(1500).joined(separator: "\n")).font(.caption.monospaced()).textSelection(.enabled)
                .frame(maxWidth: .infinity, alignment: .leading).padding()
        }
        .navigationTitle("Launch before")
        .toolbar { if !text.isEmpty { ShareLink(item: url) } }
    }
}
