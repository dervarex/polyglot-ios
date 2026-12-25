import Foundation

enum Severity: Int, Codable, Comparable {
    case error, warning, info
    static func < (a: Severity, b: Severity) -> Bool { a.rawValue < b.rawValue }
}

/// One compiler / runtime error or warning (from build output or the language server).
struct Problem: Identifiable, Hashable {
    var file: String
    /// 1-based; 0 = unknown.
    var line: Int
    var column: Int
    var severity: Severity
    var message: String
    var outputLine = -1
    var endLine = 0
    var endColumn = 0
    var source = ""
    var id: String { "\(file):\(line):\(column):\(message)" }
}

/// Finds errors in compiler / interpreter output: a port of polyglot/core/.../Problems.kt (same parser names,
/// listed in language.json "errors").
enum Problems {
    typealias Parser = (_ lines: [String], _ out: inout [Problem]) -> Void

    static func parse(_ output: String, parsers: [String]) -> [Problem] {
        let lines = output.replacingOccurrences(of: "\r\n", with: "\n").replacingOccurrences(of: "\r", with: "\n")
            .components(separatedBy: "\n").map(stripAnsi)
        var out: [Problem] = []
        for p in parsers {
            if p.hasPrefix("re:") { custom(lines, String(p.dropFirst(3)), &out) }
            else if let f = table[p] { f(lines, &out) }
        }
        var seen = Set<String>()
        return out.filter { seen.insert("\($0.file.hasPrefix("./") ? String($0.file.dropFirst(2)) : $0.file):\($0.line):\($0.column):\($0.message.trimmingCharacters(in: .whitespaces))").inserted }
            .sorted { ($0.outputLine, $0.line) < ($1.outputLine, $1.line) }
    }

    private static let ansi = try! NSRegularExpression(pattern: "\u{1B}\\[[0-?]*[ -/]*[@-~]|\u{1B}\\][^\u{07}]*\u{07}")
    static func stripAnsi(_ s: String) -> String {
        guard s.contains("\u{1B}") else { return s }
        return ansi.stringByReplacingMatches(in: s, range: NSRange(s.startIndex..., in: s), withTemplate: "")
    }

    static func sev(_ s: String?) -> Severity {
        guard let s = s?.lowercased() else { return .error }
        if s.contains("warn") { return .warning }
        if s.contains("note") || s.contains("info") || s.contains("hint") { return .info }
        return .error
    }

    /// Groups of the first match (empty strings for groups that did not take part).
    static func match(_ re: NSRegularExpression, _ s: String) -> [String]? {
        guard let m = re.firstMatch(in: s, range: NSRange(s.startIndex..., in: s)) else { return nil }
        return (0..<m.numberOfRanges).map { i in Range(m.range(at: i), in: s).map { String(s[$0]) } ?? "" }
    }

    private static func custom(_ lines: [String], _ pattern: String, _ out: inout [Problem]) {
        guard let re = try? NSRegularExpression(pattern: pattern) else { return }
        for (i, l) in lines.enumerated() {
            guard let m = re.firstMatch(in: l, range: NSRange(l.startIndex..., in: l)) else { continue }
            func g(_ n: String) -> String? { let r = m.range(withName: n); return r.location == NSNotFound ? nil : Range(r, in: l).map { String(l[$0]) } }
            out.append(Problem(file: g("file") ?? "", line: Int(g("line") ?? "") ?? 0, column: Int(g("col") ?? "") ?? 0,
                               severity: sev(g("sev")), message: g("msg") ?? l.trimmingCharacters(in: .whitespaces), outputLine: i))
        }
    }

    private static func lineRule(_ re: NSRegularExpression, file: Int, line: Int, col: Int, sevG: Int, msg: Int) -> Parser {
        return { lines, out in
            for (i, l) in lines.enumerated() {
                guard let g = match(re, l) else { continue }
                out.append(Problem(file: g[file].trimmingCharacters(in: .whitespaces), line: Int(g[line]) ?? 0,
                                   column: col > 0 ? Int(g[col]) ?? 0 : 0, severity: sev(sevG > 0 ? g[sevG] : nil),
                                   message: g[msg].trimmingCharacters(in: .whitespaces), outputLine: i))
            }
        }
    }

    private static func re(_ p: String) -> NSRegularExpression { try! NSRegularExpression(pattern: p) }
    static let gcc = re(#"^(?:In file included from )?([^\s:][^:]*?):(\d+):(?:(\d+):)?\s*(fatal error|error|warning|note|Error|Warning|Fatal Error|Note)(?:\[[^\]]*\])?:\s*(.*)$"#)
    static let loc = re(#"^\s*(\.{0,2}/?[^\s:]+\.[A-Za-z]\w*):(\d+):(?:(\d+):)?\s+(.+)$"#)
    static let rustHead = re(#"^(error|warning)(\[\w+\])?: (.+)$"#)
    static let rustLoc = re(#"^\s*--> (.+?):(\d+):(\d+)$"#)
    static let pyLoc = re(#"^\s*File "(.+?)", line (\d+)"#)
    static let pyErr = re(#"^(\w*(?:Error|Exception|Warning|Exit|Interrupt|Group)\w*)(?::\s*(.*))?$"#)
    static let nodeSyntaxLoc = re(#"^(/.+?\.[cm]?[jt]sx?):(\d+)$"#)
    static let nodeErr = re(#"^(?:Uncaught )?(\w*Error|Error|\w+Exception)(?: \[\w+\])?(?::\s*(.*))?$"#)
    static let nodeFrame = re(#"^\s+at (?:.*?\()?((?:file://)?/[^():]+?):(\d+):(\d+)\)?$"#)
    static let tsc1 = re(#"^(.+?)\((\d+),(\d+)\): (error|warning) (TS\d+): (.*)$"#)
    static let tsc2 = re(#"^(.+?):(\d+):(\d+) - (error|warning) (TS\d+): (.*)$"#)
    static let msbuild = re(#"^\s*(.+?)\((\d+),(\d+)(?:,\d+,\d+)?\): (error|warning) ([A-Z]+\d+): (.*?)(?: \[[^\]]+\])?$"#)
    static let maven = re(#"^\[(ERROR|WARNING)\] (?:COMPILATION ERROR :\s*)?(/.+?):\[(\d+),(\d+)\] (.*)$"#)
    static let gradleKt = re(#"^([ew]): (?:file://)?(/.+?):(\d+):(\d+) (.*)$"#)
    static let javaExc = re(#"^(?:Exception in thread "[^"]*" )?([\w.$]+(?:Exception|Error))(?::\s*(.*))?$"#)
    static let javaFrame = re(#"^\s+at [\w.$<>/]+\(([\w$-]+\.(?:java|kt|scala|groovy)):(\d+)\)$"#)
    static let bash = re(#"^(.+?): line (\d+): (.*)$"#)
    static let goPanic = re(#"^\t(/.+?\.go):(\d+)(?: \+0x[0-9a-f]+)?$"#)

    private static func joined(_ a: String, _ b: String) -> String { b.isEmpty ? a : "\(a): \(b)" }

    static let table: [String: Parser] = [
        "gcc": lineRule(gcc, file: 1, line: 2, col: 3, sevG: 4, msg: 5),
        "loc": { lines, out in
            for (i, l) in lines.enumerated() {
                guard let g = match(loc, l), match(gcc, l) == nil else { continue }
                out.append(Problem(file: g[1], line: Int(g[2]) ?? 0, column: Int(g[3]) ?? 0,
                                   severity: g[4].lowercased().hasPrefix("warning") ? .warning : .error, message: g[4], outputLine: i))
            }
        },
        "rust": { lines, out in
            for i in lines.indices {
                guard let h = match(rustHead, lines[i]) else { continue }
                for j in (i + 1)..<min(i + 5, lines.count) {
                    guard let l = match(rustLoc, lines[j]) else { continue }
                    out.append(Problem(file: l[1], line: Int(l[2]) ?? 0, column: Int(l[3]) ?? 0, severity: sev(h[1]),
                                       message: h[3] + (h[2].isEmpty ? "" : " \(h[2])"), outputLine: i))
                    break
                }
            }
        },
        "python": { lines, out in
            var last: [String]? = nil, lastUser: [String]? = nil
            for (i, l) in lines.enumerated() {
                if let m = match(pyLoc, l) {
                    last = m
                    if !m[1].hasPrefix("/usr/") && !m[1].hasPrefix("<frozen") { lastUser = m }
                    continue
                }
                if let e = match(pyErr, l), let at = lastUser ?? last {
                    out.append(Problem(file: at[1], line: Int(at[2]) ?? 0, column: 0, severity: e[1].hasSuffix("Warning") ? .warning : .error,
                                       message: joined(e[1], e[2]), outputLine: i))
                    last = nil; lastUser = nil
                }
            }
        },
        "node": { lines, out in
            for i in lines.indices {
                if let s = match(nodeSyntaxLoc, lines[i]) {
                    for j in (i + 1)..<min(i + 7, lines.count) {
                        guard let e = match(nodeErr, lines[j]) else { continue }
                        var col = 0
                        for k in (i + 1)...j {
                            let t = lines[k].trimmingCharacters(in: .whitespaces)
                            if !t.isEmpty, t.allSatisfy({ $0 == "^" }), let idx = lines[k].firstIndex(of: "^") {
                                col = lines[k].distance(from: lines[k].startIndex, to: idx) + 1; break
                            }
                        }
                        out.append(Problem(file: s[1], line: Int(s[2]) ?? 0, column: col, severity: .error, message: joined(e[1], e[2]), outputLine: i))
                        break
                    }
                    continue
                }
                guard let e = match(nodeErr, lines[i]) else { continue }
                if i > 0, lines[max(0, i - 6)..<i].contains(where: { match(nodeSyntaxLoc, $0) != nil }) { continue }
                for j in (i + 1)..<min(i + 16, lines.count) {
                    guard let f = match(nodeFrame, lines[j]) else { continue }
                    let file = f[1].hasPrefix("file://") ? String(f[1].dropFirst(7)) : f[1]
                    if file.contains("/node_modules/") || file.hasPrefix("/usr/") { continue }
                    out.append(Problem(file: file, line: Int(f[2]) ?? 0, column: Int(f[3]) ?? 0, severity: .error, message: joined(e[1], e[2]), outputLine: i))
                    break
                }
            }
        },
        "tsc": { lines, out in
            lineRule(tsc1, file: 1, line: 2, col: 3, sevG: 4, msg: 6)(lines, &out)
            lineRule(tsc2, file: 1, line: 2, col: 3, sevG: 4, msg: 6)(lines, &out)
        },
        "msbuild": lineRule(msbuild, file: 1, line: 2, col: 3, sevG: 4, msg: 6),
        "maven": lineRule(maven, file: 2, line: 3, col: 4, sevG: 1, msg: 5),
        "gradle": lineRule(gradleKt, file: 2, line: 3, col: 4, sevG: 1, msg: 5),
        "javarun": { lines, out in
            for i in lines.indices {
                guard let e = match(javaExc, lines[i]) else { continue }
                for j in (i + 1)..<min(i + 31, lines.count) {
                    guard let f = match(javaFrame, lines[j]) else { continue }
                    let cls = e[1].split(separator: ".").last.map(String.init) ?? e[1]
                    out.append(Problem(file: f[1], line: Int(f[2]) ?? 0, column: 0, severity: .error, message: joined(cls, e[2]), outputLine: i))
                    break
                }
            }
        },
        "bash": lineRule(bash, file: 1, line: 2, col: 0, sevG: 0, msg: 3),
        "go": { lines, out in
            for (i, l) in lines.enumerated() where l.hasPrefix("panic:") {
                for j in (i + 1)..<min(i + 31, lines.count) {
                    guard let f = match(goPanic, lines[j]), !f[1].contains("/go/src/"), !f[1].hasPrefix("/usr/") else { continue }
                    out.append(Problem(file: f[1], line: Int(f[2]) ?? 0, column: 0, severity: .error, message: String(l.dropFirst(7)), outputLine: i))
                    break
                }
            }
        },
    ]
}
