#!/usr/bin/env bash
# Unit tests for the modules that do not need libsrt: config and URI parsing,
# the command line, the retry backoff, the status JSON, the telemetry rules, the stream
# state table, a session's place in the relay (the tracker, against a fake clock and a
# recorded srt_close), a session's connection to its publisher and to the downstream
# (scripted transports, fake clock), the two clocks, the deadline-bound send and the log
# line, the log line for a refused handshake, asking the publish hook (a real TCP server on
# loopback), the readers of serve mode (scripted transport, fake clock), a whole session, the
# limits on repeated log lines. Needs only gcc
# and setarch (util-linux).
#
# Built like the release (gcc, -Wall -Wextra, here with -Werror) under
# AddressSanitizer and UndefinedBehaviorSanitizer; the tests with threads also under
# ThreadSanitizer.
set -euo pipefail

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

SANITIZE=(-fsanitize=address,undefined -fno-sanitize-recover=undefined -g -O1)
WARN=(-Wall -Wextra -Werror)
# tests/unit/fake/srt/srt.h stands in for libsrt in the module that only needs its types.
INCLUDES=(-Itests/unit/fake)

declare -A SOURCES=(
    [test_relay_config]="src/relay_config.c"
    [test_relay_options]="src/relay_options.c src/relay_config.c"
    [test_backoff_json]="src/backoff.c src/json_out.c src/ratelimit.c"
    [test_timed_send]="src/timed_send.c"
    [test_publish_hook]="src/publish_hook.c src/json_out.c src/timed_send.c src/ratelimit.c src/log_limit.c"
    [test_runtime]="src/runtime.c"
    [test_telemetry]="src/telemetry.c src/ratelimit.c"
    [test_status_json]="src/status_json.c src/json_out.c src/telemetry.c src/ratelimit.c"
    [test_stream_state]="src/stream_state.c src/telemetry.c src/ratelimit.c"
    [test_tracker]="src/tracker.c src/stream_state.c src/telemetry.c src/ratelimit.c"
    [test_tracker_threads]="src/tracker.c src/stream_state.c src/telemetry.c src/ratelimit.c"
    [test_log]="src/log.c src/ratelimit.c src/log_limit.c"
    [test_handshake_log]="src/handshake_log.c src/ratelimit.c src/net.c src/log_limit.c"
    [test_log_limit]="src/log_limit.c src/ratelimit.c"
    [test_input]="src/input.c src/tracker.c src/stream_state.c src/telemetry.c src/ratelimit.c"
    [test_readers]="src/readers.c src/ratelimit.c src/log_limit.c"
    [test_readers_threads]="src/readers.c src/ratelimit.c src/log_limit.c"
    [test_session]="src/session.c src/input.c src/output.c src/backoff.c src/readers.c src/tracker.c src/stream_state.c src/telemetry.c src/ratelimit.c src/net.c src/relay_config.c src/log_limit.c"
    [test_output]="src/output.c src/backoff.c src/tracker.c src/stream_state.c src/telemetry.c src/ratelimit.c src/net.c"
)

status=0
for test in "${!SOURCES[@]}"; do
    bin="$OUT/$test"
    # shellcheck disable=SC2086
    (cd "$REPO_DIR" && gcc "${WARN[@]}" "${INCLUDES[@]}" "${SANITIZE[@]}" "tests/unit/$test.c" ${SOURCES[$test]} -o "$bin")
    echo "== $test"
    "$bin" || status=1
done

# AddressSanitizer cannot see a data race or a lock taken in the wrong order, so the tests
# that start threads run again under ThreadSanitizer. setarch -R turns off address
# randomisation, which ThreadSanitizer cannot start with on kernels that randomise more bits.
for test in test_tracker test_tracker_threads test_publish_hook test_readers_threads test_session; do
    bin="$OUT/$test-tsan"
    # shellcheck disable=SC2086
    (cd "$REPO_DIR" && gcc "${WARN[@]}" "${INCLUDES[@]}" -fsanitize=thread -g -O1 "tests/unit/$test.c" ${SOURCES[$test]} -o "$bin")
    echo "== $test (ThreadSanitizer)"
    setarch -R "$bin" || status=1
done
exit $status
