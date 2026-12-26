import Foundation

/// The outcome of a command run inside Debian.
struct ExecResult {
    var code: Int32
    var output: String
    var timedOut = false
    var ok: Bool { code == 0 }
}

/// What the core needs from the Linux system (the app: `LinuxSystem` over lxl; tests: anything else).
protocol LinuxRunner: AnyObject {
    /// Programs that found no code memory prepared at launch so far (lxl's code plan; 0 elsewhere)
    var missingCode: Int { get }
    /// Runs a bash script (login shell, so /etc/profile.d applies) in `cwd`, stdout and stderr together.
    func exec(_ script: String, cwd: String, env: [String: String], timeout: TimeInterval?, onOutput: ((String) -> Void)?) async -> ExecResult
    /// Host folder with the projects, seen inside as `/root/projects`.
    var projectsDir: URL { get }
    /// Host file for a path inside Debian.
    func hostURL(_ guest: String) -> URL
}

extension LinuxRunner {
    var missingCode: Int { 0 }

    func exec(_ script: String, cwd: String = "/root", env: [String: String] = [:], timeout: TimeInterval? = nil) async -> ExecResult {
        await exec(script, cwd: cwd, env: env, timeout: timeout, onOutput: nil)
    }

    /// Path inside Debian for a host file in the projects folder (nil elsewhere).
    func guestPath(_ url: URL) -> String? {
        let p = url.standardizedFileURL.path, proj = projectsDir.standardizedFileURL.path
        if p == proj { return Paths.guestProjects }
        if p.hasPrefix(proj + "/") { return Paths.guestProjects + p.dropFirst(proj.count) }
        return nil
    }
}

enum Paths {
    static let guestProjects = "/root/projects"
    static let guestLanguages = "/opt/polyglot/languages"
}

/// Single-quotes a string for bash.
func shq(_ s: String) -> String { "'" + s.replacingOccurrences(of: "'", with: "'\\''") + "'" }
