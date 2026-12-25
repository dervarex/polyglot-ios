import Foundation

/// Git for a project folder, run inside Debian (git comes with the base component). A port of Git.kt.
final class Git {
    struct Change: Hashable, Identifiable {
        var path: String; var index: Character; var worktree: Character
        var id: String { path }
        var untracked: Bool { index == "?" }
        var staged: Bool { index != " " && index != "?" }
        var kind: String {
            if index == "?" { return "untracked" }
            if index == "U" || worktree == "U" || (index == "A" && worktree == "A") || (index == "D" && worktree == "D") { return "conflict" }
            if index == "A" { return "added" }
            if index == "R" || index == "C" { return "renamed" }
            if index == "D" || worktree == "D" { return "deleted" }
            return "modified"
        }
    }
    struct Status { var repo: Bool; var branch: String?; var upstream: String?; var ahead = 0; var behind = 0; var changes: [Change] = [] }
    struct Commit: Hashable, Identifiable { var hash, author, date, subject: String; var id: String { hash } }
    struct Overview {
        var status: Status; var log: [Commit]; var remote: String?; var branches: [String]
        var tokenHosts: [String] = []; var name = ""; var email = ""
        var remoteHost: String? { Git.httpsHost(remote) }
        var signedIn: Bool { remoteHost.map { tokenHosts.contains($0) } ?? false }
    }

    private let linux: LinuxRunner
    init(_ linux: LinuxRunner) { self.linux = linux }

    private func run(_ dir: URL, _ cmd: String, env: [String: String] = [:], timeout: TimeInterval = 300,
                     onOutput: ((String) -> Void)? = nil) async -> ExecResult {
        guard let cwd = linux.guestPath(dir) else { return ExecResult(code: 1, output: "not inside the projects folder: \(dir.path)") }
        var e = env
        e["GIT_TERMINAL_PROMPT"] = "0"
        var r = await linux.exec(cmd, cwd: cwd, env: e, timeout: timeout, onOutput: onOutput)
        r.output = r.output.trimmingCharacters(in: .whitespacesAndNewlines)
        return r
    }

    /// Everything the Git screen shows, with one start of bash.
    func overview(_ dir: URL, maxLog: Int = 50) async throws -> Overview {
        let script = """
        git rev-parse --git-dir >/dev/null 2>&1 || { echo NOREPO; exit 0; }
        git --no-optional-locks status --porcelain=v1 -b -unormal 2>/dev/null; printf '\\036\\n'
        git log -n \(maxLog) --format='%h%x1f%an%x1f%ar%x1f%s' 2>/dev/null; printf '\\036\\n'
        git remote get-url origin 2>/dev/null; printf '\\036\\n'
        git branch --format='%(refname:short)' 2>/dev/null; printf '\\036\\n'
        sed -n 's#.*@##p' ~/.git-credentials 2>/dev/null; printf '\\036\\n'
        printf '%s\\037%s' "$(git config --global user.name)" "$(git config --global user.email)"
        """
        let out = await run(dir, script, timeout: 60)
        guard out.ok else { throw LspError(message: out.output.components(separatedBy: "\n").suffix(3).joined(separator: "\n")) }
        if out.output == "NOREPO" { return Overview(status: Status(repo: false), log: [], remote: nil, branches: []) }
        let parts = out.output.components(separatedBy: "\u{1e}").map { $0.trimmingCharacters(in: CharacterSet(charactersIn: "\n\r")) }
        let ident = (parts[safe: 5] ?? "").components(separatedBy: "\u{1f}")
        let remote = (parts[safe: 2] ?? "").trimmingCharacters(in: .whitespaces)
        return Overview(status: Git.parseStatus(parts[safe: 0] ?? ""), log: Git.parseLog(parts[safe: 1] ?? ""),
                        remote: remote.isEmpty ? nil : remote, branches: Git.lines(parts[safe: 3] ?? ""),
                        tokenHosts: Git.lines(parts[safe: 4] ?? ""),
                        name: (ident[safe: 0] ?? "").trimmingCharacters(in: .whitespaces), email: (ident[safe: 1] ?? "").trimmingCharacters(in: .whitespaces))
    }

    static func lines(_ s: String) -> [String] { s.components(separatedBy: "\n").map { $0.trimmingCharacters(in: .whitespaces) }.filter { !$0.isEmpty } }

    static func parseStatus(_ text: String) -> Status {
        var st = Status(repo: true)
        for line in text.components(separatedBy: "\n") {
            if line.hasPrefix("## ") {
                let h = String(line.dropFirst(3))
                let names = h.components(separatedBy: " [")[0]
                if names.hasPrefix("No commits yet on ") { st.branch = String(names.dropFirst(18)) }
                else {
                    let p = names.components(separatedBy: "...")
                    st.branch = p[0]
                    st.upstream = p.count > 1 && !p[1].isEmpty ? p[1] : nil
                }
                if let m = Problems.match(try! NSRegularExpression(pattern: "ahead (\\d+)"), h) { st.ahead = Int(m[1]) ?? 0 }
                if let m = Problems.match(try! NSRegularExpression(pattern: "behind (\\d+)"), h) { st.behind = Int(m[1]) ?? 0 }
            } else if line.count > 3 {
                let chars = Array(line)
                var path = String(line.dropFirst(3))
                if let r = path.range(of: " -> ") { path = String(path[r.upperBound...]) }
                st.changes.append(Change(path: path.trimmingCharacters(in: CharacterSet(charactersIn: "\"")), index: chars[0], worktree: chars[1]))
            }
        }
        return st
    }

    static func parseLog(_ text: String) -> [Commit] {
        text.components(separatedBy: "\n").compactMap { l in
            let p = l.components(separatedBy: "\u{1f}")
            return p.count == 4 ? Commit(hash: p[0], author: p[1], date: p[2], subject: p[3]) : nil
        }
    }

    func initRepo(_ dir: URL) async -> ExecResult { await run(dir, "git init -q && git add -A && echo initialized") }

    func commitAll(_ dir: URL, message: String) async -> ExecResult {
        await run(dir, "git add -A && git commit -q -F - <<'POLYGLOT_MSG'\n\(message)\nPOLYGLOT_MSG\ngit log -1 --format='%h %s'")
    }

    func diff(_ dir: URL, path: String?) async -> String {
        let p = path.map(shq) ?? ""
        return await run(dir, "git --no-pager diff --no-color HEAD -- \(p) 2>/dev/null || git --no-pager diff --no-color -- \(p)").output
    }

    func push(_ dir: URL, onOutput: ((String) -> Void)? = nil) async -> ExecResult {
        await run(dir, "b=$(git rev-parse --abbrev-ref HEAD); if git rev-parse --abbrev-ref --symbolic-full-name @{u} >/dev/null 2>&1; then git push --progress 2>&1; else git push --progress -u origin \"$b\" 2>&1; fi",
                  timeout: 900, onOutput: onOutput)
    }

    func pull(_ dir: URL, onOutput: ((String) -> Void)? = nil) async -> ExecResult {
        await run(dir, "git pull --ff-only --progress 2>&1", timeout: 900, onOutput: onOutput)
    }

    func checkout(_ dir: URL, branch: String, create: Bool) async -> ExecResult {
        await run(dir, "git checkout \(create ? "-b " : "")\(shq(branch)) 2>&1")
    }

    func setRemote(_ dir: URL, url: String) async -> ExecResult {
        await run(dir, "git remote remove origin 2>/dev/null; git remote add origin \(shq(url)) && echo ok")
    }

    func checkAccess(_ dir: URL) async -> ExecResult { await run(dir, "git ls-remote --heads origin 2>&1 >/dev/null && echo ok", timeout: 60) }

    func clone(into parent: URL, url: String, name: String, onOutput: ((String) -> Void)? = nil) async -> ExecResult {
        await run(parent, "git clone --progress \(shq(url)) \(shq(name)) 2>&1", timeout: 1800, onOutput: onOutput)
    }

    func setIdentity(name: String, email: String) async -> Bool {
        await linux.exec("git config --global user.name \(shq(name)) && git config --global user.email \(shq(email))", timeout: 30).ok
    }

    /// Saves an access token for https remotes of `host` (git's credential store, ~/.git-credentials).
    func saveToken(host: String, user: String, token: String) async -> Bool {
        var allowed = CharacterSet.alphanumerics
        allowed.insert(charactersIn: "-._~")
        let enc = { (s: String) in s.addingPercentEncoding(withAllowedCharacters: allowed) ?? s }
        let line = "https://\(enc(user)):\(enc(token))@\(host)"
        let h = host.replacingOccurrences(of: ".", with: "\\.")
        let script = "git config --global credential.helper store && touch ~/.git-credentials && chmod 600 ~/.git-credentials && " +
            "grep -v \"@\(h)$\" ~/.git-credentials > ~/.git-credentials.new; printf '%s\\n' \"$LINE\" >> ~/.git-credentials.new && mv ~/.git-credentials.new ~/.git-credentials"
        return await linux.exec(script, env: ["LINE": line], timeout: 30).ok
    }

    func forgetToken(host: String) async -> Bool {
        let h = host.replacingOccurrences(of: ".", with: "\\.")
        return await linux.exec("grep -v \"@\(h)$\" ~/.git-credentials > ~/.git-credentials.new; mv ~/.git-credentials.new ~/.git-credentials", timeout: 30).ok
    }

    /// https://user@host:443/path -> host; nil for ssh or local remotes.
    static func httpsHost(_ url: String?) -> String? {
        guard let u = url?.trimmingCharacters(in: .whitespaces), u.hasPrefix("https://") || u.hasPrefix("http://") else { return nil }
        let afterScheme = u.components(separatedBy: "://")[1]
        let host = afterScheme.components(separatedBy: "/")[0].components(separatedBy: "@").last ?? ""
        return host.isEmpty ? nil : host
    }

    /// Folder name for a clone URL: https://host/owner/repo.git -> repo
    static func nameFor(_ url: String) -> String {
        var s = url.trimmingCharacters(in: CharacterSet(charactersIn: "/"))
        s = String(s.split(separator: "/").last ?? "")
        s = String(s.split(separator: ":").last ?? "")
        if s.hasSuffix(".git") { s = String(s.dropLast(4)) }
        s = s.replacingOccurrences(of: "[^A-Za-z0-9_-]", with: "-", options: .regularExpression).trimmingCharacters(in: CharacterSet(charactersIn: "-"))
        if !(s.first?.isLetter ?? false) { s = "repo-" + s }
        return String(s.prefix(64))
    }
}
