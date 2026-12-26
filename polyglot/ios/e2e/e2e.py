#!/usr/bin/env python3
"""Polyglot for iOS, end to end without the app: what the app does, through the lxl command on a macOS (or Linux)
arm64 machine. Downloads Debian like the app, runs the same setup (polyglot/ios/guest/setup.sh), installs every
language the iPad supports with the shared recipes plus their ios/ overrides, then builds/runs/tests every
template, runs the language's error sample and starts its language server (initialize must be answered).

usage: e2e.py --lxl PATH --helpers DIR --work DIR [--only python,rust] [--reuse] [--extra-ca DIR]
  --helpers: dpkg-deb and python-launcher built for aarch64 Linux (ci.sh builds them with zig)
Prints RESULT lines; exit status 1 when any step failed.
See polyglot/ios/docs/testing.md.
"""
import argparse, atexit, errno, hashlib, json, os, re, shlex, shutil, subprocess, sys, tarfile, threading, time, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
POLYGLOT = os.path.dirname(os.path.dirname(HERE))
LANGS = os.path.join(POLYGLOT, "app/src/main/assets/languages")
GUEST = os.path.join(POLYGLOT, "ios/guest")
IMAGE, TAG = "library/debian", "trixie-slim"
ENV = ["HOME=/root", "USER=root", "LOGNAME=root", "SHELL=/bin/bash", "LANG=C.UTF-8", "TERM=dumb", "TMPDIR=/tmp",
       "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "NODE_OPTIONS=--jitless",
       "CARGO_BUILD_JOBS=2"]   # (as the app: LinuxSystem.baseEnv)
failed = []
LOGS = None   # folder for every step's whole output (--logs)
PLAN = None        # --plan: the code plan file
RELAUNCHES = []    # --plan: steps that ran again after a "relaunch", with what was missing


def relaunch_reason(out):
    """What lxl found missing in a step's output (the first such line), short"""
    for line in out.splitlines():
        m = re.search(r"lxl: (\S+) needs (code memory|more stub memory)", line)
        if m:
            return os.path.basename(m.group(1)) + (" stubs" if "stub" in m.group(2) else "")
        if "lxl: " in line and "not prepared at launch" in line:
            return "JIT memory" if "JIT" in line else "write+exec memory"
    return "?"
SESSION = False    # --session: steps share launches as in the app (one lxl process runs step after step)
LAUNCHES = 0       # --session: lxl processes ("app launches") started
# step time limits are for the Mac (native arm64); under qemu everything is ~10x slower: E2E_TIME_FACTOR=10
TIME_FACTOR = float(os.environ.get("E2E_TIME_FACTOR", "1"))


def result(name, ok, detail=""):
    line = f"RESULT {'ok  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else "")
    print(line, flush=True)
    if not ok:
        failed.append(name)


# ---- languages: language.json + ios/override.json (the same merge as the app, Sources/Core/Languages.swift)
def merge(base, over):
    out = dict(base)
    for k, v in over.items():
        if k == "templates":
            tpls = {t["id"]: dict(t) for t in base.get("templates", [])}
            order = [t["id"] for t in base.get("templates", [])]
            for t in v:
                if t.get("remove"):
                    tpls.pop(t["id"], None)
                elif t["id"] in tpls:
                    tpls[t["id"]].update(t)
                else:
                    tpls[t["id"]] = t
                    order.append(t["id"])
            out["templates"] = [tpls[i] for i in order if i in tpls]
        elif isinstance(v, dict) and isinstance(out.get(k), dict) and k != "lsp":
            out[k] = {**out[k], **v}
        else:
            out[k] = v
    return out


def languages():
    out = {}
    for d in sorted(os.listdir(LANGS)):
        f = os.path.join(LANGS, d, "language.json")
        if not os.path.isfile(f):
            continue
        spec = json.load(open(f))
        o = os.path.join(LANGS, d, "ios/override.json")
        if os.path.isfile(o):
            spec = merge(spec, json.load(open(o)))
        spec["_dir"] = os.path.join(LANGS, d)
        out[spec["id"]] = spec
    return out


def with_deps(langs, lid):
    order = []
    def visit(i):
        for r in langs[i].get("requires", []):
            visit(r)
        if i not in order:
            order.append(i)
    if lid != "base":
        visit("base")
    visit(lid)
    return order


# ---- Debian, as the app gets it (Sources/Core/Rootfs.swift)
def http(url, headers=None):
    req = urllib.request.Request(url, headers=headers or {})
    return urllib.request.urlopen(req, timeout=300)


def fetch_rootfs(dest, cache):
    token = json.load(http(f"https://auth.docker.io/token?service=registry.docker.io&scope=repository:{IMAGE}:pull"))["token"]
    auth = {"Authorization": f"Bearer {token}"}
    accept = ("application/vnd.oci.image.index.v1+json, application/vnd.docker.distribution.manifest.list.v2+json, "
              "application/vnd.oci.image.manifest.v1+json, application/vnd.docker.distribution.manifest.v2+json")
    m = json.load(http(f"https://registry-1.docker.io/v2/{IMAGE}/manifests/{TAG}", {**auth, "Accept": accept}))
    if "manifests" in m:
        e = next(x for x in m["manifests"] if x.get("platform", {}).get("os") == "linux" and x["platform"].get("architecture") == "arm64")
        m = json.load(http(f"https://registry-1.docker.io/v2/{IMAGE}/manifests/{e['digest']}", {**auth, "Accept": accept}))
    os.makedirs(cache, exist_ok=True)
    for layer in m["layers"]:
        dg = layer["digest"]
        f = os.path.join(cache, dg.replace(":", "_") + ".tar.gz")
        if not os.path.exists(f):
            data = http(f"https://registry-1.docker.io/v2/{IMAGE}/blobs/{dg}", auth).read()
            assert hashlib.sha256(data).hexdigest() == dg.split(":")[1], "checksum"
            open(f, "wb").write(data)
        with tarfile.open(f, "r:gz") as t:
            t.extractall(dest, filter="tar")   # (no chown when not root; modes and links kept)


# ---- running things inside, through lxl
class Lxl:
    def __init__(self, lxl, root):
        self.lxl, self.root = lxl, root
        self.proc = None   # --session: the running launch
        self.seq = 0
        atexit.register(self.end_session, True)

    def ctl_write(self, msg, wait=30):
        """Hands msg to the loop (FIFO): waits while the loop is between two reads; False if it is gone."""
        path, t0 = os.path.join(self.host(self.SDIR), "ctl"), time.time()
        while self.proc and self.proc.poll() is None and time.time() - t0 < wait:
            try:
                fd = os.open(path, os.O_WRONLY | os.O_NONBLOCK)
            except OSError as e:
                if e.errno != errno.ENXIO:   # (ENXIO: no reader at this moment)
                    raise
                time.sleep(0.05)
                continue
            try:
                os.set_blocking(fd, True)
                os.write(fd, msg.encode())
            finally:
                os.close(fd)
            return True
        return False

    # ---- --session: one lxl process ("launch") runs step after step, as the app does. A bash loop inside reads
    # step numbers from a FIFO and runs <dir>/cmd-N.sh; lxl's own lines (misses, crashes) go to its stderr and
    # belong to the step that was running. A step that needs a relaunch ends the launch; the next one starts anew
    # with the plan the last one saved. (Language servers and traced reruns still get a launch of their own.)
    SDIR = "/opt/polyglot/e2e-session"

    def host(self, guest):
        return os.path.join(self.root, guest.lstrip("/"))

    def start_session(self):
        global LAUNCHES
        d = self.host(self.SDIR)
        os.makedirs(d, exist_ok=True)
        ctl = os.path.join(d, "ctl")
        if not os.path.exists(ctl):
            os.mkfifo(ctl)
        with open(os.path.join(d, "loop.sh"), "w") as f:
            f.write(f"""D={self.SDIR}
while :; do
  read -r n < $D/ctl || continue
  [ "$n" = exit ] && exit 0
  bash $D/cmd-$n.sh > $D/out-$n 2>&1 < /dev/null
  echo $? > $D/rc-$n
done
""")
        self.forget_failed_cargo_probes()   # (the app does it at every launch)
        LAUNCHES += 1
        self.lines, self.lock = [], threading.Lock()
        self.proc = subprocess.Popen(self.argv(f"bash {self.SDIR}/loop.sh", login=False), stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT)

        def reader(p, lines, lock):
            for raw in p.stdout:
                with lock:
                    lines.append(raw.decode(errors="replace").rstrip("\n"))
        threading.Thread(target=reader, args=(self.proc, self.lines, self.lock), daemon=True).start()
        self.taken = 0   # lxl lines already given to a step

    def end_session(self, kill=False):
        """Ends the launch: the loop exits, lxl saves the plan and ends (killed after 2 minutes, or at once)."""
        if not self.proc:
            return
        p, self.proc = self.proc, None
        if not kill and p.poll() is None:
            self.proc = p
            sent = self.ctl_write("exit\n")
            self.proc = None
            try:
                if not sent:
                    raise OSError("the loop did not take the exit")
                p.wait(timeout=120)
            except (OSError, subprocess.TimeoutExpired) as e:
                print(f"(the launch did not end by itself ({e}): killed, its plan is not saved)")
        if p.poll() is None:
            p.kill()
            p.wait()

    def session_lines(self):
        with self.lock:
            new = self.lines[self.taken:]
            self.taken = len(self.lines)
        return new

    def session_run1(self, script, cwd, env, timeout, login):
        if not self.proc or self.proc.poll() is not None:
            if self.proc:
                self.end_session(kill=True)
            self.start_session()
        self.seq += 1
        n, d = self.seq, self.host(self.SDIR)
        with open(os.path.join(d, f"cmd-{n}.sh"), "w") as f:
            f.write("".join(f"export {shlex.quote(e)}\n" for e in env))
            f.write(f"cd {shlex.quote(cwd)} || exit 99\nexec /bin/bash {'-l ' if login else ''}-c {shlex.quote(script)}\n")
        rc_path, t0 = os.path.join(d, f"rc-{n}"), time.time()
        code, note = None, ""
        if not self.ctl_write(f"{n}\n", wait=120):   # (the first time: lxl prepares the plan first)
            code, note = -2, f"\n(the launch did not take the step: lxl exit {self.proc.poll() if self.proc else '?'})"
            self.end_session(kill=True)
        while code is None:
            try:
                txt = open(rc_path).read().strip()
                if txt:
                    code = int(txt)
                    break
            except OSError:
                pass
            if self.proc.poll() is not None:
                code, note = -2, f"\n(the launch ended during this step: lxl exit {self.proc.returncode})"
                self.end_session(kill=True)
            elif time.time() - t0 > timeout:
                code, note = -1, "\n(timed out: the launch was killed)"
                self.end_session(kill=True)
            else:
                time.sleep(0.2)
        try:
            out = open(os.path.join(d, f"out-{n}"), errors="replace").read()
        except OSError:
            out = ""
        time.sleep(0.3)   # (lxl's lines of the step's last moments)
        lx = self.session_lines() if hasattr(self, "lock") else []
        return code, out + ("\n" + "\n".join(lx) if lx else "") + note

    def argv(self, script, cwd="/root", env=(), login=True, trace=False, limit=0):
        # limit: lxl gives up by itself after that many seconds and first prints what each thread waits in
        a = [self.lxl, "--root", self.root, "--cwd", cwd] + (["--trace"] if trace else []) + (["--timeout", str(limit)] if limit else [])
        for e in list(ENV) + list(env):
            a += ["--env", e]
        return a + ["--", "/bin/bash"] + (["-l"] if login else []) + ["-c", script]

    def forget_failed_cargo_probes(self):
        """As the app at launch (LinuxSystem.forgetFailedCargoProbes): cargo caches its compiler probes in
        target/.rustc_info.json, failures too; one that found no code memory would fail every later build."""
        home = os.path.join(self.root, "root")
        for d, subs, files in os.walk(home):
            if d[len(home):].count(os.sep) >= 4 or os.path.basename(d) == "target":
                subs[:] = []
            subs[:] = [x for x in subs if x not in (".rustup", ".cargo", ".cache", "node_modules", ".git")]
            if os.path.basename(d) == "target" and ".rustc_info.json" in files:
                f = os.path.join(d, ".rustc_info.json")
                try:
                    if '"success":false' in open(f, errors="replace").read():
                        os.remove(f)
                        print(f"(relaunch: removed {f[len(self.root):]}, it held a failed compiler probe)")
                except OSError:
                    pass

    def run(self, name, script, cwd="/root", env=(), timeout=1200, show=40, login=True, trace=False, expect_fail=False,
            install=False):
        code, out, dt = self.run1(name, script, cwd, env, timeout, show, login, trace)
        n = 0   # as the app: relaunch, then the same again (an install may need more than one; the app runs an
        #        install again after a miss even if it ended well: the JDK's then falls back to Zero, the rerun
        #        puts the JIT VM first again)
        while PLAN and (code != 0 or install) and "relaunch through StikDebug" in out and n < 3:
            n += 1
            RELAUNCHES.append(f"{name} [{relaunch_reason(out)}]")
            if SESSION:
                self.end_session()   # (the next step starts a new launch; that one removes failed cargo probes)
            self.forget_failed_cargo_probes()
            code, out, dt = self.run1(f"{name} (after relaunch {n})", script, cwd, env, timeout, show, login, trace)
        if PLAN and code != 0 and not trace and not expect_fail and not name.startswith("lsp"):   # for the logs: where it failed
            self.end_session()
            self.run1(f"{name} (traced)", script, cwd, env, timeout, 1, login, True)
        return code, out, dt

    def run1(self, name, script, cwd, env, timeout, show, login, trace):
        timeout = int(timeout * TIME_FACTOR)
        t0 = time.time()
        if SESSION and not trace:
            code, out = self.session_run1(script, cwd, list(ENV) + list(env), timeout, login)
        else:
          try:
            if SESSION:
                self.end_session()
            p = subprocess.run(self.argv(script, cwd, env, login, trace, limit=max(timeout - 20, 10)),
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
            out, code = p.stdout.decode(errors="replace"), p.returncode
          except subprocess.TimeoutExpired as e:
            out, code = (e.stdout or b"").decode(errors="replace") + "\n(timed out)", -1
        dt = time.time() - t0
        if code != 0:   # a JVM that crashed wrote its report into the root: it goes into the log (si_addr, registers, code)
            for path in sorted(set(re.findall(r"# (/\S*hs_err_pid\d+\.log)", out)))[:2]:
                try:
                    out += f"\n==== {path}\n" + open(os.path.join(self.root, path.lstrip("/")), errors="replace").read()[:60000]
                except OSError as e:
                    out += f"\n==== {path}: {e}\n"
        if LOGS:
            safe = re.sub(r"[^A-Za-z0-9_.-]+", "_", name)
            with open(os.path.join(LOGS, f"{len(os.listdir(LOGS)):03d}-{safe}.txt"), "w") as f:
                f.write(out if not trace else "\n".join(out.splitlines()[-30000:]))   # (a trace: its end)
        print(f"::group::{name} (exit {code}, {dt:.1f}s)")
        lines = out.splitlines()
        print("\n".join(lines if len(lines) <= 2 * show else lines[:show] + [f"... {len(lines) - 2 * show} lines ..."] + lines[-show:]))
        crash = [l for l in lines if l.startswith("lxl: ") and ("crashed" in l or "not supported" in l or "  pc =" in l or "  lr =" in l)]
        if crash and len(lines) > 2 * show:
            print("lxl lines:\n" + "\n".join(crash[:40]))
        print("::endgroup::", flush=True)
        return code, out, dt


def lsp_check(lx, spec, project_dir, timeout=120):
    """Starts the language server like the app does and waits for its initialize answer."""
    lsp = spec["lsp"]
    p = subprocess.Popen(lx.argv("exec " + lsp["command"] if not lsp["command"].startswith("exec ") and ";" not in lsp["command"] else lsp["command"],
                                 cwd=project_dir), stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    def send(o):
        b = json.dumps(o).encode()
        p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(b) + b)
        p.stdin.flush()
    send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {
        "processId": None, "rootUri": "file://" + project_dir, "capabilities": {},
        "initializationOptions": lsp.get("initializationOptions"), "workspaceFolders": [{"uri": "file://" + project_dir, "name": "p"}]}})
    import selectors
    sel = selectors.DefaultSelector()
    sel.register(p.stdout, selectors.EVENT_READ)
    buf, deadline, answer = b"", time.time() + timeout * TIME_FACTOR, None
    while time.time() < deadline and answer is None:
        if not sel.select(timeout=1):
            if p.poll() is not None:
                break
            continue
        chunk = os.read(p.stdout.fileno(), 65536)
        if not chunk:
            break
        buf += chunk
        while True:
            # (headers end with an empty line; clangd sends Content-Length alone, others add Content-Type)
            m = re.search(rb"Content-Length: *(\d+)\r\n(?:[A-Za-z-]+: *[^\r\n]*\r\n)*\r\n", buf)
            if not m or len(buf) < m.end() + int(m.group(1)):
                break
            msg = json.loads(buf[m.end():m.end() + int(m.group(1))])
            buf = buf[m.end() + int(m.group(1)):]
            if msg.get("id") == 1:
                answer = msg
    p.kill()
    p.wait()
    return answer


def placeholders(name):
    words = [w for w in re.split(r"[^A-Za-z0-9]+|(?<=[a-z0-9])(?=[A-Z])", name) if w]
    return {"{{name}}": name, "{{snake}}": "_".join(w.lower() for w in words), "{{kebab}}": "-".join(w.lower() for w in words),
            "{{Pascal}}": "".join(w.lower().capitalize() for w in words), "{{lower}}": "".join(w.lower() for w in words)}


def subst(s, ph):
    for k, v in ph.items():
        s = s.replace(k, v)
    return s


def create_project(spec, tpl, root, name):
    """Copies a template (and its iOS overlay) into /root/projects/<name>, like the app."""
    ph = placeholders(name)
    dest = os.path.join(root, "root/projects", name)
    shutil.rmtree(dest, ignore_errors=True)
    for src in [os.path.join(spec["_dir"], tpl["dir"])] + ([os.path.join(spec["_dir"], tpl["overlay"])] if tpl.get("overlay") else []):
        for d, _, files in os.walk(src):
            for f in files:
                rel = subst(os.path.relpath(os.path.join(d, f), src), ph)
                out = os.path.join(dest, rel)
                os.makedirs(os.path.dirname(out), exist_ok=True)
                data = open(os.path.join(d, f), "rb").read()
                if b"\0" not in data[:4096]:
                    data = subst(data.decode(), ph).encode()
                open(out, "wb").write(data)
                shutil.copymode(os.path.join(d, f), out)
    return "/root/projects/" + name, {k: subst(v, ph) if isinstance(v, str) else v for k, v in tpl.items()}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lxl", required=True)
    ap.add_argument("--helpers", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--only", default="")
    ap.add_argument("--logs", default="")
    # a folder of extra CA certificates (*.crt) for Debian to trust: a machine whose HTTPS goes through an
    # intercepting proxy (Claude's cloud sessions: /usr/local/share/ca-certificates). Not on the Mac runners.
    ap.add_argument("--extra-ca", default="")
    # a language whose check already passes in the root is not installed again (local runs on a kept root)
    ap.add_argument("--reuse", action="store_true")
    # as the app since 2026-12-25 (docs/code-plan.md): every lxl run is a launch that prepares the code plan and
    # lets the (fake) debugger go; a step that found code memory missing runs once more (a relaunch)
    ap.add_argument("--plan", action="store_true")
    # with --plan: steps share launches as in the app (one lxl process runs step after step until something needs
    # a relaunch); without it every step is a launch, which ages the plan ~50x faster than the app does
    ap.add_argument("--session", action="store_true")
    # with --plan: without guest/code-hints.txt (to see what the plan learns on its own)
    ap.add_argument("--no-hints", action="store_true")
    a = ap.parse_args()
    global PLAN, SESSION
    SESSION = a.session and a.plan
    if a.plan:
        PLAN = os.path.join(a.work, "lxl-plan.txt")
        if os.path.exists(PLAN):
            os.remove(PLAN)
        os.environ.update(LXL_PLAN=PLAN, LXL_DETACH="1", LXL_FAKE_TXM="1")
        os.environ.setdefault("LXL_RAM_MB", "3000")   # (as the app on the A16 iPad: programs see its ~3 GB, not the machine's)
        if not a.no_hints:   # (the app's hints: guest/code-hints.txt)
            os.environ["LXL_PLAN_HINTS"] = os.path.join(GUEST, "code-hints.txt")
    global LOGS
    if a.logs:
        LOGS = a.logs
        os.makedirs(LOGS, exist_ok=True)
    root = os.path.join(a.work, "rootfs")
    langs = languages()
    supported = [i for i, s in langs.items() if s.get("kind", "language") == "language" and not s.get("unsupported")]
    for i, s in langs.items():
        if s.get("unsupported"):
            print(f"(not on iPad: {s['name']}: {s['unsupported']})")
    if a.only:
        supported = [i for i in supported if i in a.only.split(",")]

    t0 = time.time()
    if not os.path.exists(os.path.join(root, ".polyglot-rootfs")):
        shutil.rmtree(root, ignore_errors=True)
        fetch_rootfs(root, os.path.join(a.work, "cache"))
    result("rootfs", os.path.exists(os.path.join(root, "bin/bash")), f"{time.time() - t0:.0f}s")
    opt = os.path.join(root, "opt/polyglot")
    os.makedirs(os.path.join(opt, "ios/bin"), exist_ok=True)
    shutil.copy(os.path.join(LANGS, "lib.sh"), opt)
    shutil.copy(os.path.join(GUEST, "ios-lib.sh"), opt)
    shutil.copy(os.path.join(GUEST, "setup.sh"), os.path.join(opt, "ios"))
    for h in ("dpkg-deb", "python-launcher"):
        shutil.copy(os.path.join(a.helpers, h), os.path.join(opt, "ios/bin", h))
        os.chmod(os.path.join(opt, "ios/bin", h), 0o755)
    lx = Lxl(a.lxl, root)
    # (it takes a second; it hung on macOS twice, 2026-12-24/25, cause not found yet)
    # (as the app: up to 3 tries of a minute; the third with every system call logged)
    for n in range(3):
        name = "setup" if n == 0 else f"setup (try {n + 1}{', traced' if n == 2 else ''})"
        code, out, dt = lx.run(name, "bash /opt/polyglot/ios/setup.sh", login=False, timeout=60 if n < 2 else 120, trace=n == 2)
        if code == 0 and "setup done" in out:
            break
    result("setup", code == 0 and "setup done" in out, f"{dt:.0f}s")
    if SESSION:   # (as the app: Debian is set up in a launch of its own, and the next launch's plan has setup.sh's
        #          programs, e.g. its dpkg-deb; sharing the launch, base's install missed that dpkg-deb)
        lx.end_session()
    if failed:   # every install needs it (without the dpkg-deb replacement apt hangs): nothing more to learn
        print("\nsetup failed: stopping here")
        return 1

    installed = set()
    for lid in supported:
        spec = langs[lid]
        ok = True
        for dep in with_deps(langs, lid):
            if dep in installed:
                continue
            d = langs[dep]
            if a.reuse and lx.run(f"check {dep} (reuse)", d["check"], timeout=300, expect_fail=True)[0] == 0:
                result(f"install {dep}", True, "already installed")
                installed.add(dep)
                continue
            dest = os.path.join(opt, "languages", dep)
            shutil.rmtree(dest, ignore_errors=True)
            shutil.copytree(d["_dir"], dest, symlinks=True)
            script = f"cd /opt/polyglot/languages/{dep} && POLYGLOT_LANG={dep} bash -c 'set -euo pipefail; . /opt/polyglot/lib.sh; . /opt/polyglot/ios-lib.sh; . ./{d.get('install', 'install.sh')}'"
            code, out, dt = lx.run(f"install {dep}", script, timeout=1500, show=60, install=True)
            if code != 0 and "dpkg" in out:   # (tells whether a crash in a package script happens every time)
                rc, _, _ = lx.run(f"install {dep}: dpkg --configure -a again", "dpkg --configure -a && apt-get -y -f install", timeout=900, show=60)
                print(f"retry of the package scripts: exit {rc}")
                if rc == 0:
                    code, out, dt = lx.run(f"install {dep} (2nd)", script, timeout=1500, show=60)
            c2, _, _ = lx.run(f"check {dep}", d["check"], timeout=300)
            result(f"install {dep}", code == 0 and c2 == 0, f"{dt:.0f}s")
            if code == 0 and c2 == 0:
                installed.add(dep)
                if dep == "base" and a.extra_ca:   # (ca-certificates came with base; Java's store follows it)
                    ca = os.path.join(root, "usr/local/share/ca-certificates")
                    os.makedirs(ca, exist_ok=True)
                    for f in os.listdir(a.extra_ca):
                        if f.endswith(".crt"):
                            shutil.copy(os.path.join(a.extra_ca, f), os.path.join(ca, "e2e-" + f))
                    lx.run("extra CA certificates", "update-ca-certificates", timeout=300)
            else:
                ok = False
                break
        if not ok:
            continue
        code, out, _ = lx.run(f"version {lid}", spec.get("version", "true"))
        print(f"{spec['name']}: {' | '.join(out.strip().splitlines()[:3])}")
        if lid == "java" and "stress" in a.only.split(","):   # (--only java,stress: JVMs side by side, as maven runs them)
            code, out, dt = lx.run("java stress", "for i in $(seq 8); do java -version 2>&1 | tail -1 & java -version 2>&1 | tail -1 & wait; done",
                                   timeout=900)
            n = out.count("64-Bit")
            result("java stress: 8 x 2 JVMs at once", code == 0 and n == 16, f"{dt:.0f}s, {n} of 16 started")
        for tpl in spec.get("templates", []):
            name = f"{lid}-{tpl['id']}".replace("-", "_") if lid in ("rust",) else f"{lid}-{tpl['id']}"
            pdir, t = create_project(spec, tpl, root, name)
            opened = f"{pdir}/{t['open']}"
            env = [f"PROJECT={pdir}", f"NAME={name}", f"OUT=/tmp/polyglot/{name}", f"FILE={opened}"]
            pre = 'mkdir -p "$OUT" && cd "$PROJECT" && '
            for action in ("build", "run", "test", "check"):
                cmd = t.get(action) or (spec.get("runFile") if action == "run" else None)
                if not cmd:
                    continue
                code, out, dt = lx.run(f"{lid}/{tpl['id']} {action}", pre + "{ " + cmd + "\n}", cwd=pdir, env=env, timeout=1200)
                ok = code == 0 and (action != "run" or not t.get("expect") or t["expect"] in out)
                result(f"{lid}/{tpl['id']} {action}", ok, f"{dt:.1f}s" + ("" if ok or code else f", no '{t.get('expect')}'"))
        st = spec.get("selftest")
        first = next((t for t in spec.get("templates", []) if not t.get("run")), spec.get("templates", [{}])[0])
        if st and first:
            name = f"{lid}_err"
            pdir, t = create_project(spec, first, root, name)
            src = os.path.join(spec["_dir"], st["errorFile"])
            dst = os.path.join(root, pdir.lstrip("/"), os.path.basename(t["open"]) if "/" not in t["open"] else t["open"])
            shutil.copy(src, dst)
            cmd = st.get("errorCommand") or spec.get("runFile")
            env = [f"PROJECT={pdir}", f"NAME={name}", f"OUT=/tmp/polyglot/{name}", f"FILE={pdir}/{t['open']}"]
            code, out, dt = lx.run(f"{lid} error sample", 'mkdir -p "$OUT" && cd "$PROJECT" && { ' + cmd + "\n}", cwd=pdir, env=env, expect_fail=True)
            line = str(st["errorLine"])
            # (file:3: as gcc/rustc/python write it, "file.js:3" alone on a line as node does, line 3, (3,)
            seen = re.search(rf"(:{line}:|:{line}$|line {line}\b|\({line},)", out, re.M) is not None
            result(f"{lid} error on line {line}", code != 0 and seen, f"exit {code}")
        if spec.get("lsp"):
            pdir = "/root/projects/" + (f"{lid}_err" if st else f"{lid}-{spec['templates'][0]['id']}")
            c, _, _ = lx.run(f"lsp check {lid}", spec["lsp"]["check"])
            lx.end_session()   # (the language server gets a launch of its own: it talks over stdin/stdout)
            t1 = time.time()
            ans = lsp_check(lx, spec, pdir) if c == 0 else None
            if PLAN and c == 0 and ans is None:   # (its first start may have found code memory missing: relaunch)
                RELAUNCHES.append(f"lsp {lid}")
                ans = lsp_check(lx, spec, pdir)
            caps = sorted((ans or {}).get("result", {}).get("capabilities", {}).keys())
            result(f"{lid} language server answers", ans is not None and "result" in ans,
                   f"{time.time() - t1:.1f}s, " + (",".join(c for c in caps if c in ("completionProvider", "hoverProvider", "definitionProvider")) or str(ans)[:200]))
    lx.end_session()
    if PLAN:
        if SESSION:
            print(f"\nlaunches (lxl processes, steps sharing them as in the app): {LAUNCHES}")
        print(f"\nrelaunches (steps run again after code memory was missing): {len(RELAUNCHES)}: {', '.join(RELAUNCHES)}")
        if LOGS and os.path.exists(PLAN):
            shutil.copy(PLAN, os.path.join(LOGS, "lxl-plan.txt"))
    print(f"\n{len(failed)} failed: {', '.join(failed)}" if failed else "\nall passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
