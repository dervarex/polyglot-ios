import SwiftUI
import UIKit
import Runestone
import TreeSitterBashRunestone
import TreeSitterCRunestone
import TreeSitterCPPRunestone
import TreeSitterCSharpRunestone
import TreeSitterCSSRunestone
import TreeSitterCMakeRunestone
import TreeSitterGoRunestone
import TreeSitterHTMLRunestone
import TreeSitterJavaRunestone
import TreeSitterJavaScriptRunestone
import TreeSitterJSONRunestone
import TreeSitterMarkdownRunestone
import TreeSitterPythonRunestone
import TreeSitterRustRunestone
import TreeSitterTOMLRunestone
import TreeSitterTSXRunestone
import TreeSitterTypeScriptRunestone
import TreeSitterYAMLRunestone

/// Syntax grammar for a file name (tree-sitter, from TreeSitterLanguages).
enum Grammar {
    static func of(_ name: String) -> TreeSitterLanguage? {
        let lower = name.lowercased()
        if lower == "cmakelists.txt" || lower.hasSuffix(".cmake") { return .cmake }
        if lower == "makefile" || lower == ".bashrc" || lower == ".profile" { return .bash }
        switch (lower as NSString).pathExtension {
        case "rs": return .rust
        case "py", "pyi": return .python
        case "js", "mjs", "cjs": return .javaScript
        case "jsx", "tsx": return .tsx
        case "ts", "mts", "cts": return .typeScript
        case "sh", "bash", "zsh": return .bash
        case "c", "h": return .c
        case "cpp", "cc", "cxx", "hpp", "hh", "hxx", "ino": return .cpp
        case "go": return .go
        case "java", "gradle", "kts": return .java
        case "cs", "csx": return .cSharp
        case "json", "jsonc": return .json
        case "toml", "lock": return .toml
        case "md", "markdown": return .markdown
        case "yml", "yaml": return .yaml
        case "html", "htm": return .html
        case "css": return .css
        default: return nil
        }
    }
}

/// Colors that follow light and dark mode; the font size comes from the settings.
final class EditorTheme: Runestone.Theme {
    let font: UIFont
    let lineNumberFont: UIFont
    init(size: CGFloat) {
        font = .monospacedSystemFont(ofSize: size, weight: .regular)
        lineNumberFont = .monospacedDigitSystemFont(ofSize: size * 0.85, weight: .regular)
    }
    private static func c(_ light: UInt32, _ dark: UInt32) -> UIColor {
        UIColor { $0.userInterfaceStyle == .dark ? UIColor(hex: dark) : UIColor(hex: light) }
    }
    let textColor = EditorTheme.c(0x1F2328, 0xE6EDF3)
    let gutterBackgroundColor = UIColor.clear
    let gutterHairlineColor = UIColor.clear
    let lineNumberColor = EditorTheme.c(0x9AA1A9, 0x5C6670)
    let selectedLineBackgroundColor = EditorTheme.c(0xF2F4F7, 0x1F242C).withAlphaComponent(0.8)
    let selectedLinesLineNumberColor = EditorTheme.c(0x1F2328, 0xE6EDF3)
    let selectedLinesGutterBackgroundColor = UIColor.clear
    let invisibleCharactersColor = EditorTheme.c(0xC8CDD3, 0x3B434C)
    let pageGuideHairlineColor = EditorTheme.c(0xE3E6EA, 0x2A3038)
    let pageGuideBackgroundColor = UIColor.clear
    let markedTextBackgroundColor = UIColor.systemBlue.withAlphaComponent(0.2)

    func textColor(for highlightName: String) -> UIColor? {
        let base = highlightName.split(separator: ".").first.map(String.init) ?? highlightName
        switch base {
        case "comment": return EditorTheme.c(0x6E7781, 0x7D8590)
        case "keyword", "include", "conditional", "repeat", "exception", "storageclass": return EditorTheme.c(0xCF222E, 0xFF7B72)
        case "string", "character": return EditorTheme.c(0x0A3069, 0xA5D6FF)
        case "number", "float", "boolean", "constant": return EditorTheme.c(0x0550AE, 0x79C0FF)
        case "function", "method": return EditorTheme.c(0x8250DF, 0xD2A8FF)
        case "type", "constructor", "namespace", "module": return EditorTheme.c(0x953800, 0xFFA657)
        case "property", "field", "attribute", "label": return EditorTheme.c(0x116329, 0x7EE787)
        case "operator", "punctuation": return EditorTheme.c(0x57606A, 0x8B949E)
        case "variable": return highlightName == "variable.builtin" ? EditorTheme.c(0x0550AE, 0x79C0FF) : nil
        case "tag": return EditorTheme.c(0x116329, 0x7EE787)
        default: return nil
        }
    }
    func fontTraits(for highlightName: String) -> FontTraits {
        highlightName.hasPrefix("keyword") ? .bold : []
    }
}

extension UIColor {
    convenience init(hex: UInt32) {
        self.init(red: CGFloat((hex >> 16) & 0xFF) / 255, green: CGFloat((hex >> 8) & 0xFF) / 255, blue: CGFloat(hex & 0xFF) / 255, alpha: 1)
    }
}

struct Pair: CharacterPair { let leading: String; let trailing: String }

/// Runestone's text view with the editor's keyboard commands (the completion list's keys while it shows).
final class CodeTextView: TextView {
    weak var controller: EditorController?

    override var keyCommands: [UIKeyCommand]? {
        var cmds: [UIKeyCommand] = []
        if let c = controller, c.completionsShown {
            for (input, sel) in [(UIKeyCommand.inputUpArrow, #selector(completionUp)), (UIKeyCommand.inputDownArrow, #selector(completionDown)),
                                 ("\r", #selector(completionAccept)), ("\t", #selector(completionAccept)), (UIKeyCommand.inputEscape, #selector(completionDismiss))] {
                let k = UIKeyCommand(input: input, modifierFlags: [], action: sel)
                k.wantsPriorityOverSystemBehavior = true
                cmds.append(k)
            }
        }
        let ctrlSpace = UIKeyCommand(input: " ", modifierFlags: .control, action: #selector(completionOpen))
        ctrlSpace.wantsPriorityOverSystemBehavior = true
        cmds.append(ctrlSpace)
        return cmds + (super.keyCommands ?? [])
    }

    @objc func completionUp() { controller?.moveCompletion(-1) }
    @objc func completionDown() { controller?.moveCompletion(1) }
    @objc func completionAccept() { controller?.acceptCompletion() }
    @objc func completionDismiss() { controller?.hideCompletions() }
    @objc func completionOpen() { controller?.requestCompletions(trigger: nil, manual: true) }
}

/// Connects a CodeTextView with the open document, the language server and the menu commands.
@MainActor @Observable
final class EditorController: NSObject, TextViewDelegate {
    @ObservationIgnored let textView = CodeTextView()
    @ObservationIgnored weak var workspace: Workspace?
    @ObservationIgnored private(set) var document: Document?
    @ObservationIgnored private var lastTyped = ""
    @ObservationIgnored private var completionTask: Task<Void, Never>?
    @ObservationIgnored private var allCompletions: [Completion] = []
    @ObservationIgnored private var afterTrigger = false
    @ObservationIgnored private var fontSize: CGFloat = 15

    var completions: [Completion] = []
    var selected = 0
    var anchor: CGRect = .zero          // caret, in the editor's coordinates
    var info: String?                   // hover text / signature, shown in a bubble
    var lineProblem: Problem?           // a problem on the cursor's line
    var cursorText = "1:1"

    var completionsShown: Bool { !completions.isEmpty }

    override init() {
        super.init()
        textView.controller = self
        textView.editorDelegate = self
        textView.backgroundColor = .clear
        textView.showLineNumbers = true
        textView.lineSelectionDisplayType = .line
        textView.isFindInteractionEnabled = true
        textView.autocorrectionType = .no
        textView.autocapitalizationType = .none
        textView.smartQuotesType = .no
        textView.smartDashesType = .no
        textView.smartInsertDeleteType = .no
        textView.spellCheckingType = .no
        textView.keyboardType = .asciiCapable
        textView.alwaysBounceVertical = true
        textView.verticalOverscrollFactor = 0.4
        textView.textContainerInset = UIEdgeInsets(top: 12, left: 4, bottom: 12, right: 16)
        textView.gutterLeadingPadding = 12
        textView.gutterTrailingPadding = 10
        textView.characterPairs = [Pair(leading: "(", trailing: ")"), Pair(leading: "[", trailing: "]"), Pair(leading: "{", trailing: "}"),
                                   Pair(leading: "\"", trailing: "\""), Pair(leading: "'", trailing: "'"), Pair(leading: "`", trailing: "`")]
        textView.characterPairTrailingComponentDeletionMode = .immediatelyFollowingLeadingComponent
    }

    func apply(settings s: EditorSettings) {
        textView.isLineWrappingEnabled = s.wrapLines
        textView.showTabs = s.showInvisibles
        textView.showSpaces = s.showInvisibles
        textView.indentStrategy = .space(length: s.tabWidth)
        if CGFloat(s.fontSize) != fontSize {
            fontSize = CGFloat(s.fontSize)
            textView.theme = EditorTheme(size: fontSize)
        }
    }

    /// Shows `d` (its text, grammar, problems), keeping what is typed in the document.
    func show(_ d: Document?, workspace: Workspace) {
        self.workspace = workspace
        if d !== document {
            document = d
            hideCompletions()
            let theme = EditorTheme(size: fontSize)
            if let d, let g = Grammar.of(d.name) {
                textView.setState(TextViewState(text: d.text, theme: theme, language: g))
            } else {
                textView.setState(TextViewState(text: d?.text ?? "", theme: theme))
            }
            textView.isEditable = d != nil
            if d?.name == "Makefile" || d?.name.hasSuffix(".go") == true { textView.indentStrategy = .tab(length: 4) }
            else { textView.indentStrategy = .space(length: workspace.app.settings.tabWidth) }
        } else if let d, d.text != textView.text {
            textView.text = d.text   // (changed elsewhere: a format, an edit from the language server)
        }
        showProblems()
        if let d, let (line, col) = d.reveal {
            d.reveal = nil
            reveal(line: line, column: col)
        }
    }

    func reveal(line: Int, column: Int) {
        _ = textView.goToLine(max(0, line - 1))
        if let start = offset(line: line - 1, utf16Column: max(0, column - 1)) {
            textView.selectedRange = NSRange(location: start, length: 0)
        }
        _ = textView.becomeFirstResponder()
    }

    // ---- positions (0-based lines, UTF-16 columns, as the language server counts)

    private var lineStarts: [Int] {
        let s = textView.text as NSString
        var starts = [0]
        var i = 0
        let n = s.length
        while i < n {
            let r = s.range(of: "\n", options: .literal, range: NSRange(location: i, length: n - i))
            if r.location == NSNotFound { break }
            starts.append(r.location + 1)
            i = r.location + 1
        }
        return starts
    }

    func offset(line: Int, utf16Column: Int) -> Int? {
        let starts = lineStarts
        guard line >= 0, line < starts.count else { return nil }
        let end = line + 1 < starts.count ? starts[line + 1] - 1 : (textView.text as NSString).length
        return min(starts[line] + utf16Column, end)
    }

    func position(of offset: Int) -> (line: Int, column: Int) {
        let starts = lineStarts
        var lo = 0, hi = starts.count - 1
        while lo < hi { let mid = (lo + hi + 1) / 2; if starts[mid] <= offset { lo = mid } else { hi = mid - 1 } }
        return (lo, offset - starts[lo])
    }

    private func range(_ p: Problem) -> NSRange? {
        guard let start = offset(line: p.line - 1, utf16Column: max(0, p.column - 1)) else { return nil }
        var end = start
        if p.endLine > 0, let e = offset(line: p.endLine - 1, utf16Column: max(0, p.endColumn - 1)), e > start { end = e }
        if end == start {   // a point: the word there, or one character
            let s = textView.text as NSString
            while end < s.length, let u = UnicodeScalar(s.character(at: end)), CharacterSet.alphanumerics.contains(u) || u == "_" { end += 1 }
            if end == start { end = min(s.length, start + 1) }
        }
        return NSRange(location: start, length: end - start)
    }

    func showProblems() {
        guard let d = document, let w = workspace else { textView.highlightedRanges = []; return }
        let ps = w.problems.filter { $0.file == d.path }
        textView.highlightedRanges = ps.compactMap { p in
            range(p).map { HighlightedRange(range: $0, color: (p.severity == .error ? UIColor.systemRed : p.severity == .warning ? .systemOrange : .systemBlue).withAlphaComponent(0.22), cornerRadius: 3) }
        }
        updateCursorInfo()
    }

    private func updateCursorInfo() {
        let pos = position(of: textView.selectedRange.location)
        cursorText = "\(pos.line + 1):\(pos.column + 1)"
        guard let d = document, let w = workspace else { lineProblem = nil; return }
        lineProblem = w.problems.filter { $0.file == d.path && $0.line == pos.line + 1 }.max { $0.severity < $1.severity }
    }

    // ---- TextViewDelegate

    nonisolated func textView(_ textView: TextView, shouldChangeTextIn range: NSRange, replacementText text: String) -> Bool {
        MainActor.assumeIsolated { lastTyped = text }
        return true
    }

    nonisolated func textViewDidChange(_ textView: TextView) {
        MainActor.assumeIsolated { changed() }
    }

    nonisolated func textViewDidChangeSelection(_ textView: TextView) {
        MainActor.assumeIsolated {
            updateCursorInfo()
            if completionsShown, lastTyped.isEmpty { hideCompletions() }
            lastTyped = ""
        }
    }

    private func changed() {
        guard let d = document, let w = workspace else { return }
        w.edited(d, text: textView.text)
        let typed = lastTyped
        lastTyped = ""
        info = nil
        guard w.app.settings.completions, let lsp = w.lsp else { return }
        if typed.count == 1, lsp.triggerCharacters.contains(typed) {
            requestCompletions(trigger: typed, manual: false)
        } else if typed.count == 1, let ch = typed.unicodeScalars.first, CharacterSet.alphanumerics.contains(ch) || ch == "_" {
            if completionsShown || !allCompletions.isEmpty { refilter() }
            if !completionsShown { requestCompletions(trigger: nil, manual: false) }
        } else {
            hideCompletions()
        }
    }

    // ---- completions

    /// The identifier characters before the cursor.
    private var prefix: String {
        let s = textView.text as NSString
        var i = textView.selectedRange.location
        while i > 0, let u = UnicodeScalar(s.character(at: i - 1)), CharacterSet.alphanumerics.contains(u) || u == "_" { i -= 1 }
        return s.substring(with: NSRange(location: i, length: textView.selectedRange.location - i))
    }

    func requestCompletions(trigger: String?, manual: Bool) {
        guard let w = workspace, let d = document, let lsp = w.lsp else { return }
        completionTask?.cancel()
        let pos = position(of: textView.selectedRange.location)
        let path = w.guestPath(d.path)
        let text = textView.text
        completionTask = Task {
            try? await Task.sleep(nanoseconds: manual || trigger != nil ? 30_000_000 : 120_000_000)
            guard !Task.isCancelled else { return }
            lsp.didChange(path, text: text, version: d.version)   // (the server must see what was just typed)
            guard let items = try? await lsp.completion(path, line: pos.line, column: pos.column, trigger: trigger), !Task.isCancelled else { return }
            allCompletions = items
            afterTrigger = trigger != nil || manual
            refilter()
        }
    }

    private func refilter() {
        let list = CompletionFilter.filter(allCompletions, typed: prefix, max: 80, afterTrigger: afterTrigger)
        completions = list
        selected = 0
        if list.isEmpty { return }
        if let pos = textView.selectedTextRange?.end, let input = textView.subviews.first(where: { $0 is UITextInput }) {
            anchor = input.convert(textView.caretRect(for: pos), to: textView.superview ?? textView)
        }
    }

    func moveCompletion(_ by: Int) {
        guard !completions.isEmpty else { return }
        selected = (selected + by + completions.count) % completions.count
    }

    func hideCompletions() {
        completionTask?.cancel()
        completions = []
        allCompletions = []
        afterTrigger = false
    }

    func acceptCompletion(_ index: Int? = nil) {
        guard let w = workspace, let d = document else { return }
        let i = index ?? selected
        guard completions.indices.contains(i) else { return }
        let c = completions[i]
        hideCompletions()
        let cursor = textView.selectedRange.location
        var start = cursor - (prefix as NSString).length
        var end = cursor
        if let es = c.editStart, let s = offset(line: es.line, utf16Column: es.character) {
            start = min(s, cursor)
            if let ee = c.editEnd, let e = offset(line: ee.line, utf16Column: ee.character), e >= cursor { end = e }
        }
        textView.replace(NSRange(location: start, length: end - start), withText: c.insertText)
        if c.selStart >= 0 {
            textView.selectedRange = NSRange(location: start + c.selStart, length: max(0, c.selEnd - c.selStart))
        }
        changed()
        guard let lsp = w.lsp else { return }
        Task {
            let edits = await lsp.additionalEdits(c)
            guard !edits.isEmpty, document === d else { return }
            apply(edits)
        }
    }

    /// Text edits from the language server (from the end, so earlier offsets stay right).
    func apply(_ edits: [TextEdit]) {
        let sorted = edits.sorted { ($0.start.line, $0.start.character) > ($1.start.line, $1.start.character) }
        let sel = textView.selectedRange
        var shift = 0
        for e in sorted {
            guard let s = offset(line: e.start.line, utf16Column: e.start.character), let t = offset(line: e.end.line, utf16Column: e.end.character) else { continue }
            textView.replace(NSRange(location: s, length: max(0, t - s)), withText: e.text)
            if s <= sel.location { shift += (e.text as NSString).length - (t - s) }
        }
        textView.selectedRange = NSRange(location: max(0, sel.location + shift), length: 0)
        changed()
    }

    // ---- commands

    private func selectedLines() -> NSRange {
        let s = textView.text as NSString
        return s.lineRange(for: textView.selectedRange)
    }

    func toggleComment() {
        let hashLanguages: Set<String> = ["py", "sh", "bash", "toml", "yml", "yaml", "cmake", "txt"]
        let fileUsesHash = document.map { hashLanguages.contains(($0.name as NSString).pathExtension.lowercased()) || $0.name == "Makefile" } ?? false
        let ownFile = document?.language?.id == workspace?.language?.id
        let prefix: String = (ownFile ? workspace?.language?.spec.comment : nil) ?? (fileUsesHash ? "#" : "//")
        let s = textView.text as NSString
        let r = selectedLines()
        let lines = s.substring(with: r).components(separatedBy: "\n")
        let body = lines.last == "" ? Array(lines.dropLast()) : lines
        let nonEmpty = body.filter { !$0.trimmingCharacters(in: .whitespaces).isEmpty }
        let allCommented = !nonEmpty.isEmpty && nonEmpty.allSatisfy { $0.trimmingCharacters(in: .whitespaces).hasPrefix(prefix) }
        let indent = nonEmpty.map { $0.prefix { $0 == " " || $0 == "\t" }.count }.min() ?? 0
        let out = body.map { line -> String in
            if line.trimmingCharacters(in: .whitespaces).isEmpty { return line }
            if allCommented {
                guard let range = line.range(of: prefix) else { return line }
                var l = line
                l.removeSubrange(range)
                if l[range.lowerBound...].hasPrefix(" ") { l.remove(at: range.lowerBound) }
                return l
            }
            let i = line.index(line.startIndex, offsetBy: indent)
            return String(line[..<i]) + prefix + " " + String(line[i...])
        }
        let text = out.joined(separator: "\n") + (lines.last == "" ? "\n" : "")
        textView.replace(r, withText: text)
        textView.selectedRange = NSRange(location: r.location, length: (text as NSString).length - (lines.last == "" ? 1 : 0))
        changed()
    }

    func indent() { textView.shiftRight(); changed() }
    func outdent() { textView.shiftLeft(); changed() }
    func moveUp() { textView.moveSelectedLinesUp(); changed() }
    func moveDown() { textView.moveSelectedLinesDown(); changed() }

    func goTo(line: Int) { reveal(line: line, column: 1) }

    func duplicateLine() {
        let r = selectedLines()
        let s = (textView.text as NSString).substring(with: r)
        let add = s.hasSuffix("\n") ? s : "\n" + s
        textView.replace(NSRange(location: r.location + r.length, length: 0), withText: add)
        changed()
    }

    func showInfo() {
        guard let w = workspace, let d = document, let lsp = w.lsp else { return }
        let pos = position(of: textView.selectedRange.location)
        let path = w.guestPath(d.path)
        Task {
            var text = await lsp.hover(path, line: pos.line, column: pos.column)
            if text == nil { text = await lsp.signatureHelp(path, line: pos.line, column: pos.column) }
            info = text ?? "No information here."
            if let caret = textView.selectedTextRange?.end, let input = textView.subviews.first(where: { $0 is UITextInput }) {
                anchor = input.convert(textView.caretRect(for: caret), to: textView.superview ?? textView)
            }
        }
    }

    func goToDefinition() {
        guard let w = workspace, let d = document, let lsp = w.lsp else { return }
        let pos = position(of: textView.selectedRange.location)
        let path = w.guestPath(d.path)
        Task {
            guard let loc = await lsp.definition(path, line: pos.line, column: pos.column).first else { info = "No definition found."; return }
            if let rel = w.resolve(loc.path) { w.open(rel, line: loc.line + 1, column: loc.column + 1) }
            else { info = "Defined outside the project: \(loc.path):\(loc.line + 1)" }
        }
    }

    func format() {
        guard let w = workspace, let d = document else { return }
        if let lsp = w.lsp, lsp.supportsFormatting {
            let path = w.guestPath(d.path)
            Task {
                lsp.didChange(path, text: textView.text, version: d.version)
                let edits = await lsp.formatting(path, tabSize: w.app.settings.tabWidth)
                if !edits.isEmpty { apply(edits) } else { info = "Already formatted." }
            }
        } else if let cmd = w.language?.spec.format {
            w.save(d)
            Task {
                let r = await w.runner.exec("cd \"$PROJECT\" && " + cmd, cwd: w.guestDir, env: ["PROJECT": w.guestDir, "FILE": w.guestPath(d.path)], timeout: 60)
                if r.ok, let t = try? String(contentsOf: d.url, encoding: .utf8), t != textView.text {
                    textView.replace(NSRange(location: 0, length: (textView.text as NSString).length), withText: t)
                    changed()
                } else if !r.ok { info = "Format: " + r.output.suffix(400) }
            }
        } else {
            info = "No formatter for this language."
        }
    }
}

/// The editor in SwiftUI, with its completion list and info bubble.
struct EditorView: View {
    @Environment(AppModel.self) private var app
    let workspace: Workspace
    let controller: EditorController

    var body: some View {
        ZStack(alignment: .topLeading) {
            EditorRepresentable(controller: controller, document: workspace.current, workspace: workspace, settings: app.settings,
                                problemsVersion: workspace.problems.count)
            if controller.completionsShown {
                CompletionList(controller: controller)
                    .offset(x: max(8, controller.anchor.minX - 24), y: controller.anchor.maxY + 4)
                    .transition(.opacity)
            }
            if let info = controller.info {
                InfoBubble(text: info) { controller.info = nil }
                    .offset(x: max(8, controller.anchor.minX - 24), y: controller.anchor.maxY + 4)
            }
        }
        .overlay(alignment: .bottom) {
            if let p = controller.lineProblem {
                Label(p.message, systemImage: p.severity == .error ? "xmark.octagon.fill" : p.severity == .warning ? "exclamationmark.triangle.fill" : "info.circle.fill")
                    .font(.callout)
                    .lineLimit(3)
                    .foregroundStyle(p.severity == .error ? Color.red : p.severity == .warning ? .orange : .blue)
                    .padding(.horizontal, 14).padding(.vertical, 8)
                    .glassEffect(.regular, in: .rect(cornerRadius: 14))
                    .padding(12)
                    .allowsHitTesting(false)
            }
        }
    }
}

private struct EditorRepresentable: UIViewRepresentable {
    let controller: EditorController
    let document: Document?
    let workspace: Workspace
    let settings: EditorSettings
    let problemsVersion: Int

    func makeUIView(context: Context) -> CodeTextView {
        controller.apply(settings: settings)
        controller.show(document, workspace: workspace)
        workspace.editor = controller
        return controller.textView
    }

    func updateUIView(_ view: CodeTextView, context: Context) {
        controller.apply(settings: settings)
        controller.show(document, workspace: workspace)
    }
}

private struct CompletionList: View {
    let controller: EditorController

    var body: some View {
        ScrollViewReader { proxy in
            ScrollView {
                LazyVStack(alignment: .leading, spacing: 0) {
                    ForEach(Array(controller.completions.enumerated()), id: \.offset) { i, c in
                        HStack(spacing: 8) {
                            Image(systemName: c.symbol).frame(width: 18).foregroundStyle(.secondary)
                            Text(c.label).font(.system(.callout, design: .monospaced)).lineLimit(1)
                            Spacer(minLength: 12)
                            if let d = c.detail { Text(d).font(.caption).foregroundStyle(.secondary).lineLimit(1) }
                        }
                        .padding(.horizontal, 10).padding(.vertical, 5)
                        .background(i == controller.selected ? Color.accentColor.opacity(0.25) : .clear, in: .rect(cornerRadius: 8))
                        .contentShape(.rect)
                        .onTapGesture { controller.acceptCompletion(i) }
                        .hoverEffect(.highlight)
                        .id(i)
                    }
                }
                .padding(4)
            }
            .onChange(of: controller.selected) { _, i in proxy.scrollTo(i) }
        }
        .frame(width: 420, height: min(260, CGFloat(controller.completions.count) * 30 + 10))
        .glassEffect(.regular, in: .rect(cornerRadius: 14))
        .shadow(color: .black.opacity(0.12), radius: 12, y: 4)
    }
}

private struct InfoBubble: View {
    let text: String
    let close: () -> Void
    var body: some View {
        ScrollView {
            Text(text).font(.system(.callout, design: .monospaced)).textSelection(.enabled).frame(maxWidth: .infinity, alignment: .leading)
        }
        .padding(12)
        .frame(width: 460)
        .frame(maxHeight: 240)
        .fixedSize(horizontal: false, vertical: true)
        .glassEffect(.regular, in: .rect(cornerRadius: 14))
        .overlay(alignment: .topTrailing) {
            Button(action: close) { Image(systemName: "xmark.circle.fill").foregroundStyle(.secondary) }.buttonStyle(.plain).padding(6)
        }
    }
}
