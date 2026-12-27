#!/usr/bin/env bash
# Kills the downstream under a running stream and starts it again, and prints what the relay
# reported before, during and after, with its log: a quick look at a change to session, retry or
# shutdown code. The checks themselves are in scripts/test-e2e.sh. Takes about 25 s.
#
#   bash scripts/try-failure.sh plain|bonded
#
# Exits 1 if the relay did not recover or did not stop cleanly. Needs curl, jq, objs/goryu
# (scripts/build-local.sh) and objs/bonded-caller (built by any scripts/test-e2e.sh scenario).
# TRY_PORT is the first of five spare ports (default 23910; bonded uses the five after them).
set -euo pipefail

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BIN="${GORYU_PATH:-$REPO_DIR/objs/goryu}"
LIB_DIR="${GORYU_LIB_DIR:-$REPO_DIR/objs/lib}"
CALLER="${BONDED_CALLER_PATH:-$REPO_DIR/objs/bonded-caller}"
IN="${TRY_PORT:-23910}"
case "${1:-}" in
    plain) type=plain ;;
    bonded) type=broadcast; IN=$((IN + 5)) ;;
    *) echo "Usage: $0 plain|bonded" >&2; exit 2 ;;
esac
for program in "$BIN" "$CALLER"; do
    [[ -x "$program" ]] || { echo "ERROR: $program is missing; see the top of $0" >&2; exit 2; }
done
[[ -n "${GORYU_PATH:-}" || "$(cat "$BIN.sha" 2>/dev/null)" == \
    "$(bash "$REPO_DIR/scripts/source-sha.sh" src scripts/goryu.Dockerfile)" ]] ||
    echo "WARNING: objs/goryu is not built from the current src/; run scripts/build-local.sh" >&2
OUT=$((IN + 1)) STATUS=$((IN + 2))

WORK="$(mktemp -d)"
relay="" downstream="" caller=""
cleanup() {
    local rc=$?
    echo "== relay log"
    cat "$WORK/relay.log" 2>/dev/null || true
    ((rc == 0)) || echo "FAIL: the relay did not recover or stop cleanly" >&2
    for pid in $relay $downstream $caller; do kill -9 "$pid" 2>/dev/null || true; done
    rm -rf "$WORK"
}
trap cleanup EXIT

# The library path is set for these programs only: with it, curl loads the bundled libcrypto.
start_downstream() {
    LD_LIBRARY_PATH="$LIB_DIR" "$BIN" "$WORK/down.json" >>"$WORK/down.log" 2>&1 &
    downstream=$!
}
status() { curl -s -m 3 "http://127.0.0.1:$STATUS/status"; }
show() {
    echo "== $1"
    status | jq -c '.streamStates[] | {outputConnected, retryFailures, forwardedBytes, lastError, legs: (.input.legs | length)}'
}
wait_connected() { # wait_connected <true|false> <seconds>
    local end=$((SECONDS + $2))
    while ((SECONDS < end)); do
        status | jq -e ".streamStates[0].outputConnected == $1" >/dev/null && return 0
        sleep 0.2
    done
    echo "FAIL: outputConnected is not $1 after $2 s" >&2
    exit 1
}
forwarded() { status | jq '.streamStates[0].forwardedBytes'; }

# The downstream is a second goryu, in serve mode.
cat >"$WORK/relay.json" <<EOF
{"input_host":"127.0.0.1","input_port":$IN,"output_host":"127.0.0.1","output_port":$OUT,"status_port":$STATUS,"passphrase":""}
EOF
cat >"$WORK/down.json" <<EOF
{"input_host":"127.0.0.1","input_port":$OUT,"reader_port":$((IN + 3)),"status_port":$((IN + 4)),"passphrase":""}
EOF
start_downstream
LD_LIBRARY_PATH="$LIB_DIR" "$BIN" "$WORK/relay.json" >"$WORK/relay.log" 2>&1 &
relay=$!
sleep 1
LD_LIBRARY_PATH="$LIB_DIR" "$CALLER" --port "$IN" --streamid demo/try --type "$type" \
    --locals 127.0.0.1,127.0.0.2 --sequence 4000 >"$WORK/caller.log" 2>&1 &
caller=$!

wait_connected true 10
sleep 2
show "streaming"
kill -9 "$downstream"
wait "$downstream" 2>/dev/null || true # keeps bash from reporting the kill
wait_connected false 10
sleep 4
show "downstream killed"
start_downstream
wait_connected true 25 # the longest retry delay is 16 s, and a connect attempt takes 3 s
before="$(forwarded)"
sleep 2
show "downstream back"
(($(forwarded) > before)) || { echo "FAIL: nothing is forwarded after the reconnect" >&2; exit 1; }

kill "$relay"
for ((i = 0; i < 50; i++)); do kill -0 "$relay" 2>/dev/null || break; sleep 0.2; done
! kill -0 "$relay" 2>/dev/null || { echo "FAIL: still running 10 s after SIGTERM" >&2; exit 1; }
rc=0
wait "$relay" || rc=$?
echo "== relay stopped, exit $rc"
((rc == 0)) || exit 1
