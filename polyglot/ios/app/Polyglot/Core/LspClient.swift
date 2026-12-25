import Foundation

/// A completion item, ready to insert (snippets expanded). Positions are LSP ones: 0-based lines, UTF-16 columns.
struct Completion: Identifiable, Hashable {
    var label: String
    var detail: String?
    var insertText: String
    var kind: Int
    var sortText: String?
    var filterText: String?
    var editStart: LspPosition?
    var editEnd: LspPosition?
    var documentation: String?
    var additionalEdits: [TextEdit] = []
    /// Where the cursor goes in insertText (a placeholder range to type over); -1: at the end.
    var selStart = -1
    var selEnd = -1
    /// The item as the server sent it (for completionItem/resolve).
    var raw: JSON?
    var id: String { label + "\u{1}" + insertText + "\u{1}" + (detail ?? "") }
    /// SF Symbol for the item kind (LSP CompletionItemKind).
    var symbol: String {
        switch kind {
        case 2, 3, 4: "f.cursive"             // method, function, constructor
        case 5, 10: "square.stack.3d.down.right" // field, property
        case 6: "x.squareroot"                 // variable
        case 7, 22: "c.square"                 // class, struct
        case 8: "i.square"                     // interface
        case 9: "shippingbox"                  // module
        case 13, 20: "list.number"             // enum, enum member
        case 14: "textformat"                  // keyword
        case 15: "text.insert"                 // snippet
        case 21: "number"                      // constant
        case 25: "t.square"                    // type parameter
        default: "chevron.left.forwardslash.chevron.right"
        }
    }
}

struct LspPosition: Hashable { var line: Int; var character: Int }
struct TextEdit: Hashable { var start: LspPosition; var end: LspPosition; var text: String }
struct LspLocation: Hashable { var path: String; var line: Int; var column: Int }

struct LspError: LocalizedError { var message: String; var errorDescription: String? { message } }

/// A small Language Server Protocol client (JSON-RPC over the server's stdin/stdout), a port of Lsp.kt.
/// Paths are the ones the server sees (/root/projects/demo/src/main.rs).
final class LspClient {
    private let input: FileHandle      // the server's stdout
    private let output: FileHandle     // the server's stdin
    private let settings: JSON?
    private let log: (String) -> Void
    private let lock = NSLock()
    private let writeQueue = DispatchQueue(label: "lsp.write")
    private var nextId = 1
    private var pending: [Int: CheckedContinuation<JSON, Error>] = [:]
    private(set) var closed = false
    private(set) var capabilities: JSON = .object([:])
    /// Called on the reader thread.
    var onDiagnostics: (String, [Problem]) -> Void = { _, _ in }
    var onMessage: (String) -> Void = { _ in }
    var onClose: () -> Void = {}

    init(input: FileHandle, output: FileHandle, settings: JSON?, log: @escaping (String) -> Void = { _ in }) {
        self.input = input
        self.output = output
        self.settings = settings
        self.log = log
        let t = Thread { [weak self] in self?.readLoop() }
        t.name = "lsp-reader"
        t.start()
    }

    // ---- protocol

    func request(_ method: String, _ params: JSON?, timeout: TimeInterval = 60) async throws -> JSON {
        let next: Int? = lock.withLock {
            if closed { return nil }
            nextId += 1
            return nextId - 1
        }
        guard let id = next else { throw LspError(message: "language server stopped") }
        return try await withCheckedThrowingContinuation { (c: CheckedContinuation<JSON, Error>) in
            lock.lock()
            pending[id] = c
            lock.unlock()
            var msg: [String: JSON] = ["jsonrpc": "2.0", "id": .number(Double(id)), "method": .string(method)]
            if let params { msg["params"] = params }
            send(.object(msg))
            DispatchQueue.global().asyncAfter(deadline: .now() + timeout) { [weak self] in
                self?.finish(id, .failure(LspError(message: "\(method): no answer in \(Int(timeout)) s")))
            }
        }
    }

    func notify(_ method: String, _ params: JSON?) {
        var msg: [String: JSON] = ["jsonrpc": "2.0", "method": .string(method)]
        if let params { msg["params"] = params }
        send(.object(msg))
    }

    private func respond(_ id: JSON, _ result: JSON) { send(["jsonrpc": "2.0", "id": id, "result": result]) }

    private func finish(_ id: Int, _ r: Result<JSON, Error>) {
        lock.lock()
        let c = pending.removeValue(forKey: id)
        lock.unlock()
        c?.resume(with: r)
    }

    private func send(_ msg: JSON) {
        let body = msg.data
        let head = Data("Content-Length: \(body.count)\r\n\r\n".utf8)
        writeQueue.async { [weak self] in
            guard let self, !self.closed else { return }
            do { try self.output.write(contentsOf: head + body) } catch { self.close() }
        }
    }

    private func readLoop() {
        var buf = Data()
        func line() -> String? {
            while true {
                if let nl = buf.firstIndex(of: 10) {
                    let l = String(decoding: buf[buf.startIndex..<nl], as: UTF8.self)
                    buf.removeSubrange(buf.startIndex...nl)
                    return l.hasSuffix("\r") ? String(l.dropLast()) : l
                }
                let more = input.availableData
                if more.isEmpty { return nil }
                buf.append(more)
            }
        }
        while !closed {
            var length = -1
            while true {
                guard let h = line() else { close(); return }
                if h.isEmpty { break }
                if h.lowercased().hasPrefix("content-length:") { length = Int(h.dropFirst(15).trimmingCharacters(in: .whitespaces)) ?? -1 }
            }
            if length < 0 { continue }
            while buf.count < length {
                let more = input.availableData
                if more.isEmpty { close(); return }
                buf.append(more)
            }
            let body = buf.prefix(length)
            buf.removeFirst(length)
            if let msg = JSON.parse(Data(body)) { handle(msg) }
        }
    }

    private func handle(_ msg: JSON) {
        let id = msg["id"], method = msg["method"]?.string
        if method == nil, let id, let n = id.int {   // a response
            if let err = msg["error"], !err.isNull { finish(n, .failure(LspError(message: err["message"]?.string ?? err.text))) }
            else { finish(n, .success(msg["result"] ?? .null)) }
            return
        }
        let params = msg["params"]
        if let id, let method {   // a request from the server
            if method == "workspace/configuration" {
                let items = params?["items"]?.array ?? []
                respond(id, .array(items.map { item in item["section"]?.string.flatMap { lookup(settings, $0) } ?? settings ?? .null }))
            } else {
                respond(id, .null)
            }
            return
        }
        switch method {
        case "textDocument/publishDiagnostics":
            guard let uri = params?["uri"]?.string else { return }
            let path = LspClient.uriToPath(uri)
            onDiagnostics(path, (params?["diagnostics"]?.array ?? []).compactMap { toProblem(path, $0) })
        case "window/showMessage":
            if (params?["type"]?.int ?? 4) <= 2 { onMessage(params?["message"]?.string ?? "") }
        case "window/logMessage":
            log(params?["message"]?.string ?? "")
        case "$/progress":
            guard let v = params?["value"] else { return }
            if v["kind"]?.string == "end" { onMessage("") } else if let t = v["title"]?.string ?? v["message"]?.string { onMessage(t) }
        default: break
        }
    }

    private func lookup(_ obj: JSON?, _ section: String) -> JSON? {
        guard var cur = obj else { return nil }
        if let direct = obj?[section] { return direct }
        for part in section.split(separator: ".") { guard let next = cur[String(part)] else { return nil }; cur = next }
        return cur
    }

    func close() {
        lock.lock()
        if closed { lock.unlock(); return }
        closed = true
        let waiting = pending
        pending = [:]
        lock.unlock()
        for c in waiting.values { c.resume(throwing: LspError(message: "language server stopped")) }
        try? output.close()
        onClose()
    }

    // ---- requests

    @discardableResult
    func initialize(rootPath: String, options: JSON?) async throws -> JSON {
        let caps: JSON = [
            "workspace": ["configuration": true, "workspaceFolders": true, "applyEdit": false,
                          "didChangeConfiguration": ["dynamicRegistration": false]],
            "window": ["workDoneProgress": true],
            "general": ["positionEncodings": ["utf-16"]],
            "textDocument": [
                "synchronization": ["didSave": true, "dynamicRegistration": false],
                "completion": ["completionItem": ["snippetSupport": true, "insertReplaceSupport": false,
                                                  "documentationFormat": ["plaintext", "markdown"],
                                                  "resolveSupport": ["properties": ["documentation", "detail", "additionalTextEdits"]]],
                               "contextSupport": true],
                "hover": ["contentFormat": ["plaintext", "markdown"]],
                "definition": ["linkSupport": false],
                "formatting": ["dynamicRegistration": false],
                "publishDiagnostics": ["relatedInformation": false],
                "signatureHelp": ["signatureInformation": ["documentationFormat": ["plaintext"]]],
            ],
        ]
        var params: [String: JSON] = [
            "processId": .null, "rootUri": .string(LspClient.pathToUri(rootPath)), "rootPath": .string(rootPath),
            "workspaceFolders": [["uri": .string(LspClient.pathToUri(rootPath)), "name": .string((rootPath as NSString).lastPathComponent)]],
            "clientInfo": ["name": "Polyglot", "version": "1.0"], "capabilities": caps,
        ]
        if let options { params["initializationOptions"] = options }
        let res = try await request("initialize", .object(params), timeout: 180)
        capabilities = res["capabilities"] ?? .object([:])
        notify("initialized", .object([:]))
        if let settings { notify("workspace/didChangeConfiguration", ["settings": settings]) }
        return res
    }

    func didOpen(_ path: String, languageId: String, text: String, version: Int = 1) {
        notify("textDocument/didOpen", ["textDocument": ["uri": .string(LspClient.pathToUri(path)), "languageId": .string(languageId),
                                                         "version": .number(Double(version)), "text": .string(text)]])
        pullLater(path)
    }

    func didChange(_ path: String, text: String, version: Int) {
        notify("textDocument/didChange", ["textDocument": ["uri": .string(LspClient.pathToUri(path)), "version": .number(Double(version))],
                                          "contentChanges": [["text": .string(text)]]])
        pullLater(path)
    }

    func didSave(_ path: String, text: String) {
        notify("textDocument/didSave", ["textDocument": ["uri": .string(LspClient.pathToUri(path))], "text": .string(text)])
    }

    func didClose(_ path: String) { notify("textDocument/didClose", ["textDocument": ["uri": .string(LspClient.pathToUri(path))]]) }

    /// Servers with pull diagnostics (LSP 3.17) are asked after each change.
    var supportsPullDiagnostics: Bool { capabilities["diagnosticProvider"]?.object != nil }

    private func pullLater(_ path: String) {
        guard supportsPullDiagnostics else { return }
        Task {
            guard let r = try? await request("textDocument/diagnostic", ["textDocument": ["uri": .string(LspClient.pathToUri(path))]]),
                  r["kind"]?.string != "unchanged" else { return }
            onDiagnostics(path, (r["items"]?.array ?? []).compactMap { toProblem(path, $0) })
        }
    }

    private func pos(_ path: String, _ line: Int, _ col: Int) -> [String: JSON] {
        ["textDocument": ["uri": .string(LspClient.pathToUri(path))], "position": ["line": .number(Double(line)), "character": .number(Double(col))]]
    }

    func completion(_ path: String, line: Int, column: Int, trigger: String?) async throws -> [Completion] {
        var p = pos(path, line, column)
        p["context"] = trigger.map { ["triggerKind": 2, "triggerCharacter": .string($0)] } ?? ["triggerKind": 1]
        let r = try await request("textDocument/completion", .object(p))
        let items = r.array ?? r["items"]?.array ?? []
        return items.map(toCompletion)
    }

    /// Edits besides the insertion (an import...), asked from the server when it resolves items lazily.
    func additionalEdits(_ c: Completion) async -> [TextEdit] {
        guard c.additionalEdits.isEmpty, let raw = c.raw, capabilities["completionProvider"]?["resolveProvider"]?.bool == true else { return c.additionalEdits }
        guard let r = try? await request("completionItem/resolve", raw, timeout: 10) else { return [] }
        return (r["additionalTextEdits"]?.array ?? []).compactMap(toEdit)
    }

    func hover(_ path: String, line: Int, column: Int) async -> String? {
        guard let r = try? await request("textDocument/hover", .object(pos(path, line, column))), let c = r["contents"] else { return nil }
        let s = LspClient.markup(c)?.trimmingCharacters(in: .whitespacesAndNewlines)
        return s?.isEmpty == false ? s : nil
    }

    func definition(_ path: String, line: Int, column: Int) async -> [LspLocation] {
        guard let r = try? await request("textDocument/definition", .object(pos(path, line, column))) else { return [] }
        let arr = r.array ?? (r.object != nil ? [r] : [])
        return arr.compactMap { o in
            guard let uri = (o["uri"] ?? o["targetUri"])?.string, let range = o["range"] ?? o["targetSelectionRange"] ?? o["targetRange"],
                  let l = range["start"]?["line"]?.int, let c = range["start"]?["character"]?.int else { return nil }
            return LspLocation(path: LspClient.uriToPath(uri), line: l, column: c)
        }
    }

    func formatting(_ path: String, tabSize: Int = 4, spaces: Bool = true) async -> [TextEdit] {
        guard let r = try? await request("textDocument/formatting", ["textDocument": ["uri": .string(LspClient.pathToUri(path))],
                                                                    "options": ["tabSize": .number(Double(tabSize)), "insertSpaces": .bool(spaces)]])
        else { return [] }
        return (r.array ?? []).compactMap(toEdit)
    }

    func signatureHelp(_ path: String, line: Int, column: Int) async -> String? {
        guard let r = try? await request("textDocument/signatureHelp", .object(pos(path, line, column)), timeout: 10),
              let sigs = r["signatures"]?.array else { return nil }
        return sigs[safe: r["activeSignature"]?.int ?? 0]?["label"]?.string
    }

    func shutdown() async {
        guard !closed else { return }
        _ = try? await request("shutdown", nil, timeout: 3)
        notify("exit", nil)
        try? await Task.sleep(nanoseconds: 200_000_000)
        close()
    }

    var triggerCharacters: Set<String> {
        Set((capabilities["completionProvider"]?["triggerCharacters"]?.array ?? []).compactMap { $0.string })
    }
    var supportsFormatting: Bool { capabilities["documentFormattingProvider"]?.isOn ?? false }
    var supportsDefinition: Bool { capabilities["definitionProvider"]?.isOn ?? false }
    var supportsHover: Bool { capabilities["hoverProvider"]?.isOn ?? false }

    // ---- conversion

    private func toProblem(_ path: String, _ d: JSON) -> Problem? {
        guard let r = d["range"], let sl = r["start"]?["line"]?.int, let sc = r["start"]?["character"]?.int else { return nil }
        let sev: Severity = switch d["severity"]?.int { case 2: .warning; case 3, 4: .info; default: .error }
        let code = d["code"]?.string ?? d["code"]?.int.map(String.init)
        return Problem(file: path, line: sl + 1, column: sc + 1, severity: sev,
                       message: (d["message"]?.string ?? "") + (code.map { " [\($0)]" } ?? ""),
                       endLine: (r["end"]?["line"]?.int ?? sl) + 1, endColumn: (r["end"]?["character"]?.int ?? sc) + 1,
                       source: d["source"]?.string ?? "")
    }

    private func toEdit(_ o: JSON) -> TextEdit? {
        guard let r = o["range"], let s = LspClient.position(r["start"]), let e = LspClient.position(r["end"]) else { return nil }
        return TextEdit(start: s, end: e, text: o["newText"]?.string ?? "")
    }

    static func position(_ j: JSON?) -> LspPosition? {
        guard let l = j?["line"]?.int, let c = j?["character"]?.int else { return nil }
        return LspPosition(line: l, character: c)
    }

    private func toCompletion(_ o: JSON) -> Completion {
        let label = o["label"]?.string ?? ""
        let edit = o["textEdit"]
        let range = edit?["range"] ?? edit?["replace"]
        var text = edit?["newText"]?.string ?? o["insertText"]?.string ?? label
        var selStart = -1, selEnd = -1
        if o["insertTextFormat"]?.int == 2 {
            let x = Snippet.expand(text)
            text = x.text
            if x.selStart < (x.text as NSString).length || x.selEnd > x.selStart { selStart = x.selStart; selEnd = x.selEnd }
        }
        return Completion(label: label.trimmingCharacters(in: .whitespaces), detail: o["detail"]?.string, insertText: text,
                          kind: o["kind"]?.int ?? 1, sortText: o["sortText"]?.string, filterText: o["filterText"]?.string,
                          editStart: LspClient.position(range?["start"]), editEnd: LspClient.position(range?["end"]),
                          documentation: o["documentation"].flatMap(LspClient.markup),
                          additionalEdits: (o["additionalTextEdits"]?.array ?? []).compactMap(toEdit),
                          selStart: selStart, selEnd: selEnd, raw: o)
    }

    static func pathToUri(_ path: String) -> String {
        var allowed = CharacterSet.urlPathAllowed
        allowed.remove(charactersIn: "?#")
        return "file://" + (path.addingPercentEncoding(withAllowedCharacters: allowed) ?? path)
    }

    static func uriToPath(_ uri: String) -> String {
        let p = uri.hasPrefix("file://") ? String(uri.dropFirst(7)) : uri
        return p.removingPercentEncoding ?? p
    }

    static func markup(_ e: JSON) -> String? {
        switch e {
        case .string(let s): return s
        case .array(let a): return a.compactMap(markup).joined(separator: "\n\n")
        case .object(let o): return o["value"]?.string
        default: return nil
        }
    }
}

extension Array {
    subscript(safe i: Int) -> Element? { indices.contains(i) ? self[i] : nil }
}
