#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
# shellcheck source=lib/greet.sh
. lib/greet.sh

greet "${1:-world}"
