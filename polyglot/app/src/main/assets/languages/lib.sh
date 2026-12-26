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
  apt_lists
  local fresh=0
  [ "$POLYGLOT_APT_LISTS" = fresh ] && fresh=1
  # finish an install that was cut off (the app closed, a program that needed a relaunch): configure what was
  # unpacked, and fetch what that needs and was not unpacked yet. (dpkg --configure alone fails on the missing
  # ones, and stopping there left every later install failing the same way.)
  if dpkg --configure -a >/dev/null 2>&1; then
    apt-get install -y -f >/dev/null 2>&1 || true
  else
    echo "==> finishing an install that was cut off"
    apt-get install -y -f
  fi
  local log=/tmp/polyglot-apt-install.log rc
  apt-get install -y --no-install-recommends "$@" 2>&1 | tee "$log" && return 0
  rc=${PIPESTATUS[0]}
  # lists from earlier today (or kept by mistake) can name packages the mirror has replaced since: fetch them
  # anew and try once more
  if [ "$fresh" = 1 ] && grep -qE "404 +Not Found|Unable to fetch some archives|Unable to locate package|has no installation candidate" "$log"; then
    apt_update clean
    POLYGLOT_APT_LISTS=updated
    apt-get install -y --no-install-recommends "$@"
  else
    return "$rc"
  fi
}

# apt_lists: makes sure the package lists are complete and from the last day (once per script). The lists' own
# times are the server's, often weeks old: a stamp of ours, touched only after an update that worked, says when
# they were last updated; an update that was cut off leaves no stamp (and maybe only some lists), so it runs again.
apt_lists() {
  [ -n "${POLYGLOT_APT_LISTS:-}" ] && return 0
  if [ -z "$(find /var/lib/apt/lists -maxdepth 1 -name '*Packages*' 2>/dev/null | head -1)" ] ||
     [ -z "$(find /var/lib/apt/lists -maxdepth 1 -name .polyglot-updated -mmin -1440 2>/dev/null)" ]; then
    apt_update
    POLYGLOT_APT_LISTS=updated
  else
    POLYGLOT_APT_LISTS=fresh
  fi
}

# apt_update: refreshes the package lists. Lists apt cannot use (expired, not valid yet, broken: what an update
# that was cut off can leave) are removed and fetched again once. Fails with apt's exit code.
# "apt_update clean": starts without the old lists (apt asks the server "changed since <the list's time>?", so a
# list whose time is newer than its content is never fetched again: the iPad app unpacked Debian without file
# times until 2026-12-25 and kept the image's lists until they expired).
apt_update() {
  local log=/tmp/polyglot-apt-update.log rc
  rm -f /var/lib/apt/lists/.polyglot-updated
  [ "${1:-}" = clean ] && rm -rf /var/lib/apt/lists/*
  apt-get update 2>&1 | tee "$log" && ! grep -q "^E: " "$log" && { touch /var/lib/apt/lists/.polyglot-updated; return 0; }
  rc=${PIPESTATUS[0]}; [ "$rc" = 0 ] && rc=100
  grep -qE "is expired|is not valid yet|Hash Sum mismatch|unexpected size|isn't valid|NOSPLIT" "$log" || return "$rc"
  echo "==> the package lists could not be used: fetching them again from scratch"
  rm -rf /var/lib/apt/lists/*
  apt-get update 2>&1 | tee "$log" && ! grep -q "^E: " "$log" && { touch /var/lib/apt/lists/.polyglot-updated; return 0; }
  rc=${PIPESTATUS[0]}; [ "$rc" = 0 ] && rc=100
  if grep -qE "is expired|is not valid yet" "$log"; then
    echo "==> Debian's package lists still look expired or not valid yet. Linux sees the time as" \
         "$(date -u '+%Y-%m-%d %H:%M UTC'): if that is not now, the device's date and time are off."
  fi
  return "$rc"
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
