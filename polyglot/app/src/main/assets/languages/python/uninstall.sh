rm -f /usr/local/bin/pg-venv
apt_remove python3-pylsp python3-pyflakes python3-autopep8 python3-pip python3-venv python3-dev python-is-python3
echo "Python itself stays: Debian's own tools need it."
