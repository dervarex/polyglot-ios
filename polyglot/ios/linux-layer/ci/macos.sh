#!/bin/bash
# GitHub macOS arm64 runner: build lxl, run the probes, then Linux programs through lxl.
# Every result is a "RESULT ..." line (also in out/results.txt and the job summary).
set -u
cd "$(dirname "$0")/.."
HERE=$PWD
ROOT=$HERE/rootfs
OUT=$HERE/out
mkdir -p "$OUT"
: > "$OUT/results.txt"
res() { echo "RESULT $*" | tee -a "$OUT/results.txt"; }
now() { python3 -c 'import time; print(time.time())'; }
limit() { perl -e 'alarm shift; exec @ARGV or die "exec: $!"' "$@"; }   # macOS has no timeout(1)

# run NAME SECONDS CMD...: output to out/NAME.txt (first 150 lines shown), exit code and time recorded
run() {
    local name=$1 secs=$2; shift 2
    local t0; t0=$(now)
    echo "::group::$name"
    limit "$secs" "$@" > "$OUT/$name.txt" 2>&1
    local code=$?
    head -150 "$OUT/$name.txt"
    echo "::endgroup::"
    res "$name exit=$code time=$(python3 -c "print(round($(now) - $t0, 2))")s"
    return $code
}

echo "== build"
export LXL_BUILD="${GITHUB_SHA:-dev}"
LXL_BUILD=${LXL_BUILD:0:7} ./build.sh || { res "build failed"; exit 1; }
res "build ok"

echo "== probes"
for t in info exec jit tpidr x18; do
    limit 120 build/lxl-probe $t > "$OUT/probe-$t.txt" 2>&1
    code=$?
    cat "$OUT/probe-$t.txt"
    grep '^RESULT' "$OUT/probe-$t.txt" | sed 's/^RESULT //' >> "$OUT/results.txt"
    [ $code -ne 0 ] && res "probe-$t exit=$code"
done

echo "== Debian root + rustc + cargo"
if [ ! -x "$ROOT/opt/rust/bin/cargo" ]; then
    python3 ci/fetch.py "$ROOT" > "$OUT/fetch.txt" 2>&1 || { tail -20 "$OUT/fetch.txt"; res "fetch failed"; exit 1; }
fi
res "root $(du -sh "$ROOT" | cut -f1)"

echo "== test programs (zig cc for aarch64 Linux)"
python3 -m venv "$HERE/venv" && "$HERE/venv/bin/pip" -q install ziglang
ZIG="$HERE/venv/bin/python -m ziglang cc -target aarch64-linux-gnu -O2 -fPIE -pie"
mkdir -p "$ROOT/usr/local/bin"
$ZIG -o "$ROOT/root/hello" test/hello.c && $ZIG -o "$ROOT/root/threads" test/threads.c -lpthread &&
    $ZIG -O1 -o "$ROOT/root/crash" test/crash.c && $ZIG -o "$ROOT/root/spawn" test/spawn.c && $ZIG -o "$ROOT/root/forkstress" test/forkstress.c -lpthread &&
    $ZIG -o "$ROOT/root/net" test/net.c && $ZIG -o "$ROOT/root/misc" test/misc.c && $ZIG -o "$ROOT/root/alarm" test/alarm.c &&
    $ZIG -o "$ROOT/root/execsig" test/execsig.c && $ZIG -o "$ROOT/root/sleepabs" test/sleepabs.c &&
    $ZIG -o "$ROOT/root/epollet" test/epollet.c -lpthread && $ZIG -o "$ROOT/root/forkepoll" test/forkepoll.c -lpthread &&
    $ZIG -o "$ROOT/root/x18" test/x18.c && $ZIG -o "$ROOT/root/jit" test/jit.c -lpthread && $ZIG -o "$ROOT/root/fault" test/fault.c &&
    $ZIG -o "$ROOT/usr/local/bin/cc" tools/cc.c || res "test programs failed to build"
mkdir -p "$ROOT/root/hello-rs"
cat > "$ROOT/root/hello-rs/main.rs" <<'RS'
fn main() {
    let v: Vec<u64> = (1..=10).collect();
    println!("hello from rustc on lxl, sum = {}", v.iter().sum::<u64>());
}
RS
rm -rf "$ROOT/root/cargo-test" && cp -R test/cargo-test "$ROOT/root/cargo-test"
rm -rf "$ROOT/root/cargo-net" && cp -R test/cargo-net "$ROOT/root/cargo-net"

export LXL_STATS=1
L="build/lxl --root $ROOT --"
run hello 60 $L /root/hello a b
grep -q '^done' "$OUT/hello.txt" && res "hello output ok" || res "hello output WRONG"
run threads 120 $L /root/threads
grep -q ': ok' "$OUT/threads.txt" && res "threads output ok" || res "threads output WRONG"
run ls 60 $L ls -la /usr
run rustc-version 120 $L /opt/rust/bin/rustc --version
grep -q '^rustc 1' "$OUT/rustc-version.txt" && res "rustc-version output ok" || res "rustc-version output WRONG"
rm -f "$ROOT/tmp/main.o"
run rustc-obj 600 $L /opt/rust/bin/rustc --emit=obj -o /tmp/main.o /root/hello-rs/main.rs
[ -s "$ROOT/tmp/main.o" ] && res "rustc-obj main.o $(wc -c < "$ROOT/tmp/main.o") bytes" || res "rustc-obj no main.o"
res "rustc-obj $(grep -a 'lxl: exit' "$OUT/rustc-obj.txt" | tail -1)"
run rustc-obj-O 600 $L /opt/rust/bin/rustc -O --emit=obj -o /tmp/main-O.o /root/hello-rs/main.rs
# the same 3 more times: crashes that come and go (x18, TPIDR_EL0 lost on a thread switch) show up here
for i in 1 2 3; do run "rustc-obj-repeat-$i" 600 $L /opt/rust/bin/rustc --emit=obj -o /tmp/r.o /root/hello-rs/main.rs; done
run spawn 120 $L /root/spawn
grep -q '^spawn: ok' "$OUT/spawn.txt" && res "spawn output ok" || res "spawn output WRONG"
run forkstress 120 build/lxl --root $ROOT --timeout 100 -- /root/forkstress
grep -q '^forkstress: ok' "$OUT/forkstress.txt" && res "forkstress output ok" || res "forkstress output WRONG"
# small system-call tests (each one prints ok or FAIL per check)
for t in misc alarm execsig sleepabs epollet forkepoll x18 jit fault; do
    run $t 60 build/lxl --root $ROOT --timeout 50 -- /root/$t
    grep -q "^$t: .*ok" "$OUT/$t.txt" && ! grep -q FAIL "$OUT/$t.txt" && res "$t output ok" || res "$t output WRONG"
done
# JIT memory as on the iPad (RX + writable alias): store places into it get stubs after their first store
for t in jit fault; do
    LXL_FAKE_TXM=1 run $t-txm 60 build/lxl --root $ROOT --timeout 50 -- /root/$t
    grep -q "^$t: .*ok" "$OUT/$t-txm.txt" && ! grep -q FAIL "$OUT/$t-txm.txt" && res "$t-txm output ok" || res "$t-txm output WRONG"
done
grep -q "(kept)" "$OUT/jit-txm.txt" && res "jit-txm code cache kept for the next program" || res "jit-txm code cache NOT kept"
grep -h "JIT memory\|^jit: ok" "$OUT/jit.txt" "$OUT/jit-txm.txt" | sed 's/^/  /' >> "$OUT/results.txt" || true
# network: TCP/UDP on 127.0.0.1, names through lxl's DNS, a TCP connection to crates.io
run net 120 build/lxl --root $ROOT --timeout 100 -- /root/net --strict crates.io 443
grep -q '^net: ok' "$OUT/net.txt" && res "net output ok" || res "net output WRONG"
rm -f "$ROOT/tmp/hello-rs"
run rustc-link 600 $L /opt/rust/bin/rustc -o /tmp/hello-rs /root/hello-rs/main.rs
run hello-rs 60 $L /tmp/hello-rs
grep -q 'sum = 55' "$OUT/hello-rs.txt" && res "hello-rs output ok" || res "hello-rs output WRONG"
# cargo: a package with a path dependency, a build script and a test; it forks rustc from several threads
LC="build/lxl --root $ROOT --cwd /root/cargo-test --timeout 150 --"
run cargo-version 120 $L cargo --version
run cargo-build 180 $LC cargo build --offline
run cargo-run 180 $LC cargo run --offline
grep -q 'sum = 55, built by build.rs' "$OUT/cargo-run.txt" && res "cargo-run output ok" || res "cargo-run output WRONG"
run cargo-test 180 $LC cargo test --offline
grep -q 'test result: ok. 1 passed' "$OUT/cargo-test.txt" && res "cargo-test output ok" || res "cargo-test output WRONG"
run cargo-release 180 $LC cargo run --release --offline
grep -q 'sum = 55' "$OUT/cargo-release.txt" && res "cargo-release output ok" || res "cargo-release output WRONG"
# cargo with a crate from crates.io (HTTPS: sockets, DNS, the root's CA bundle), downloaded afresh
rm -rf "$ROOT/tmp/cargo-home" "$ROOT/root/cargo-net/target"
run cargo-net 300 build/lxl --root $ROOT --cwd /root/cargo-net --env CARGO_HOME=/tmp/cargo-home --timeout 280 -- cargo run
grep -q 'itoa from crates.io says 49152' "$OUT/cargo-net.txt" && res "cargo-net output ok" || res "cargo-net output WRONG"
if ! grep -q "RESULT cargo-build exit=0 " "$OUT/results.txt"; then   # the same without holding threads at fork
    rm -rf "$ROOT/root/cargo-test/target"
    LXL_NO_HOLD=1 run cargo-build-nohold 180 $LC cargo build --offline
fi

# the code plan as the app uses it since 2026-12-25 (docs/code-plan.md): each run a launch that prepares the plan
# and lets the (fake) debugger go at once, starting from no plan. A run that found code memory missing runs once
# more (the relaunch); the second must pass.
PLAN=$OUT/lxl-plan.txt
rm -f "$PLAN"
plan_run() {   # NAME SECONDS CMD...
    local name=$1 secs=$2; shift 2
    LXL_FAKE_TXM=1 LXL_PLAN=$PLAN LXL_DETACH=1 LXL_STATS=1 run "$name-plan" "$secs" "$@"
    if grep -q "prepared at launch (relaunch" "$OUT/$name-plan.txt"; then
        res "$name-plan: code memory missing, relaunch"
        LXL_FAKE_TXM=1 LXL_PLAN=$PLAN LXL_DETACH=1 LXL_STATS=1 run "$name-plan-2" "$secs" "$@"
        grep -q "prepared at launch (relaunch" "$OUT/$name-plan-2.txt" && res "$name-plan-2 STILL missing code memory"
    fi
}
plan_run hello 60 build/lxl --root $ROOT --timeout 50 -- /root/hello a b
plan_run spawn 120 build/lxl --root $ROOT --timeout 100 -- /root/spawn
plan_run rustc 600 $L /opt/rust/bin/rustc --emit=obj -o /tmp/main.o /root/hello-rs/main.rs
rm -rf "$ROOT/root/cargo-test/target"
plan_run cargo 300 $LC cargo build --offline
for t in jit fault; do plan_run $t 60 build/lxl --root $ROOT --timeout 50 -- /root/$t; done
grep -h "prepared .* MB\|loads into" "$OUT"/*-plan*.txt | sort | uniq -c | sed 's/^/  /' >> "$OUT/results.txt" || true
# failures: the same again with a system call trace (last lines)
for n in hello threads rustc-version rustc-obj spawn rustc-link cargo-build; do
    if ! grep -q "RESULT $n exit=0 \|RESULT $n exit=3 " "$OUT/results.txt"; then
        echo "::group::trace $n"
        case $n in
            hello) cmd="/root/hello" ;; threads) cmd="/root/threads" ;;
            rustc-version) cmd="/opt/rust/bin/rustc --version" ;;
            rustc-obj) cmd="/opt/rust/bin/rustc --emit=obj -o /tmp/main.o /root/hello-rs/main.rs" ;;
            spawn) cmd="/root/spawn" ;; rustc-link) cmd="/opt/rust/bin/rustc -o /tmp/hello-rs /root/hello-rs/main.rs" ;;
            cargo-build) rm -rf "$ROOT/root/cargo-test/target"; cmd="cargo build --offline" ;;
        esac
        limit 300 build/lxl --trace --timeout 120 --root "$ROOT" --cwd /root/cargo-test -- $cmd > "$OUT/trace-$n.txt" 2>&1
        grep -v "x18 left" "$OUT/trace-$n.txt" | grep -v "^lxl: *\[" | grep -iv "^lxl: \(open\|mmap\|loaded\|patched\|code memory\)" | tail -60
        tail -80 "$OUT/trace-$n.txt"
        echo "::endgroup::"
    fi
done

echo "== iPad test sequence on this Mac (plain, then with code memory as on iOS 26: RX + writable alias)"
mkdir -p "$HERE/bundle"
limit 600 python3 ci/pack-rootfs.py "$ROOT" "$HERE/bundle/rootfs.tar.gz" > "$OUT/pack.txt" 2>&1 && res "pack $(cat "$OUT/pack.txt")" || res "pack failed"
rm -rf "$HERE/docs"; mkdir -p "$HERE/docs"
export LXL_TESTS_MAX_S=150
run tests-plain 1200 build/lxl-tests "$HERE/bundle" "$HERE/docs"
grep -E '^(ok|FAIL|SKIP|STOP|NOTE)' "$OUT/tests-plain.txt" | sed 's/^/plain: /' >> "$OUT/results.txt"
LXL_FAKE_TXM=1 run tests-txm 1200 build/lxl-tests "$HERE/bundle" "$HERE/docs"
grep -E '^(ok|FAIL|SKIP|STOP|NOTE)' "$OUT/tests-txm.txt" | sed 's/^/txm: /' >> "$OUT/results.txt"

echo "== iPad app"
if LXL_BUILD=${LXL_BUILD:0:7} ci/ios.sh "$HERE/bundle/rootfs.tar.gz" "$HERE/build-ios" > "$OUT/ios.txt" 2>&1; then
    res "ipa $(ls -la "$HERE/build-ios/LxlTest.ipa" | awk '{print $5}') bytes"
else
    grep -E "error|FAILED" "$OUT/ios.txt" | head -60; tail -15 "$OUT/ios.txt"; res "ipa build failed"
fi

{ echo '```'; cat "$OUT/results.txt"; echo '```'; } >> "${GITHUB_STEP_SUMMARY:-/dev/null}"
echo "== results"
cat "$OUT/results.txt"
