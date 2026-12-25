#!/usr/bin/env python3
"""Fetch a small Debian 13 (trixie) arm64 root and the official aarch64 Linux rustc and cargo into DIR.

Usage: fetch.py DIR [--rust VERSION]
Packages: coreutils, dash, rustc's libraries and what linking needs (binutils, libc6-dev, libgcc-14-dev; not
gcc itself: its programs are fixed-address, lxl's tools/cc.c links instead), with their Depends resolved from
the Packages index. The symlink Debian makes when installing dash (sh) is made here. For the network:
ca-certificates (its install script's bundle /etc/ssl/certs/ca-certificates.crt made here), /etc/hosts,
/etc/nsswitch.conf and an /etc/resolv.conf naming lxl's DNS (127.0.0.53: lxl answers with the host's resolver).
"""
import io, lzma, os, sys, tarfile, urllib.request

MIRROR = "https://deb.debian.org/debian"
SUITE = "trixie"
ROOTS = ["coreutils", "dash", "libc6", "libgcc-s1", "libstdc++6", "zlib1g", "libzstd1", "binutils", "libc6-dev", "libgcc-14-dev"]
# only the certificates themselves (its Depends, openssl and debconf, are for its install script)
NO_DEPS = ["ca-certificates"]
# what libgcc-14-dev and binutils pull in but linking does not need (sanitizer and profiling runtimes)
LEAVE_OUT = {"libasan8", "libtsan2", "libhwasan0", "liblsan0", "libubsan1", "libgprofng0"}


def get(url):
    with urllib.request.urlopen(url, timeout=120) as r:
        return r.read()


def packages():
    text = lzma.decompress(get(f"{MIRROR}/dists/{SUITE}/main/binary-arm64/Packages.xz")).decode()
    index = {}
    for block in text.split("\n\n"):
        fields, key = {}, None
        for line in block.splitlines():
            if line.startswith(" ") and key:
                fields[key] += line
            elif ":" in line:
                key, _, value = line.partition(":")
                fields[key] = value.strip()
        if "Package" in fields:
            index.setdefault(fields["Package"], fields)
    return index


def closure(index, roots):
    seen, todo = [], list(roots)
    while todo:
        name = todo.pop()
        if name in seen or name not in index:
            continue
        seen.append(name)
        deps = index[name].get("Pre-Depends", "") + "," + index[name].get("Depends", "")
        for dep in deps.split(","):
            first = dep.split("|")[0].strip().split(" ")[0].split(":")[0]
            if first:
                todo.append(first)
    return seen


def extract_deb(data, dest):
    assert data[:8] == b"!<arch>\n", "not a .deb"
    pos = 8
    while pos < len(data):
        name = data[pos:pos + 16].decode().strip().rstrip("/")
        size = int(data[pos + 48:pos + 58].decode().strip())
        body = data[pos + 60:pos + 60 + size]
        pos += 60 + size + (size & 1)
        if name.startswith("data.tar"):
            with tarfile.open(fileobj=io.BytesIO(body)) as t:
                kw = {"filter": "fully_trusted"} if hasattr(tarfile, "fully_trusted_filter") else {}
                t.extractall(dest, **kw)
            return
    raise RuntimeError("no data.tar in .deb")


def net_files(dest, index):
    """CA certificates and the name lookup files (see the docstring)"""
    for name in NO_DEPS:
        print("deb", name, index[name]["Version"], flush=True)
        extract_deb(get(f"{MIRROR}/{index[name]['Filename']}"), dest)
    certs = f"{dest}/usr/share/ca-certificates"
    pems = sorted(os.path.join(d, f) for d, _, fs in os.walk(certs) for f in fs if f.endswith(".crt"))
    os.makedirs(f"{dest}/etc/ssl/certs", exist_ok=True)
    with open(f"{dest}/etc/ssl/certs/ca-certificates.crt", "w") as out:
        for p in pems:
            out.write(open(p).read().rstrip("\n") + "\n")
    files = {
        "etc/resolv.conf": "# answered by lxl with the system's resolver (127.0.0.53 is not a real server)\n"
                           "nameserver 127.0.0.53\noptions timeout:5 attempts:2\n",
        "etc/hosts": "127.0.0.1\tlocalhost\n::1\t\tlocalhost ip6-localhost ip6-loopback\n",
        "etc/nsswitch.conf": "passwd: files\ngroup: files\nhosts: files dns\n",
    }
    for rel, text in files.items():
        with open(f"{dest}/{rel}", "w") as f:
            f.write(text)
    print("certificates", len(pems), flush=True)


def main():
    dest = os.path.abspath(sys.argv[1])
    rust = sys.argv[sys.argv.index("--rust") + 1] if "--rust" in sys.argv else "1.85.0"
    os.makedirs(dest, exist_ok=True)
    # merged /usr, as base-files sets it up
    for d in ["lib", "bin", "sbin"]:
        os.makedirs(f"{dest}/usr/{d}", exist_ok=True)
        if not os.path.lexists(f"{dest}/{d}"):
            os.symlink(f"usr/{d}", f"{dest}/{d}")
    for d in ["tmp", "root", "etc", "dev", "proc"]:
        os.makedirs(f"{dest}/{d}", exist_ok=True)
    index = packages()
    for name in closure(index, ROOTS):
        if name in LEAVE_OUT:
            continue
        print("deb", name, index[name]["Version"], flush=True)
        extract_deb(get(f"{MIRROR}/{index[name]['Filename']}"), dest)
    net_files(dest, index)
    # made by update-alternatives / dash's install scripts on a real system
    for link, target in [("usr/bin/sh", "dash")]:
        if not os.path.lexists(f"{dest}/{link}"):
            os.symlink(target, f"{dest}/{link}")
    kw = {"filter": "fully_trusted"} if hasattr(tarfile, "fully_trusted_filter") else {}
    for comp, sub in [("rustc", "rustc"), ("rust-std", "rust-std-aarch64-unknown-linux-gnu"), ("cargo", "cargo")]:
        name = f"{comp}-{rust}-aarch64-unknown-linux-gnu"
        print(comp, rust, flush=True)
        with tarfile.open(fileobj=io.BytesIO(get(f"https://static.rust-lang.org/dist/{name}.tar.xz"))) as t:
            prefix = f"{name}/{sub}/"
            for m in t.getmembers():
                if m.name.startswith(prefix):
                    m.name = "opt/rust/" + m.name[len(prefix):]
                    t.extract(m, dest, **kw)
    # in PATH (cargo runs "rustc"; rustc finds its libraries from where it really is)
    os.makedirs(f"{dest}/usr/local/bin", exist_ok=True)
    for b in ["rustc", "rustdoc", "cargo"]:
        if not os.path.lexists(f"{dest}/usr/local/bin/{b}"):
            os.symlink(f"/opt/rust/bin/{b}", f"{dest}/usr/local/bin/{b}")
    print("done", dest)


if __name__ == "__main__":
    main()
