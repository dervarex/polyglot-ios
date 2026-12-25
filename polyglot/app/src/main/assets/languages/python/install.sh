apt_install python3 python3-pip python3-venv python3-dev python-is-python3 \
  python3-pylsp python3-pyflakes python3-autopep8
# pg-venv: creates .venv on first use and (re)installs requirements.txt when it changed
cat > /usr/local/bin/pg-venv <<'SH'
#!/bin/sh
set -e
[ -x .venv/bin/python ] || python3 -m venv .venv
if [ -f requirements.txt ] && [ requirements.txt -nt .venv/.requirements-installed ]; then
  .venv/bin/pip install --disable-pip-version-check -q -r requirements.txt
  touch .venv/.requirements-installed
fi
SH
chmod 755 /usr/local/bin/pg-venv
