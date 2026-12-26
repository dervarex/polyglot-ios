#!/bin/bash
# Polyglot for iOS: makes a fresh Debian root (docker.io/library/debian:trixie-slim, arm64) ready for lxl.
# The app runs this once after unpacking, as root inside the root, with the Polyglot files already copied to
# /opt/polyglot (lib.sh, ios-lib.sh, ios/bin/: dpkg-deb, python-launcher, built for aarch64 Linux).
# Running it again is harmless. The e2e test (polyglot/ios/e2e) runs exactly this file too.
set -euo pipefail
w() { mkdir -p "$(dirname "$1")"; rm -f "$1"; cat > "$1"; }

# DNS: lxl answers queries to 127.0.0.53 with the iPad's own resolver (VPNs, private DNS and /etc/hosts of iOS
# included). Docker images have no resolv.conf (docker mounts one).
w /etc/resolv.conf <<<'nameserver 127.0.0.53'
w /etc/hosts <<<$'127.0.0.1 localhost polyglot\n::1 localhost ip6-localhost ip6-loopback'
w /etc/hostname <<<'polyglot'

# apt: no _apt user switch (lxl has one user), no recommends, keep config files, wait for another apt's lock
w /etc/apt/apt.conf.d/99polyglot <<'CONF'
APT::Sandbox::User "root";
APT::Install-Recommends "false";
APT::Install-Suggests "false";
Acquire::Retries "3";
Dpkg::Options { "--force-confdef"; "--force-confold"; };
DPkg::Lock::Timeout "900";
Dpkg::Use-Pty "0";
CONF
# no init system here: never let a dependency pull systemd in
w /etc/apt/preferences.d/polyglot-no-systemd <<'CONF'
Package: systemd systemd-sysv udev libpam-systemd
Pin: release *
Pin-Priority: -1
CONF

# dpkg-deb: Debian's forks a child that writes into a pipe the parent reads, without exec; lxl runs a forked
# child only once the parent waits or execs, so that deadlocks. The replacement does the same in one process
# (anything it does not know goes to the original, kept as dpkg-deb.distrib).
if ! dpkg-divert --list /usr/bin/dpkg-deb | grep -q distrib; then
    dpkg-divert --local --rename --divert /usr/bin/dpkg-deb.distrib --add /usr/bin/dpkg-deb
fi
install -m 755 /opt/polyglot/ios/bin/dpkg-deb /usr/bin/dpkg-deb

# every shell and build: node without its JIT (iOS lets no app make memory executable on its own; V8's
# interpreter works), the prompt, the language
w /etc/profile.d/00-polyglot.sh <<'SH'
# Polyglot base settings (languages add their own polyglot-<id>.sh next to this file)
export LANG=C.UTF-8 DEBIAN_FRONTEND=noninteractive
case " ${NODE_OPTIONS:-} " in *" --jitless "*) ;; *) export NODE_OPTIONS="--jitless${NODE_OPTIONS:+ $NODE_OPTIONS}" ;; esac
# (each compiler cargo runs at once needs its own copy of rustc's code memory: 2, not one per core)
export CARGO_BUILD_JOBS=${CARGO_BUILD_JOBS:-2}
[ -n "${PS1:-}" ] && PS1='\[\e[1;32m\]\w\[\e[0m\] \$ '
SH
mkdir -p /root/projects /tmp /var/tmp && chmod 1777 /tmp /var/tmp
echo "debian trixie-slim (Polyglot iOS)" > /.polyglot-rootfs
echo "setup done"
