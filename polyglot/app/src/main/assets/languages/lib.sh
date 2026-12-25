# Helpers for language install/uninstall scripts (sourced before the script runs, with set -euo pipefail).
# Scripts run as root inside the Debian system, in their language folder (/opt/polyglot/languages/<id>).
export DEBIAN_FRONTEND=noninteractive
ARCH=$(dpkg --print-architecture)   # arm64 | amd64 (Debian names)
UARCH=$(uname -m)                   # aarch64 | x86_64
case "$ARCH" in arm64) GOARCH=arm64; RARCH=aarch64 ;; amd64) GOARCH=amd64; RARCH=x86_64 ;; *) echo "unsupported architecture $ARCH" >&2; exit 1 ;; esac
export ARCH UARCH GOARCH RARCH

# apt_install pkg... : installs Debian packages (refreshes the package lists if they are older than a day)
apt_install() {
  # no init system under proot, and systemd's setup scripts crash it: never let a dependency pull it in
  [ -f /etc/apt/preferences.d/polyglot-no-systemd ] || printf 'Package: systemd systemd-sysv udev libpam-systemd\nPin: release *\nPin-Priority: -1\n' \
    > /etc/apt/preferences.d/polyglot-no-systemd
  # wait for another apt/dpkg (a second install, apt in the terminal) instead of failing on its lock
  [ -f /etc/apt/apt.conf.d/90polyglot-lock ] || echo 'DPkg::Lock::Timeout "900";' > /etc/apt/apt.conf.d/90polyglot-lock
  # finish an install that was interrupted (e.g. the app was closed while installing)
  dpkg --configure -a >/dev/null 2>&1 || dpkg --configure -a
  apt-get install -y -f >/dev/null 2>&1 || true
  if [ -z "$(find /var/lib/apt/lists -maxdepth 1 -name '*Packages*' -mmin -1440 2>/dev/null | head -1)" ]; then
    apt-get update
  fi
  apt-get install -y --no-install-recommends "$@"
}

# apt_remove pkg... : removes packages and what only they needed
apt_remove() {
  apt-get remove -y --purge "$@" || true
  apt-get autoremove -y --purge || true
}

# fetch url file : download with retries
fetch() {
  echo "Downloading $1"
  curl -fL --retry 4 --retry-delay 3 --connect-timeout 30 -o "$2" "$1"
}

# profile id 'lines' : environment for every shell/build (written to /etc/profile.d/polyglot-<id>.sh)
profile() {
  printf '%s\n' "$2" > "/etc/profile.d/polyglot-$1.sh"
  # shellcheck disable=SC1090
  . "/etc/profile.d/polyglot-$1.sh"
}

# unprofile id : removes what profile wrote
unprofile() { rm -f "/etc/profile.d/polyglot-$1.sh"; }

# npm_global pkg... : global npm packages (into /usr/local)
npm_global() { npm install -g --no-audit --no-fund --loglevel=error "$@"; }

# pin a launcher script: wrapper name 'command line'
wrapper() {
  printf '#!/bin/sh\nexec %s "$@"\n' "$2" > "/usr/local/bin/$1"
  chmod 755 "/usr/local/bin/$1"
}
