import Foundation

/// One language (or shared component such as Node.js), read from `languages/<id>/language.json` — the same files
/// the Android app uses — with `languages/<id>/ios/override.json` merged over it (see `Languages.merge`).
/// Commands are bash, run inside Debian in the project folder with FILE, PROJECT, OUT, NAME (and PKG) set.
/// The field meanings are documented in polyglot/core/.../Spec.kt and polyglot/ios/docs/languages.md.
struct LanguageSpec: Codable, Identifiable, Hashable {
    var id: String
    var name: String
    var kind: String?
    var description: String?
    var badge: String?
    var color: String?
    var extensions: [String]?
    var fileNames: [String]?
    var grammar: String?
    var requires: [String]?
    var size: String?
    var check: String
    var version: String?
    var install: String?
    var uninstall: String?
    var runFile: String?
    var templates: [Template]?
    var errors: [String]?
    var packages: Packages?
    var lsp: LspSpec?
    var format: String?
    var selftest: SelfTest?
    var comment: String?
    /// iOS only (override.json): why the language cannot run on the iPad; it is shown grayed out with this text.
    var unsupported: String?

    var isComponent: Bool { kind == "component" }
    var isSupported: Bool { unsupported == nil }
    var templateList: [Template] { templates ?? [] }
    var errorParsers: [String] { errors ?? ["gcc"] }
    var installScript: String { install ?? "install.sh" }
    var uninstallScript: String { uninstall ?? "uninstall.sh" }
}

struct Template: Codable, Identifiable, Hashable {
    var id: String
    var name: String
    var description: String?
    var dir: String
    var open: String
    var build: String?
    var run: String?
    var test: String?
    var check: String?
    var detect: [String]?
    var expect: String?
    /// iOS only: a folder (in the language folder) whose files are copied over the template's.
    var overlay: String?
}

struct Packages: Codable, Hashable {
    var add: String
    var remove: String?
    var list: String?
    var hint: String?
    var search: String?
}

struct LspSpec: Codable, Hashable {
    var command: String
    var languageId: String
    var check: String
    var install: String?
    var initializationOptions: JSON?
    var settings: JSON?
}

struct SelfTest: Codable, Hashable {
    var errorFile: String
    var errorLine: Int
    var errorCommand: String?
    var template: String?
    var completionFile: String?
    var completionLine: Int?
    var completionColumn: Int?
    var completionExpect: String?
    var lspDiagnostics: Bool?
}

extension JSON: Hashable {
    func hash(into h: inout Hasher) { h.combine(text) }
}

/// A language with the folder its files are in.
struct Language: Identifiable, Hashable {
    let spec: LanguageSpec
    let dir: URL
    var id: String { spec.id }
    var name: String { spec.name }
    func file(_ rel: String) -> URL { dir.appendingPathComponent(rel) }
    /// Logo for the current appearance (logo-dark.png where the normal one is too dark on dark backgrounds).
    func logo(dark: Bool) -> URL? {
        let fm = FileManager.default
        if dark, fm.fileExists(atPath: file("logo-dark.png").path) { return file("logo-dark.png") }
        return fm.fileExists(atPath: file("logo.png").path) ? file("logo.png") : nil
    }
}

/// All languages and components of the app (bundle folder `languages`).
final class Languages {
    let all: [Language]
    private let byId: [String: Language]

    init(dir: URL) {
        let fm = FileManager.default
        let dirs = ((try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: nil)) ?? [])
            .filter { fm.fileExists(atPath: $0.appendingPathComponent("language.json").path) }
            .sorted { $0.lastPathComponent < $1.lastPathComponent }
        all = dirs.compactMap { Languages.load($0) }.sorted { $0.name.lowercased() < $1.name.lowercased() }
        byId = Dictionary(all.map { ($0.id, $0) }, uniquingKeysWith: { a, _ in a })
    }

    /// Shown to the user (no components): supported first, then the ones the iPad cannot run.
    var languages: [Language] { all.filter { !$0.spec.isComponent } }
    var supported: [Language] { languages.filter { $0.spec.isSupported } }
    var unsupported: [Language] { languages.filter { !$0.spec.isSupported } }
    subscript(id: String) -> Language? { byId[id] }

    static let base = "base"

    /// `id` and everything it needs, dependencies first (base always).
    func withDependencies(_ id: String) -> [Language] {
        var out: [Language] = []
        func visit(_ i: String, _ path: [String]) {
            guard !path.contains(i), let l = byId[i] else { return }
            for r in l.spec.requires ?? [] { visit(r, path + [i]) }
            if !out.contains(where: { $0.id == i }) { out.append(l) }
        }
        if id != Languages.base { visit(Languages.base, []) }
        visit(id, [])
        return out
    }

    /// The language of a file, by exact name or extension.
    func forFile(_ name: String) -> Language? {
        let ext = (name as NSString).pathExtension.lowercased()
        return all.first { $0.spec.fileNames?.contains(name) == true }
            ?? languages.first { !ext.isEmpty && $0.spec.extensions?.contains(ext) == true }
            ?? all.first { !ext.isEmpty && $0.spec.extensions?.contains(ext) == true }
    }

    static func load(_ dir: URL) -> Language? {
        guard let base = try? JSONSerialization.jsonObject(with: Data(contentsOf: dir.appendingPathComponent("language.json"))) as? [String: Any]
        else { return nil }
        var merged = base
        let over = dir.appendingPathComponent("ios/override.json")
        if let data = try? Data(contentsOf: over), let o = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
            merged = merge(base, o)
        }
        guard let data = try? JSONSerialization.data(withJSONObject: merged),
              let spec = try? JSONDecoder().decode(LanguageSpec.self, from: data) else { return nil }
        return Language(spec: spec, dir: dir)
    }

    /// override.json over language.json: keys replace keys; objects are merged one level deep (except "lsp", which
    /// is replaced whole); "templates" are merged by id (fields replace fields, {"id": x, "remove": true} drops one,
    /// new ids are added). The same rules are in polyglot/ios/e2e/e2e.py.
    static func merge(_ base: [String: Any], _ over: [String: Any]) -> [String: Any] {
        var out = base
        for (k, v) in over {
            if k == "templates", let list = v as? [[String: Any]] {
                var order = (base["templates"] as? [[String: Any]] ?? []).compactMap { $0["id"] as? String }
                var byId: [String: [String: Any]] = [:]
                for t in base["templates"] as? [[String: Any]] ?? [] { if let i = t["id"] as? String { byId[i] = t } }
                for t in list {
                    guard let i = t["id"] as? String else { continue }
                    if t["remove"] as? Bool == true { byId[i] = nil; continue }
                    if var have = byId[i] { for (tk, tv) in t { have[tk] = tv }; byId[i] = have }
                    else { byId[i] = t; order.append(i) }
                }
                out["templates"] = order.compactMap { byId[$0] }
            } else if k != "lsp", let vo = v as? [String: Any], var bo = base[k] as? [String: Any] {
                for (sk, sv) in vo { bo[sk] = sv }
                out[k] = bo
            } else {
                out[k] = v
            }
        }
        return out
    }
}
