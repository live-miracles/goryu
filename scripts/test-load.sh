#!/usr/bin/env bash
# The load test of serve mode: 100 readers on a 10 Mbit/s stream, one of them frozen, for 11
# minutes with each kind of publisher, over 20 minutes in all. Too long for CI; run it before a release that touches
# serve mode, on a machine with cores to spare. It fails when a healthy reader loses a message
# or the relay's memory or threads grow, and prints the CPU and memory used without judging them.
#
#   bash scripts/test-load.sh [plain|bonded ...]    (default: bonded plain)
#
# LOAD_SECONDS and LOAD_RUN_SECONDS change the length (at least 7 publishers) and the time
# each publisher sends.
# Logs go to objs/load/<scenario>/. Needs what scripts/test-e2e.sh needs.
set -euo pipefail

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
scenarios=()
for kind in "${@:-bonded plain}"; do
    for k in $kind; do
        case "$k" in
        plain) scenarios+=(serve_load) ;;
        bonded) scenarios+=(bonded_serve_load) ;;
        *) echo "ERROR: plain or bonded, not $k" >&2; exit 2 ;;
        esac
    done
done
mkdir -p "$REPO_DIR/objs/load"
# Not /tmp, which is often a small tmpfs.
export TMPDIR="$REPO_DIR/objs/load" E2E_KEEP="${E2E_KEEP:-$REPO_DIR/objs/load}" E2E_JOBS=1
exec bash "$REPO_DIR/scripts/test-e2e.sh" "${scenarios[@]}"
