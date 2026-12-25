#!/usr/bin/env python3
"""Packs the Linux root directory for the iPad app: rootfs.tar.gz (GNU tar format, read by app/untar.c).
Leaves out what the tests do not need: rustc's proc-macro libraries, sanitizer runtimes, docs.
usage: pack-rootfs.py ROOTFS OUT.tar.gz"""
import os, sys, tarfile, fnmatch

SKIP = ["opt/rust/lib/lib*macro*", "opt/rust/lib/lib*derive*", "opt/rust/lib/lib*_impl-*",
        "opt/rust/lib/rustlib/*/lib/librustc-stable_rt.*", "usr/share/doc/*", "usr/share/man/*",
        "usr/share/locale/*", "usr/share/info/*", "opt/rust/share/*", "opt/rust/etc/*",
        # what the tests built on the Mac
        "root/cargo-test/target", "root/cargo-test/Cargo.lock", "root/cargo-net/target", "tmp/*",
        # sanitizer and profiling libraries are not used
        "usr/lib/gcc/*/*/lib*san*", "usr/lib/gcc/*/*/libgcov*"]

def skip(rel):
    return any(fnmatch.fnmatch(rel, p) for p in SKIP)

def main():
    root, out = sys.argv[1], sys.argv[2]
    n = 0
    with tarfile.open(out, "w:gz", format=tarfile.GNU_FORMAT, compresslevel=6) as t:
        for d, dirs, files in os.walk(root):
            dirs.sort()
            for name in sorted(dirs) + sorted(files):
                full = os.path.join(d, name)
                rel = os.path.relpath(full, root)
                if skip(rel):
                    if name in dirs:
                        dirs.remove(name)
                    continue
                info = t.gettarinfo(full, arcname=rel)
                info.uid = info.gid = 0
                info.uname = info.gname = "root"
                if info.isreg():
                    with open(full, "rb") as f:
                        t.addfile(info, f)
                else:
                    t.addfile(info)
                n += 1
    print(f"{n} entries, {os.path.getsize(out) >> 20} MB")

main()
