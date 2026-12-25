import Foundation

/// LSP snippets (`read_line(${1:buf})$0`) as plain text plus where the cursor goes: the first tab stop (its
/// placeholder selected, so typing replaces it), else `$0`, else the end. A port of Snippet.kt. Offsets are in
/// UTF-16 units (NSString), like the editor's.
enum Snippet {
    struct Expanded { var text: String; var selStart: Int; var selEnd: Int }

    static func expand(_ snippet: String) -> Expanded {
        var p = Parser(s: Array(snippet))
        p.parse(stopAtBrace: false)
        let text = p.out
        let n = (text as NSString).length
        let first = p.stops.filter { $0.key > 0 }.min { $0.key < $1.key }?.value
        let sel = first ?? p.stops[0] ?? (n, n)
        return Expanded(text: text, selStart: sel.0, selEnd: sel.1)
    }

    private struct Parser {
        let s: [Character]
        var out = ""
        var stops: [Int: (Int, Int)] = [:]
        var i = 0
        var len: Int { (out as NSString).length }

        mutating func parse(stopAtBrace: Bool) {
            while i < s.count {
                let c = s[i]
                if c == "\\", i + 1 < s.count, "$}\\,|".contains(s[i + 1]) { out.append(s[i + 1]); i += 2 }
                else if c == "}", stopAtBrace { i += 1; return }
                else if c == "$", i + 1 < s.count, s[i + 1].isNumber {
                    var j = i + 1; while j < s.count, s[j].isNumber { j += 1 }
                    stop(Int(String(s[(i + 1)..<j])) ?? 0, len, len); i = j
                } else if c == "$", i + 1 < s.count, s[i + 1] == "{" { braced() }
                else if c == "$", i + 1 < s.count, s[i + 1].isLetter || s[i + 1] == "_" {
                    var j = i + 1; while j < s.count, s[j].isLetter || s[j].isNumber || s[j] == "_" { j += 1 }
                    i = j
                } else { out.append(c); i += 1 }
            }
        }

        mutating func braced() {
            var j = i + 2
            if j < s.count, s[j].isNumber {
                while j < s.count, s[j].isNumber { j += 1 }
                let n = Int(String(s[(i + 2)..<j])) ?? 0
                let next: Character? = j < s.count ? s[j] : nil
                if next == "}" { stop(n, len, len); i = j + 1 }
                else if next == ":" { let start = len; i = j + 1; parse(stopAtBrace: true); stop(n, start, len) }
                else if next == "|" {
                    var end = j + 1
                    while end + 1 < s.count, !(s[end] == "|" && s[end + 1] == "}") { end += 1 }
                    let first = choices(String(s[(j + 1)..<min(end, s.count)])).first ?? ""
                    let start = len; out += first; stop(n, start, len)
                    i = min(s.count, end + 2)
                } else { out.append(s[i]); i += 1 }
            } else {
                while j < s.count, s[j].isLetter || s[j].isNumber || s[j] == "_" { j += 1 }
                let next: Character? = j < s.count ? s[j] : nil
                if next == "}" { i = j + 1 }
                else if next == ":" { i = j + 1; parse(stopAtBrace: true) }
                else { out.append(s[i]); i += 1 }
            }
        }

        mutating func stop(_ n: Int, _ a: Int, _ b: Int) { if stops[n] == nil { stops[n] = (a, b) } }

        func choices(_ t: String) -> [String] {
            var res: [String] = [], cur = "", k = t.startIndex
            while k < t.endIndex {
                let c = t[k]
                if c == "\\", t.index(after: k) < t.endIndex { cur.append(t[t.index(after: k)]); k = t.index(k, offsetBy: 2); continue }
                if c == "," { res.append(cur); cur = "" } else { cur.append(c) }
                k = t.index(after: k)
            }
            res.append(cur)
            return res
        }
    }
}

/// Which completion items fit what was typed (port of CompletionFilter.kt): starts with it (same case first),
/// or the typed letters are the starts of its parts in order (`pl` → `print_line`, `gSN` → `getSimpleName`).
enum CompletionFilter {
    static func filter(_ items: [Completion], typed: String, max: Int = 100, afterTrigger: Bool = false) -> [Completion] {
        var seen = Set<String>()
        func fresh(_ c: Completion) -> Bool { seen.insert(c.label + "\u{1}" + c.insertText).inserted }
        if typed.isEmpty {
            guard afterTrigger else { return [] }
            let sorted = items.sorted(by: serverOrder)
            return Array(sorted.filter(fresh).prefix(max))
        }
        var scored: [(Int, Completion)] = []
        for c in items {
            let w = (c.filterText?.isEmpty == false ? c.filterText! : c.label)
            if let sc = score(w, typed) { scored.append((sc, c)) }
        }
        scored.sort { a, b in
            if a.0 != b.0 { return a.0 < b.0 }
            return serverOrder(a.1, b.1)
        }
        return Array(scored.map { $0.1 }.filter(fresh).prefix(max))
    }

    private static func serverOrder(_ a: Completion, _ b: Completion) -> Bool {
        let sa = a.sortText ?? "~", sb = b.sortText ?? "~"
        if sa != sb { return sa < sb }
        if a.label.count != b.label.count { return a.label.count < b.label.count }
        return a.label < b.label
    }

    static func score(_ word: String, _ typed: String) -> Int? {
        if word.hasPrefix(typed) { return 0 }
        if word.lowercased().hasPrefix(typed.lowercased()) { return 1 }
        return byParts(Array(word), Array(typed)) ? 2 : nil
    }

    private static func byParts(_ w: [Character], _ t: [Character]) -> Bool {
        guard let f = w.first, let tf = t.first, f.lowercased() == tf.lowercased() else { return false }
        var k = 1
        for ch in t.dropFirst() {
            if k < w.count, w[k].lowercased() == ch.lowercased() { k += 1; continue }
            var j = k
            while j < w.count, !(isPartStart(w, j) && w[j].lowercased() == ch.lowercased()) { j += 1 }
            if j >= w.count { return false }
            k = j + 1
        }
        return true
    }

    private static func isPartStart(_ w: [Character], _ i: Int) -> Bool {
        (w[i].isUppercase && !w[i - 1].isUppercase) || "_-.".contains(w[i - 1])
    }
}
