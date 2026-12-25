import Foundation

/// Per-project settings, saved as `.polyglot.json` in the project folder (the same file as on Android).
struct ProjectConfig: Codable, Equatable {
    var language: String
    var template: String?
    var build: String?
    /// nil: run the open file with the language's runFile.
    var run: String?
    var test: String?
    var check: String?
    var open: String?
    var env: [String: String]?
}

enum Action: String, CaseIterable, Identifiable {
    case run = "Run", build = "Build", test = "Test", check = "Check"
    var id: String { rawValue }
    var symbol: String {
        switch self { case .run: "play.fill"; case .build: "hammer.fill"; case .test: "checkmark.diamond"; case .check: "text.badge.checkmark" }
    }
}

final class Project: Identifiable, Hashable {
    let dir: URL
    var config: ProjectConfig
    init(dir: URL, config: ProjectConfig) { self.dir = dir; self.config = config }
    var id: String { dir.path }
    var name: String { dir.lastPathComponent }
    var configFile: URL { dir.appendingPathComponent(Projects.configName) }
    func save() throws {
        let e = JSONEncoder()
        e.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        try (e.encode(config) + Data("\n".utf8)).write(to: configFile)
    }
    static func == (a: Project, b: Project) -> Bool { a.dir == b.dir }
    func hash(into h: inout Hasher) { h.combine(dir) }
}

enum ProjectError: LocalizedError {
    case badName, exists(String), missingTemplate(String)
    var errorDescription: String? {
        switch self {
        case .badName: "Name: letters, digits, - and _ (start with a letter)"
        case .exists(let n): "A project named \(n) already exists"
        case .missingTemplate(let d): "Template folder missing: \(d)"
        }
    }
}

enum Projects {
    static let configName = ".polyglot.json"
    static let skipDirs: Set<String> = [".git", "node_modules", "target", "build", ".venv", "_build", "dist", "bin", "obj", "__pycache__"]

    static func validName(_ name: String) -> Bool {
        name.range(of: "^[A-Za-z][A-Za-z0-9_-]{0,63}$", options: .regularExpression) != nil
    }

    /// Placeholders in template files and file names.
    static func placeholders(_ name: String) -> [(String, String)] {
        let words = name.replacingOccurrences(of: "([a-z0-9])([A-Z])", with: "$1 $2", options: .regularExpression)
            .split(whereSeparator: { !$0.isLetter && !$0.isNumber }).map(String.init).filter { !$0.isEmpty }
        let cap = { (w: String) in w.prefix(1).uppercased() + w.dropFirst().lowercased() }
        return [("{{name}}", name), ("{{snake}}", words.map { $0.lowercased() }.joined(separator: "_")),
                ("{{kebab}}", words.map { $0.lowercased() }.joined(separator: "-")), ("{{Pascal}}", words.map(cap).joined()),
                ("{{lower}}", words.map { $0.lowercased() }.joined())]
    }

    static func subst(_ s: String, _ ph: [(String, String)]) -> String {
        ph.reduce(s) { $0.replacingOccurrences(of: $1.0, with: $1.1) }
    }

    /// Copies a template (and its iOS overlay) into parent/name and writes the project's config.
    static func create(in parent: URL, name: String, language: Language, template: Template) throws -> Project {
        guard validName(name) else { throw ProjectError.badName }
        let fm = FileManager.default
        let dir = parent.appendingPathComponent(name)
        guard !fm.fileExists(atPath: dir.path) else { throw ProjectError.exists(name) }
        let src = language.file(template.dir)
        guard fm.fileExists(atPath: src.path) else { throw ProjectError.missingTemplate(template.dir) }
        let ph = placeholders(name)
        try fm.createDirectory(at: dir, withIntermediateDirectories: true)
        for from in [src] + (template.overlay.map { [language.file($0)] } ?? []) {
            for rel in files(under: from) {
                let out = dir.appendingPathComponent(subst(rel, ph))
                try fm.createDirectory(at: out.deletingLastPathComponent(), withIntermediateDirectories: true)
                let data = try Data(contentsOf: from.appendingPathComponent(rel))
                if fm.fileExists(atPath: out.path) { try fm.removeItem(at: out) }
                if isText(data), let text = String(data: data, encoding: .utf8) {
                    try Data(subst(text, ph).utf8).write(to: out)
                } else {
                    try data.write(to: out)
                }
                if let mode = (try? fm.attributesOfItem(atPath: from.appendingPathComponent(rel).path))?[.posixPermissions] as? Int, mode & 0o111 != 0 {
                    try? fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: out.path)
                }
            }
        }
        let cfg = ProjectConfig(language: language.id, template: template.id, build: template.build.map { subst($0, ph) },
                                run: template.run.map { subst($0, ph) }, test: template.test.map { subst($0, ph) },
                                check: template.check.map { subst($0, ph) }, open: subst(template.open, ph))
        let p = Project(dir: dir, config: cfg)
        try p.save()
        return p
    }

    /// Relative paths of the files under a folder.
    static func files(under dir: URL, skip: Set<String> = []) -> [String] {
        let base = dir.standardizedFileURL.path
        guard let e = FileManager.default.enumerator(atPath: base) else { return [] }
        var out: [String] = []
        while let rel = e.nextObject() as? String {
            if skip.contains((rel as NSString).lastPathComponent) { e.skipDescendants(); continue }
            var isDir: ObjCBool = false
            if FileManager.default.fileExists(atPath: base + "/" + rel, isDirectory: &isDir), !isDir.boolValue { out.append(rel) }
        }
        return out.sorted()
    }

    static func isText(_ d: Data) -> Bool { d.count < 2_000_000 && !d.prefix(4096).contains(0) }

    /// Opens a folder: its .polyglot.json, or a guess from its files.
    static func open(_ dir: URL, languages: Languages) -> Project? {
        if let data = try? Data(contentsOf: dir.appendingPathComponent(configName)),
           let cfg = try? JSONDecoder().decode(ProjectConfig.self, from: data) {
            return Project(dir: dir, config: cfg)
        }
        guard let (lang, tpl) = detect(dir, languages: languages) else { return nil }
        let open = tpl.map { $0.open }.flatMap { FileManager.default.fileExists(atPath: dir.appendingPathComponent($0).path) ? $0 : nil }
            ?? files(under: dir, skip: skipDirs).first { lang.spec.extensions?.contains(($0 as NSString).pathExtension.lowercased()) == true }
        return Project(dir: dir, config: ProjectConfig(language: lang.id, template: tpl?.id, build: tpl?.build, run: tpl?.run,
                                                      test: tpl?.test, check: tpl?.check, open: open))
    }

    static func detect(_ dir: URL, languages: Languages) -> (Language, Template?)? {
        let names = Set((try? FileManager.default.contentsOfDirectory(atPath: dir.path)) ?? [])
        for l in languages.languages {
            for t in l.spec.templateList where !(t.detect ?? []).isEmpty {
                if t.detect!.allSatisfy({ pat in names.contains { globMatch(pat, $0) } }) { return (l, t) }
            }
        }
        var counts: [String: Int] = [:]
        for f in files(under: dir, skip: skipDirs).prefix(2000) {
            if let l = languages.forFile((f as NSString).lastPathComponent), !l.spec.isComponent { counts[l.id, default: 0] += 1 }
        }
        guard let best = counts.max(by: { $0.value < $1.value }), let l = languages[best.key] else { return nil }
        return (l, l.spec.templateList.first { $0.run == nil })
    }

    static func globMatch(_ pattern: String, _ name: String) -> Bool {
        guard pattern.contains("*") else { return pattern == name }
        let re = "^" + pattern.split(separator: "*", omittingEmptySubsequences: false).map { NSRegularExpression.escapedPattern(for: String($0)) }.joined(separator: ".*") + "$"
        return name.range(of: re, options: .regularExpression) != nil
    }

    /// The command of an action (nil: the project has none).
    static func command(_ p: Project, _ lang: Language?, _ action: Action, file: String?) -> String? {
        switch action {
        case .run: return p.config.run ?? (file != nil ? lang?.spec.runFile : nil)
        case .build: return p.config.build
        case .test: return p.config.test
        case .check: return p.config.check
        }
    }

    /// Variables every action gets (guest paths).
    static func actionEnv(_ p: Project, guestDir: String, file: String?) -> [String: String] {
        var m = ["PROJECT": guestDir, "NAME": p.name, "OUT": "/tmp/polyglot/\(p.name)"]
        if let file { m["FILE"] = file }
        for (k, v) in p.config.env ?? [:] { m[k] = v }
        return m
    }

    /// The whole script of an action: OUT made, into the project, the command.
    static func script(_ cmd: String) -> String { "mkdir -p \"$OUT\" && cd \"$PROJECT\" && { \(cmd)\n}" }

    static let gitignoreCommon = ["# Editors, OS, secrets", ".DS_Store", "Thumbs.db", "*.swp", "*~", ".idea/", ".env", ".env.local"]

    /// The language's gitignore plus the common lines.
    static func gitignore(_ p: Project, _ lang: Language?) -> String {
        let ph = placeholders(p.name)
        let own = lang.flatMap { try? String(contentsOf: $0.file("gitignore"), encoding: .utf8) }.map { subst($0, ph) }?
            .components(separatedBy: "\n") ?? []
        var out: [String] = []
        for block in [own, gitignoreCommon] {
            var fresh = block.filter { $0.trimmingCharacters(in: .whitespaces).isEmpty || $0.hasPrefix("#") || !out.contains($0) }
            while let last = fresh.last, last.trimmingCharacters(in: .whitespaces).isEmpty { fresh.removeLast() }
            if !fresh.contains(where: { !$0.isEmpty && !$0.hasPrefix("#") }) { continue }
            if !out.isEmpty { out.append("") }
            out += fresh
        }
        return out.joined(separator: "\n") + "\n"
    }

    /// Writes .gitignore or adds the lines it lacks. Returns what was done (nil: nothing missing).
    @discardableResult
    static func writeGitignore(_ p: Project, _ lang: Language?) -> String? {
        let f = p.dir.appendingPathComponent(".gitignore")
        let wanted = gitignore(p, lang)
        guard let old = try? String(contentsOf: f, encoding: .utf8) else {
            try? Data(wanted.utf8).write(to: f)
            return "Created .gitignore"
        }
        let have = Set(old.components(separatedBy: "\n").map { $0.trimmingCharacters(in: .whitespaces) })
        let missing = wanted.components(separatedBy: "\n").filter {
            !$0.isEmpty && !$0.hasPrefix("#") && !have.contains($0) && !have.contains("/" + $0)
        }
        guard !missing.isEmpty else { return nil }
        let text = old + (old.isEmpty || old.hasSuffix("\n") ? "" : "\n") + "\n# added by Polyglot\n" + missing.joined(separator: "\n") + "\n"
        try? Data(text.utf8).write(to: f)
        return "Added \(missing.count) entries to .gitignore"
    }
}
