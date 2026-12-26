#!/bin/bash
# Copies what the macOS CI needs from this (private) repository into the public mirror dervarex/polyglot-ios
# and pushes it as one commit, so the Mac runs are free there (standard runners cost nothing in public repos).
# Only committed files are copied (git archive HEAD), and only these paths: never .env, knowledge/ or other projects.
#
#   polyglot/ios/public/sync.sh [--mirror DIR] [--run lxl,app,e2e] [--only rust,c] [--txm]
#     --mirror  clone of dervarex/polyglot-ios (default /home/user/polyglot-ios)
#     --run     workflows to start after the push (lxl, app, e2e, jvm); --only: languages for the e2e run;
#     --txm: the e2e run with code memory as on the iPad (LXL_FAKE_TXM=1)
#     --plan: also as the app since 2026-12-25: each lxl run prepares the code plan, then lets the debugger go
#     --session: --plan with steps sharing launches as in the app (one lxl process runs step after step)
#     --selftest rust,java: the app run also runs Settings → Self-Test for these languages in the simulator
#   SESSION_URL=<claude session link> adds a Claude-Session trailer to the commit
# Docs: polyglot/ios/docs/build.md#mac-runs-through-the-public-mirror
set -euo pipefail
MIRROR=/home/user/polyglot-ios RUN= ONLY=
while [ $# -gt 0 ]; do
  case $1 in
    --mirror) MIRROR=$2; shift 2 ;;
    --run) RUN=$2; shift 2 ;;
    --only) ONLY=$2; shift 2 ;;
    --txm) TXM=1; shift ;;
    --plan) PLAN=1; TXM=1; shift ;;
    --session) PLAN=session; TXM=1; shift ;;
    --selftest) SELFTEST=$2; shift 2 ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
SRC=$(git -C "$(dirname "$0")" rev-parse --show-toplevel)
PATHS=(polyglot/ios polyglot/app/src/main/assets/languages
       .github/workflows/polyglot-ios-app.yml .github/workflows/polyglot-ios-e2e.yml .github/workflows/polyglot-linux-layer.yml
       .github/workflows/polyglot-jvm.yml)

case $(git -C "$MIRROR" remote get-url origin 2>/dev/null) in
  *dervarex/polyglot-ios|*dervarex/polyglot-ios.git) ;;
  *) echo "$MIRROR is not a clone of dervarex/polyglot-ios" >&2; exit 1 ;;
esac
[ -z "$(git -C "$SRC" status --porcelain -- "${PATHS[@]}")" ] ||
  echo "note: uncommitted changes in these paths are not copied (only HEAD is)" >&2

# what would go public: refuse anything that looks like a secret
LIST=$(git -C "$SRC" ls-tree -r --name-only HEAD -- "${PATHS[@]}")
if echo "$LIST" | grep -E '(^|/)\.env|\.(pem|p12|key|keystore|jks|mobileprovision)$'; then
  echo "refusing: the files above must not go public" >&2; exit 1
fi
if git -C "$SRC" grep -I -l -E 'ghp_[A-Za-z0-9]{20}|github_pat_|-----BEGIN [A-Z ]*PRIVATE KEY' HEAD -- "${PATHS[@]}" ':(exclude)polyglot/ios/public/sync.sh'; then
  echo "refusing: the files above look like they hold a key" >&2; exit 1
fi

git -C "$MIRROR" fetch -q origin main
git -C "$MIRROR" checkout -q main
git -C "$MIRROR" merge -q --ff-only FETCH_HEAD
rm -rf "$MIRROR/polyglot" "$MIRROR"/.github/workflows/polyglot-*.yml
git -C "$SRC" archive HEAD -- "${PATHS[@]}" | tar -x -C "$MIRROR"
cp "$SRC/polyglot/ios/public/README.md" "$MIRROR/README.md"
git -C "$MIRROR" add -A
REV=$(git -C "$SRC" rev-parse --short HEAD)
if git -C "$MIRROR" diff --cached --quiet; then
  echo "mirror already matches $REV"
else
  TRAILER="Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>${SESSION_URL:+
Claude-Session: $SESSION_URL}"
  git -C "$MIRROR" commit -q -m "Snapshot of the iPad parts at $REV of the private repository" -m "$TRAILER"
  for i in 1 2 3 4; do git -C "$MIRROR" push -q origin main && break; sleep $((i * 4)); done
  echo "pushed $(git -C "$MIRROR" rev-parse --short HEAD) (from $REV)"
fi

for w in ${RUN//,/ }; do
  case $w in
    lxl) f=polyglot-linux-layer.yml ;;
    app) f=polyglot-ios-app.yml ;;
    e2e) f=polyglot-ios-e2e.yml ;;
    jvm) f=polyglot-jvm.yml ;;
    *) echo "unknown workflow $w (lxl, app, e2e, jvm)" >&2; exit 2 ;;
  esac
  if [ "$w" = app ] && [ -n "${SELFTEST:-}" ]; then
    gh api -X POST "repos/dervarex/polyglot-ios/actions/workflows/$f/dispatches" -f ref=main -f "inputs[selftest]=$SELFTEST"
  elif [ "$w" = e2e ]; then
    gh api -X POST "repos/dervarex/polyglot-ios/actions/workflows/$f/dispatches" -f ref=main -f "inputs[only]=${ONLY:-}" -f "inputs[txm]=${TXM:-}" -f "inputs[plan]=${PLAN:-}"
  else
    gh api -X POST "repos/dervarex/polyglot-ios/actions/workflows/$f/dispatches" -f ref=main
  fi
  echo "started $f"
done
