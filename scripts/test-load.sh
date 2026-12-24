#!/usr/bin/env bash
# The load test of serve mode: 100 readers on a 10 Mbit/s stream, one of them frozen, for 11
# minutes with each kind of publisher, over 20 minutes in all. Too long for CI; run it before a release that touches
# serve mode, on a machine with cores to spare. It fails when a healthy reader loses a message
# or the relay's memory or threads grow, and prints the CPU and memory used without judging them.
#
#   bash scripts/test-load.sh [plain|bonded ...]    (default: bonded plain)
#
# LOAD_SECONDS and LOAD_RUN_SECONDS change the length (at least 7 publishers) and the time
# each publisher sends (20 or more: readers come and go only until 15 s before its end).
# Logs go to objs/load/<scenario>/. Needs what scripts/test-e2e.sh needs, and flock. Refuses to
# start while another load test runs.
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
# Two at once overload a laptop: every healthy reader lost packets, which looks like a bug in
# the relay. The lock is for the whole machine, so it also covers other checkouts. The
# programs of the test inherit it, so it lasts until the last of them is gone.
exec 9>"/tmp/goryu-load-test-$(id -u).lock"
flock -n 9 || { echo "ERROR: another load test is running on this machine; run them one after the other" >&2; exit 2; }
mkdir -p "$REPO_DIR/objs/load"
# Not /tmp, which is often a small tmpfs.
export TMPDIR="$REPO_DIR/objs/load" E2E_KEEP="${E2E_KEEP:-$REPO_DIR/objs/load}" E2E_JOBS=1
exec bash "$REPO_DIR/scripts/test-e2e.sh" "${scenarios[@]}"
