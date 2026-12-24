#!/usr/bin/env bash
# Unit tests for the modules that do not need libsrt; what each test covers is at its top.
# Needs only gcc and setarch (util-linux).
#
# Built like the release (gcc, -Wall -Wextra, here with -Werror) under
# AddressSanitizer and UndefinedBehaviorSanitizer; the tests with threads also under
# ThreadSanitizer. UNIT_JOBS sets how many are built and run at a time (default: one per CPU).
set -euo pipefail

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

SANITIZE=(-fsanitize=address,undefined -fno-sanitize-recover=undefined -g -O1)
WARN=(-Wall -Wextra -Werror)
# tests/unit/fake/srt/srt.h stands in for libsrt in the module that only needs its types.
INCLUDES=(-Itests/unit/fake)

declare -A SOURCES=(
    [test_parse_number]="src/parse_number.c"
    [test_srt_settings]="src/srt_settings.c"
    [test_srt_uri]="src/srt_uri.c src/srt_settings.c src/parse_number.c"
    [test_relay_config]="src/relay_config.c src/srt_settings.c src/parse_number.c"
    [test_relay_options]="src/relay_options.c src/relay_config.c src/srt_uri.c src/srt_settings.c src/parse_number.c"
    [test_backoff_json]="src/backoff.c src/json_out.c src/ratelimit.c"
    [test_timed_send]="src/timed_send.c"
    [test_publish_hook]="src/publish_hook.c src/json_out.c src/timed_send.c src/ratelimit.c src/log_limit.c"
    [test_runtime]="src/runtime.c"
    [test_telemetry]="src/telemetry.c src/ratelimit.c"
    [test_status_json]="src/status_json.c src/json_out.c src/telemetry.c src/ratelimit.c"
    [test_status_api]="src/status_api.c src/timed_send.c src/ratelimit.c src/log_limit.c"
    [test_stream_state]="src/stream_state.c src/telemetry.c src/ratelimit.c"
    [test_tracker]="src/tracker.c src/stream_state.c src/telemetry.c src/ratelimit.c"
    [test_tracker_threads]="src/tracker.c src/stream_state.c src/telemetry.c src/ratelimit.c"
    [test_log]="src/log.c"
    [test_srt_log]="src/srt_log.c src/ratelimit.c src/net.c src/log_limit.c"
    [test_log_limit]="src/log_limit.c src/ratelimit.c"
    [test_input]="src/input.c src/tracker.c src/stream_state.c src/telemetry.c src/ratelimit.c"
    [test_readers]="src/readers.c src/ratelimit.c src/log_limit.c"
    [test_readers_threads]="src/readers.c src/ratelimit.c src/log_limit.c"
    [test_session]="src/session.c src/input.c src/output.c src/backoff.c src/readers.c src/tracker.c src/stream_state.c src/telemetry.c src/ratelimit.c src/net.c src/log_limit.c"
    [test_output]="src/output.c src/backoff.c src/tracker.c src/stream_state.c src/telemetry.c src/ratelimit.c src/net.c"
)

# AddressSanitizer cannot see a data race or a lock taken in the wrong order, so the tests
# that start threads run again under ThreadSanitizer.
THREADED=(test_tracker test_tracker_threads test_publish_hook test_readers_threads test_session test_status_api)

JOBS="${UNIT_JOBS:-$(nproc)}"
[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || { echo "ERROR: UNIT_JOBS must be a positive number" >&2; exit 2; }
cd "$REPO_DIR"

# run_test <test> [tsan]: builds and runs one; its output and exit code go to files in $OUT
run_test() {
    local bin="$OUT/$1${2:+-$2}" rc=0 sanitize=("${SANITIZE[@]}") run=()
    if [[ "${2:-}" == tsan ]]; then
        sanitize=(-fsanitize=thread -g -O1)
        # Turns off address randomisation, which ThreadSanitizer cannot start with on kernels
        # that randomise more bits.
        run=(setarch -R)
    fi
    # shellcheck disable=SC2086
    { gcc "${WARN[@]}" "${INCLUDES[@]}" "${sanitize[@]}" "tests/unit/$1.c" ${SOURCES[$1]} -o "$bin" &&
        "${run[@]}" "$bin"; } >"$bin.out" 2>&1 || rc=$?
    echo "$rc" >"$bin.rc"
}

mapfile -t names < <(printf '%s\n' "${!SOURCES[@]}" | sort)
runs=("${names[@]}" "${THREADED[@]/%/ tsan}")
running=0
for run in "${runs[@]}"; do
    ((running < JOBS)) || { wait -n || true; running=$((running - 1)); }
    # shellcheck disable=SC2086
    run_test $run &
    running=$((running + 1))
done
wait

failed=()
for run in "${runs[@]}"; do
    echo "== $run"
    cat "$OUT/${run/ /-}.out"
    # No exit code means the run itself was killed.
    [[ "$(cat "$OUT/${run/ /-}.rc" 2>/dev/null)" == 0 ]] || failed+=("$run")
done
if ((${#failed[@]})); then
    printf 'FAILED: %s\n' "${failed[@]}"
    exit 1
fi
echo "all ${#runs[@]} test runs passed"
