# Polyglot for iOS: helpers for install scripts, sourced after lib.sh (see polyglot/ios/docs/languages.md).

# python_launcher [3.X]: Debian's /usr/bin/python3.X is a fixed-address program (not PIE) that lxl cannot load.
# The same interpreter is in libpython3.X.so: install that, move Debian's program aside with dpkg-divert (dpkg
# then puts it there on every install/upgrade) and put the PIE launcher in its place, before python3 itself is
# installed (its install scripts run python).
python_launcher() {
  local v=${1:-}
  if [ -z "$v" ]; then
    apt_lists
    v=$({ apt-cache depends python3 2>/dev/null || true; } | grep -o 'python3\.[0-9]*' | head -1 | sed 's/^python//')
    [ -n "$v" ] || { echo "python_launcher: cannot tell the Python version" >&2; return 1; }
  fi
  POLYGLOT_PY_READY=1 apt_install "libpython$v"
  if ! dpkg-divert --list "/usr/bin/python$v" | grep -q distrib; then
    dpkg-divert --local --rename --divert "/usr/bin/python$v.distrib" --add "/usr/bin/python$v"
  fi
  install -m 755 /opt/polyglot/ios/bin/python-launcher "/usr/bin/python$v"
}

# apt_install as in lib.sh, but when what it installs brings a Python interpreter (python3.X-minimal, e.g. as a
# dependency of node-gyp or cmake's tools), the launcher goes in first: that package's install script runs it.
eval "_polyglot_apt_install() $(declare -f apt_install | sed 1d)"
apt_install() {
  if [ -z "${POLYGLOT_PY_READY:-}" ]; then
    # (the lists as lib.sh wants them: "any list there" let an update that was cut off leave some, and the
    # simulated install below then failed; under pipefail that ended the install script without a word)
    apt_lists
    local v
    v=$({ apt-get -s install --no-install-recommends "$@" 2>/dev/null || true; } | sed -n 's/^Inst python\(3\.[0-9]*\)-minimal .*/\1/p' | head -1)
    if [ -n "$v" ] && ! dpkg-divert --list "/usr/bin/python$v" | grep -q distrib; then
      echo "==> $* brings Python $v: its launcher first"
      POLYGLOT_PY_READY=1 python_launcher "$v"
    fi
  fi
  _polyglot_apt_install "$@"
}
