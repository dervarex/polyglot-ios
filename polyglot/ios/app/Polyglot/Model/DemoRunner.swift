import Foundation

/// Screenshots and the simulator without Linux (launch argument -demo): canned answers, real templates.
final class DemoRunner: LinuxRunner {
    let base: URL
    let projectsDir: URL
    let installedIds: Set<String> = ["base", "build", "node", "rust", "python", "c", "cpp", "javascript", "typescript", "bash"]
    let versions = [
        "rust": "rustc 1.85.0 (4d91de4e4 2025-02-17)", "python": "Python 3.13.5", "c": "Debian clang version 19.1.7 (3+b1)",
        "cpp": "Debian clang version 19.1.7 (3+b1)", "javascript": "v20.19.2", "typescript": "Version 5.9.3", "bash": "GNU bash, version 5.2.37(1)-release",
    ]

    init(resources: URL) {
        base = FileManager.default.temporaryDirectory.appendingPathComponent("polyglot-demo")
        projectsDir = base.appendingPathComponent("Projects")
        try? FileManager.default.removeItem(at: base)
        try? FileManager.default.createDirectory(at: projectsDir, withIntermediateDirectories: true)
    }

    func hostURL(_ guest: String) -> URL {
        if guest.hasPrefix(Paths.guestProjects) { return projectsDir.appendingPathComponent(String(guest.dropFirst(Paths.guestProjects.count))) }
        return base.appendingPathComponent("root").appendingPathComponent(String(guest.drop { $0 == "/" }))
    }

    func exec(_ script: String, cwd: String, env: [String: String], timeout: TimeInterval?, onOutput: ((String) -> Void)?) async -> ExecResult {
        var out = ""
        for line in script.components(separatedBy: "\n") {
            if let r = line.range(of: #"echo "@@ ([a-z0-9_-]+) 1""#, options: .regularExpression) {
                let id = String(line[r]).components(separatedBy: " ")[2]
                out += "@@ \(id) \(installedIds.contains(id) ? 1 : 0)\n"
            }
        }
        if script.contains("git rev-parse --git-dir") {   // the Git screen (Core/Git.swift overview)
            let rs = "\u{1e}\n", us = "\u{1f}"
            out = "## main...origin/main [ahead 1]\n M src/main.rs\n?? notes.md\n" + rs +
                ["a41c9e2", "you", "2 minutes ago", "Count words, most frequent first"].joined(separator: us) + "\n" +
                ["7b03d18", "you", "1 hour ago", "Read the text from a file"].joined(separator: us) + "\n" +
                ["e52f6a0", "you", "yesterday", "Start a cargo project"].joined(separator: us) + "\n" + rs +
                "https://github.com/you/hello_rust.git\n" + rs + "main\n" + rs + "github.com\n" + rs + "You" + us + "you@example.com"
            onOutput?(out)
            return ExecResult(code: 0, output: out)
        }
        let probes = [("rustc", "rust"), ("python3", "python"), ("g++", "cpp"), ("gcc", "c"), ("tsc", "typescript"), ("node", "javascript"), ("bash", "bash")]
        if out.isEmpty, let hit = probes.first(where: { script.contains($0.0) }) { out = versions[hit.1] ?? "" }
        onOutput?(out)
        return ExecResult(code: 0, output: out)
    }

    @MainActor func seed(_ app: AppModel) {
        for (lang, tpl, name) in [("rust", "cargo", "hello_rust"), ("python", "project", "weather"), ("c", "make", "matrix"), ("typescript", "project", "todo-api")] {
            guard let l = app.languages[lang], let t = l.spec.templateList.first(where: { $0.id == tpl }) ?? l.spec.templateList.first else { continue }
            _ = try? Projects.create(in: projectsDir, name: name, language: l, template: t)
        }
        let rs = projectsDir.appendingPathComponent("hello_rust/src/main.rs")
        try? """
        use std::collections::HashMap;

        /// Counts the words of a text, most frequent first.
        fn word_counts(text: &str) -> Vec<(String, usize)> {
            let mut counts: HashMap<String, usize> = HashMap::new();
            for word in text.split_whitespace() {
                let w = word.trim_matches(|c: char| !c.is_alphanumeric()).to_lowercase();
                if !w.is_empty() {
                    *counts.entry(w).or_insert(0) += 1;
                }
            }
            let mut list: Vec<_> = counts.into_iter().collect();
            list.sort_by(|a, b| b.1.cmp(&a.1).then(a.0.cmp(&b.0)));
            list
        }

        fn main() {
            let text = "the quick brown fox jumps over the lazy dog the end";
            for (word, n) in word_counts(text).iter().take(3) {
                println!("{word:>8} {n}");
            }
            let unused = 42;
        }

        """.write(to: rs, atomically: true, encoding: .utf8)
        app.refreshProjects()
        if let p = app.projects.first(where: { $0.name == "hello_rust" }) { app.open(p) }
        if let w = app.workspace, let d = w.current {
            d.diagnostics = [Problem(file: d.path, line: 24, column: 9, severity: .warning, message: "unused variable: `unused` (help: if this is intentional, prefix it with an underscore: `_unused`)",
                                     endLine: 24, endColumn: 15, source: "rustc")]
        }
    }

    /// -screen <name>: what the screenshot shows (polyglot/ios/app/ci.sh); after the status is known.
    @MainActor func show(_ app: AppModel) {
        let args = ProcessInfo.processInfo.arguments
        let screen = args.firstIndex(of: "-screen").flatMap { args.indices.contains($0 + 1) ? args[$0 + 1] : nil } ?? "run"
        switch screen {
        case "run": app.workspace?.run(.run)
        case "terminal": app.workspace?.newTerminal(); app.workspace?.panelOpen = true
        case "problems": app.workspace?.panel = .problems; app.workspace?.panelOpen = true
        case "languages": app.showLanguages = true
        case "new": app.showNewProject = true
        case "settings": app.showSettings = true
        case "selftest": app.selfTest.demo(); app.showSelfTest = true
        case "git": app.workspace?.showGit = true
        default: break
        }
    }

    @MainActor func terminal(_ s: TerminalSession, workspace: Workspace) {
        s.running = false
        let text: String
        if s.action != nil {
            text = "\u{1b}[1;32m   Compiling\u{1b}[0m hello_rust v0.1.0 (/root/projects/hello_rust)\r\n\u{1b}[1;33mwarning\u{1b}[0m: unused variable: `unused`\r\n" +
                "  \u{1b}[34m-->\u{1b}[0m src/main.rs:24:9\r\n\u{1b}[1;32m    Finished\u{1b}[0m `dev` profile [unoptimized + debuginfo] target(s) in 1.84s\r\n" +
                "\u{1b}[1;32m     Running\u{1b}[0m `target/debug/hello_rust`\r\n     the 3\r\n   brown 1\r\n     dog 1\r\n\r\n\u{1b}[2m[run done in 2.3 s]\u{1b}[0m\r\n"
        } else {
            text = "\u{1b}[1;32mroot@polyglot\u{1b}[0m:\u{1b}[1;34m~/projects/hello_rust\u{1b}[0m# cargo --version\r\ncargo 1.85.0 (d73d2caf9 2024-12-31)\r\n" +
                "\u{1b}[1;32mroot@polyglot\u{1b}[0m:\u{1b}[1;34m~/projects/hello_rust\u{1b}[0m# uname -a\r\nLinux polyglot 6.12.0-lxl #1 SMP aarch64 GNU/Linux\r\n" +
                "\u{1b}[1;32mroot@polyglot\u{1b}[0m:\u{1b}[1;34m~/projects/hello_rust\u{1b}[0m# "
        }
        s.feed(Array(text.utf8))
    }
}
