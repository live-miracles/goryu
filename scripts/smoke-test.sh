#!/usr/bin/env bash
# Builds goryu, starts it and checks that /status answers. It runs with the repo's goryu.json
# but for the ports, so a Goryu already running on this machine is not in the way.
#
# SMOKE_PORT is the first of three spare ports (default 23900).
set -euo pipefail

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BIN_PATH="${GORYU_PATH:-$REPO_DIR/objs/goryu}"
LIB_DIR="${GORYU_LIB_DIR:-$REPO_DIR/objs/lib}"
INPUT_PORT="${SMOKE_PORT:-23900}"
OUTPUT_PORT=$((INPUT_PORT + 1))
STATUS_PORT=$((INPUT_PORT + 2))

bash "$REPO_DIR/scripts/build-local.sh"

relay_env=()
if [[ -d "$LIB_DIR" ]]; then
    relay_env=(env "LD_LIBRARY_PATH=$LIB_DIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}")
fi

relay_pid=""
WORK_DIR="$(mktemp -d)"
config="$WORK_DIR/goryu.json"
usage_out="$WORK_DIR/usage.txt"
relay_log="$WORK_DIR/goryu.log"
status_json="$WORK_DIR/status.json"
cleanup() {
    rm -rf "$WORK_DIR"
    if [[ -n "$relay_pid" ]]; then
        kill "$relay_pid" >/dev/null 2>&1 || true
        wait "$relay_pid" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

if "${relay_env[@]}" "$BIN_PATH" >"$usage_out" 2>&1; then
    echo "ERROR: expected usage invocation to fail" >&2
    exit 1
fi
grep -q "Usage:" "$usage_out"

python3 - "$REPO_DIR/goryu.json" "$INPUT_PORT" "$OUTPUT_PORT" "$STATUS_PORT" >"$config" <<'PY'
import json
import sys
cfg = json.load(open(sys.argv[1]))
cfg.update(zip(("input_port", "output_port", "status_port"), map(int, sys.argv[2:])))
print(json.dumps(cfg))
PY
"${relay_env[@]}" "$BIN_PATH" "$config" >"$relay_log" 2>&1 &
relay_pid="$!"

for _ in $(seq 1 20); do
    if ! kill -0 "$relay_pid" >/dev/null 2>&1; then
        echo "ERROR: relay process exited before status became healthy" >&2
        cat "$relay_log" >&2
        exit 1
    fi
    if curl -fsS "http://127.0.0.1:${STATUS_PORT}/status" >"$status_json"; then
        break
    fi
    sleep 0.25
done

if [[ ! -s "$status_json" ]]; then
    echo "ERROR: status endpoint on 127.0.0.1:${STATUS_PORT} did not answer within 5 s" >&2
    echo "(is another process using ports $INPUT_PORT to $STATUS_PORT? set SMOKE_PORT)" >&2
    cat "$relay_log" >&2
    exit 1
fi

grep -q '"streamStates"' "$status_json"
STATUS_PID="$(STATUS_JSON="$status_json" python3 - <<'PY'
import json
import os
from pathlib import Path
print(json.loads(Path(os.environ["STATUS_JSON"]).read_text())["pid"])
PY
)"
if [[ "$STATUS_PID" != "$relay_pid" ]]; then
    echo "ERROR: status response came from pid $STATUS_PID, expected $relay_pid" >&2
    cat "$relay_log" >&2
    exit 1
fi
