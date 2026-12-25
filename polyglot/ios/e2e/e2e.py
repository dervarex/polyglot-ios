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
import argparse, hashlib, json, os, re, shutil, subprocess, sys, tarfile, time, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
POLYGLOT = os.path.dirname(os.path.dirname(HERE))
LANGS = os.path.join(POLYGLOT, "app/src/main/assets/languages")
GUEST = os.path.join(POLYGLOT, "ios/guest")
IMAGE, TAG = "library/debian", "trixie-slim"
ENV = ["HOME=/root", "USER=root", "LOGNAME=root", "SHELL=/bin/bash", "LANG=C.UTF-8", "TERM=dumb", "TMPDIR=/tmp",
       "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "NODE_OPTIONS=--jitless"]
failed = []
LOGS = None   # folder for every step's whole output (--logs)
PLAN = None        # --plan: the code plan file
RELAUNCHES = []    # --plan: steps that ran again after a "relaunch"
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
            RELAUNCHES.append(name)
            self.forget_failed_cargo_probes()
            code, out, dt = self.run1(f"{name} (after relaunch {n})", script, cwd, env, timeout, show, login, trace)
        if PLAN and code != 0 and not trace and not expect_fail and not name.startswith("lsp"):   # for the logs: where it failed
            self.run1(f"{name} (traced)", script, cwd, env, timeout, 1, login, True)
        return code, out, dt

    def run1(self, name, script, cwd, env, timeout, show, login, trace):
        timeout = int(timeout * TIME_FACTOR)
        t0 = time.time()
        try:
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
    a = ap.parse_args()
    global PLAN
    if a.plan:
        PLAN = os.path.join(a.work, "lxl-plan.txt")
        if os.path.exists(PLAN):
            os.remove(PLAN)
        os.environ.update(LXL_PLAN=PLAN, LXL_DETACH="1", LXL_FAKE_TXM="1")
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
            t1 = time.time()
            ans = lsp_check(lx, spec, pdir) if c == 0 else None
            if PLAN and c == 0 and ans is None:   # (its first start may have found code memory missing: relaunch)
                RELAUNCHES.append(f"lsp {lid}")
                ans = lsp_check(lx, spec, pdir)
            caps = sorted((ans or {}).get("result", {}).get("capabilities", {}).keys())
            result(f"{lid} language server answers", ans is not None and "result" in ans,
                   f"{time.time() - t1:.1f}s, " + (",".join(c for c in caps if c in ("completionProvider", "hoverProvider", "definitionProvider")) or str(ans)[:200]))
    if PLAN:
        print(f"\nrelaunches (steps run again after code memory was missing): {len(RELAUNCHES)}: {', '.join(RELAUNCHES)}")
        if LOGS and os.path.exists(PLAN):
            shutil.copy(PLAN, os.path.join(LOGS, "lxl-plan.txt"))
    print(f"\n{len(failed)} failed: {', '.join(failed)}" if failed else "\nall passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
