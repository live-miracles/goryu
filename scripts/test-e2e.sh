#!/usr/bin/env bash
# End-to-end tests for goryu. Starts its own relay, downstream and publishers on
# spare ports and a private work dir, so it does not touch a running relay.
#
# Plain SRT callers are ffmpeg. Bonded input is simulated with
# tests/e2e/bonded_caller.c: a libsrt socket-group caller whose legs use different
# loopback source addresses (127.0.0.1 and 127.0.0.2), which gives the relay two
# distinct peers on one machine. It is built into objs/ (again when its source or
# scripts/goryu.Dockerfile changes) with the image that scripts/build-local.sh makes; E2E_SKIP_BONDED=1 skips the bonded scenarios.
# tests/e2e/closing_sink.c, a downstream that accepts the handshake and then drops
# the connection, and tests/e2e/hook_server.c, a publish hook whose answer a scenario can
# change, are built the same way, and so is tests/e2e/reader_client.c, which opens many
# readers on a relay in serve mode and checks what each one receives. tests/e2e/accept_faults.c
# is preloaded into a relay to make accepting a connection fail.
#
#   bash scripts/test-e2e.sh [scenario ...]    (default: all but the load test and the bad
#                                               links, which scripts/test-load.sh and
#                                               scripts/test-links.sh run)
#
# Needs: ffmpeg (with SRT), curl, jq, ss, and Docker for the programs in tests/e2e/.
# GORYU_PATH, GORYU_LIB_DIR, BONDED_CALLER_PATH and E2E_BASE_PORT override the binary,
# its libraries, the bonded caller and the first port used.
# E2E_JOBS=N runs N scenarios at a time (default 1). E2E_KEEP=<dir> keeps every
# scenario's logs and configs in <dir>/<scenario>/.
set -uo pipefail

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BIN="${GORYU_PATH:-$REPO_DIR/objs/goryu}"
LIB_DIR="${GORYU_LIB_DIR:-$REPO_DIR/objs/lib}"
BASE_PORT="${E2E_BASE_PORT:-24000}"
PASSPHRASE="e2e-passphrase-0123"
BONDED="${BONDED_CALLER_PATH:-$REPO_DIR/objs/bonded-caller}"
JOBS="${E2E_JOBS:-1}"
CLOSING_SINK="$REPO_DIR/objs/closing-sink"
HOOK_SERVER="$REPO_DIR/objs/hook-server"
READER_CLIENT="$REPO_DIR/objs/reader-client"
ACCEPT_FAULTS="$REPO_DIR/objs/accept-faults"

# The bad-link scenarios have no ffmpeg; they run in a container, where E2E_IN_CONTAINER is set.
if [[ -n "${E2E_IN_CONTAINER:-}" ]]; then own_tool=tc
elif [[ -n "${E2E_LINKS_ONLY:-}" ]]; then own_tool=docker
else own_tool=ffmpeg; fi
for tool in "$own_tool" curl jq ss; do
    command -v "$tool" >/dev/null 2>&1 || { echo "ERROR: $tool is required" >&2; exit 2; }
done
[[ -x "$BIN" ]] || { echo "ERROR: $BIN not found; run scripts/build-local.sh" >&2; exit 2; }

ROOT="$(mktemp -d)"
WORK="$ROOT" # a directory of its own for each scenario, once one runs
PIDS=()
PASS=0
FAIL=0
FAILED=()
declare -A RUNNING=() # pid -> scenario, with E2E_JOBS
CONTAINER="" # the running bad-link scenario's

kill_pids() {
    { for p in ${PIDS[@]+"${PIDS[@]}"}; do kill -KILL "$p"; done; wait; } 2>/dev/null
    PIDS=()
}
cleanup() {
    # A scenario running in parallel is this script again: SIGTERM lets it clean up after itself.
    if ((${#RUNNING[@]})); then kill -TERM "${!RUNNING[@]}" 2>/dev/null; wait "${!RUNNING[@]}" 2>/dev/null; fi
    [[ -z "$CONTAINER" ]] || docker kill "$CONTAINER" >/dev/null 2>&1
    kill_pids
    rm -rf "$ROOT"
}
trap cleanup EXIT

# --- helpers ----------------------------------------------------------------

check() { # check <description> <command...>
    local desc="$1" err; shift
    # stdout is dropped; stderr is kept and printed (first 5 lines) when the check fails, so
    # a check can say which values it compared.
    if err="$("$@" 2>&1 >/dev/null)"; then
        PASS=$((PASS + 1)); echo "  PASS  $desc"
    else
        FAIL=$((FAIL + 1)); FAILED+=("$CURRENT: $desc"); echo "  FAIL  $desc"
        [[ -n "$err" ]] && printf '%s\n' "$err" | head -n 5 | cut -c1-600 | sed 's/^/  ! /'
        # The end-of-scenario dump comes after the session is gone, so the state a check saw
        # (a bonded leg still joining, say) is only visible here. The first failure is the
        # informative one; the later ones usually follow from it.
        if [[ -z "${SNAPSHOT_TAKEN:-}" ]]; then
            SNAPSHOT_TAKEN=1
            echo "  --- status when this check failed"
            { status 2>/dev/null | jq -c . 2>/dev/null | cut -c1-2000 | sed 's/^/  | /'; } || true
        fi
    fi
}

wait_for() { # wait_for <timeout-seconds> <command...>
    local deadline=$((SECONDS + $1)); shift
    while ! "$@" >/dev/null 2>&1; do
        ((SECONDS >= deadline)) && return 1
        sleep 0.25
    done
}

# For measuring how long something took: unlike `date`, it does not jump when the machine's
# clock is corrected. It counts in steps of 10 ms.
uptime_ms() {
    local up
    read -r up _ </proc/uptime
    echo "${up/./}0"
}

ports() { # ports <scenario-number>: sets IN OUT STATUS HOOK
    IN=$((BASE_PORT + $1 * 10 + 1))
    OUT=$((BASE_PORT + $1 * 10 + 2))
    STATUS=$((BASE_PORT + $1 * 10 + 3))
    HOOK=$((BASE_PORT + $1 * 10 + 4))
}

write_config() { # write_config <file> <passphrase> [<output_passphrase>]
    local extra=""
    (($# >= 3)) && extra=",\"output_passphrase\":\"$3\""
    printf '{"input_host":"127.0.0.1","input_port":%d,"output_host":"127.0.0.1","output_port":%d,"status_port":%d,"passphrase":"%s"%s}\n' \
        "$IN" "$OUT" "$STATUS" "$2" "$extra" >"$1"
}

# Every part of the hook's URL that must stay out of the log contains "sekret".
write_hook_config() { # write_hook_config <file>
    printf '{"input_host":"127.0.0.1","input_port":%d,"output_host":"127.0.0.1","output_port":%d,"status_port":%d,"passphrase":"","publish_hook":"http://127.0.0.1:%d/sekret-path?token=sekret-token"}\n' \
        "$IN" "$OUT" "$STATUS" "$HOOK" >"$1"
}

hook_answers() { echo "$1" >"$WORK/hook-answer"; } # hook_answers <HTTP status, hang or wait>

start_hook() { # start_hook <HTTP status, hang or wait>; sets HOOK_PID
    hook_answers "$1"
    "$HOOK_SERVER" --port "$HOOK" --answer-file "$WORK/hook-answer" >>"$WORK/hook.log" 2>&1 &
    HOOK_PID=$!
    PIDS+=("$HOOK_PID")
    wait_for 5 hook_listening || echo "start_hook: nothing listening on tcp/$HOOK after 5 s" >&2
}
hook_listening() { [[ -n "$(ss -Hltn "sport = :$HOOK")" ]]; }

status() { curl -fsS --max-time 2 "http://127.0.0.1:$STATUS/status"; }
# stream_jq <streamid> <jq expression over the stream's entry>
stream_jq() { status | jq -er --arg s "$1" ".streamStates[] | select(.streamId==\$s) | $2"; }

start_goryu() { # start_goryu <config> <log>; sets GPID
    LD_LIBRARY_PATH="$LIB_DIR" "$BIN" "$1" >"$2" 2>&1 &
    GPID=$!
    PIDS+=("$GPID")
    wait_for 5 status
}

start_sink() { # start_sink [passphrase]; sets SINK_PID
    local extra=""
    [[ -n "${1:-}" ]] && extra="&passphrase=$1&pbkeylen=16"
    ffmpeg -nostdin -hide_banner -loglevel error \
        -i "srt://127.0.0.1:$OUT?mode=listener&transtype=live$extra" -c copy -f null - \
        >>"$WORK/sink.log" 2>&1 &
    SINK_PID=$!
    PIDS+=("$SINK_PID")
    # ffmpeg takes 100-200 ms to bind. A relay that connects before then gets no answer,
    # times out after 3 s and backs off; a sink that dies during that wait (seen on the
    # Dec 5 and Dec 12 nightlies in the silent scenario) is never replaced. Starting the
    # relay only once the sink listens removes the race.
    wait_for 10 sink_listening || echo "start_sink: nothing listening on udp/$OUT after 10 s" >&2
}

sink_listening() { [[ -n "$(ss -Hlun "sport = :$OUT")" ]]; }

# PUB_RATE=4M sends a 720p stream of that bitrate instead of the tiny default one: a
# real encoder sends a packet every few milliseconds, which the default does not.
start_pub() { # start_pub <streamid> [passphrase] [seconds]; sets PUB_PID
    local extra=""
    [[ -n "${2:-}" ]] && extra="&passphrase=$2&pbkeylen=16"
    local video=(-f lavfi -i testsrc=size=160x90:rate=15)
    # A keyframe every second: a downstream that joins mid-stream (after a retry) can
    # start decoding at once. With x264's default of 250 frames the ffmpeg sink gives
    # up probing after about 7 s and drops the connection.
    local encode=(-c:v libx264 -preset ultrafast -tune zerolatency -g 15)
    if [[ -n "${PUB_RATE:-}" ]]; then
        video=(-f lavfi -i testsrc2=size=1280x720:rate=30)
        encode=(-c:v libx264 -preset ultrafast -tune zerolatency -b:v "$PUB_RATE" -maxrate "$PUB_RATE" -bufsize 1M)
    fi
    ffmpeg -nostdin -hide_banner -loglevel error -re \
        "${video[@]}" -t "${3:-120}" \
        "${encode[@]}" -f mpegts "srt://127.0.0.1:$IN?streamid=$1&transtype=live$extra" \
        >>"$WORK/pub.log" 2>&1 &
    PUB_PID=$!
    PIDS+=("$PUB_PID")
}

# A publisher whose SRT connection stays up while it sends no media: ffmpeg
# remuxing a FIFO that has been fed one short clip and then held open. This is
# what a wedged encoder looks like to the relay (a SIGSTOPped ffmpeg is not: its
# connection is dropped by libsrt's own 5 s idle timeout before the relay's stale
# check can see it).
ensure_seed() { # a 2 s clip of MPEG-TS
    [[ -s "$WORK/seed.ts" ]] ||
        ffmpeg -nostdin -hide_banner -loglevel error -f lavfi -i testsrc=size=160x90:rate=15 -t 2 \
            -c:v libx264 -preset ultrafast -f mpegts "$WORK/seed.ts"
}

start_silent_pub() { # start_silent_pub <streamid>; sets PUB_PID
    local fifo="$WORK/silent.fifo"
    ensure_seed || return 1
    rm -f "$fifo"; mkfifo "$fifo"
    ( cat "$WORK/seed.ts"; exec sleep 300 ) >"$fifo" 2>/dev/null &
    PIDS+=("$!")
    ffmpeg -nostdin -hide_banner -loglevel error -fflags nobuffer -analyzeduration 100000 -probesize 20000 \
        -f mpegts -i "$fifo" -c copy -f mpegts "srt://127.0.0.1:$IN?streamid=$1&transtype=live" \
        >>"$WORK/pub.log" 2>&1 &
    PUB_PID=$!
    PIDS+=("$PUB_PID")
}

forwarding() { # forwarding <streamid>: bytes keep growing
    local a b
    a="$(stream_jq "$1" .forwardedBytes)" || return 1
    sleep 2
    b="$(stream_jq "$1" .forwardedBytes)" || return 1
    ((b > a))
}

active() { stream_jq "$1" .inputActive | grep -qx true; }
connected() { stream_jq "$1" .outputConnected | grep -qx true; }
both_active() { active "$1" && active "$2"; }
active_and_connected() { active "$1" && connected "$1"; }
field_is() { [[ "$(stream_jq "$1" "$2")" == "$3" ]]; } # field_is <streamid> <jq> <expected>
field_ge() { (("$(stream_jq "$1" "$2")" >= $3)); }    # field_ge <streamid> <jq> <number>
field_has() { stream_jq "$1" "$2" | grep -q -- "$3"; } # field_has <streamid> <jq> <text>
status_has() { status | jq -e "$1"; }
status_pid_is() { [[ "$(status | jq .pid)" == "$1" ]]; }
no_stream() { [[ "$(status | jq -r --arg s "$1" '[.streamStates[] | select(.streamId==$s)] | length')" == 0 ]]; }
listening_on() { ss -Hltn "sport = :$STATUS" | grep -q "$1:$STATUS"; }
log_has() { grep -q -- "$1" "$2"; }
# log_has_rejection <reason=...> <streamid=...> <log>: a "Rejected handshake" line from a
# loopback peer that carries both.
log_has_rejection() { grep -E -q -- "Rejected handshake peer=127\\.0\\.0\\.[12]:[0-9]+ $1 $2\$" "$3"; }
log_lacks() { ! grep -q -- "$1" "$2"; }
# The time of the first line that matches, in ms.
# Milliseconds from %N, not %3N: uutils' date does not pad that one, so .039 reads as 390.
log_time_ms() {
    local ns; ns="$(date -d "$(grep -m1 -- "$1" "$2" | sed 's/^\[\([^]]*\)\].*/\1/')" +%s%N)"
    echo $((ns / 1000000))
}
# log_gap_at_most <ms> <first pattern> <second pattern> <log>
log_gap_at_most() {
    local gap=$(($(log_time_ms "$3" "$4") - $(log_time_ms "$2" "$4")))
    echo "gap=${gap}ms" >&2
    ((gap >= 0 && gap <= $1))
}
exited_within() { # exited_within <pid> <seconds>
    wait_for "$2" bash -c "! kill -0 $1 2>/dev/null"
}


# --- bonded input -----------------------------------------------------------

# build_test_tool <name> [gcc options]: builds tests/e2e/<name with - as _>.c into objs/<name>
# with the image that scripts/build-local.sh makes, and again when that image's Dockerfile changes.
build_test_tool() {
    local name="$1" sha
    sha="$(bash "$REPO_DIR/scripts/source-sha.sh" "tests/e2e/${1//-/_}.c" tests/e2e/numbered_ts.h scripts/goryu.Dockerfile)" || return 1
    [[ -x "$REPO_DIR/objs/$name" && "$(cat "$REPO_DIR/objs/$name.sha" 2>/dev/null)" == "$sha" ]] && return 0
    command -v docker >/dev/null 2>&1 || { echo "  (docker is needed to build $name)"; return 1; }
    local image="goryu-dev:${SRT_TAG:-$(sed -n 's/^ARG SRT_TAG=//p' "$REPO_DIR/scripts/goryu.Dockerfile")}"
    docker image inspect "$image" >/dev/null 2>&1 || { echo "  (image $image is missing: run scripts/build-local.sh)"; return 1; }
    # Built in an older image it would be noted down as current, and stay.
    [[ "$(docker image inspect -f '{{index .Config.Labels "goryu.dockerfile"}}' "$image")" == \
        "$(bash "$REPO_DIR/scripts/source-sha.sh" scripts/goryu.Dockerfile)" ]] ||
        { echo "  (image $image is not from the current scripts/goryu.Dockerfile: run scripts/build-local.sh)"; return 1; }
    mkdir -p "$REPO_DIR/objs"
    docker run --rm --user "$(id -u):$(id -g)" -v "$REPO_DIR":/w -w /w "$image" \
        sh -c "gcc -O2 -Wall -Wextra ${*:2} -o objs/$name tests/e2e/${name//-/_}.c \$(pkg-config --cflags --libs srt) -lpthread" \
        >"$WORK/$name-build.log" 2>&1 || { cat "$WORK/$name-build.log"; return 1; }
    echo "$sha" >"$REPO_DIR/objs/$name.sha"
}
build_bonded_caller() { [[ -n "${BONDED_CALLER_PATH:-}" ]] || build_test_tool bonded-caller; }

BOND_N=0
# start_bonded <streamid> [bonded_caller options...]: ffmpeg test pattern piped
# into a bonded caller; sets PUB_PID to the caller's pid. BOND_SECONDS bounds it.
# BOND_RATE=4M sends a 720p stream of that bitrate instead of the tiny default one: a
# main/backup group only settles on a main leg when there is real traffic to judge.
start_bonded() {
    must_be_bonded
    local sid="$1"; shift
    local fifo="$WORK/bond$((++BOND_N)).fifo"
    mkfifo "$fifo"
    local video=(-f lavfi -i testsrc=size=160x90:rate=15)
    local encode=(-c:v libx264 -preset ultrafast -tune zerolatency)
    if [[ -n "${BOND_RATE:-}" ]]; then
        video=(-f lavfi -i testsrc2=size=1280x720:rate=30)
        encode=(-c:v libx264 -preset ultrafast -tune zerolatency -b:v "$BOND_RATE" -maxrate "$BOND_RATE" -bufsize 1M)
    fi
    ffmpeg -nostdin -hide_banner -loglevel error -re "${video[@]}" \
        -t "${BOND_SECONDS:-120}" "${encode[@]}" -f mpegts - \
        >"$fifo" 2>>"$WORK/pub.log" &
    PIDS+=("$!")
    LD_LIBRARY_PATH="$LIB_DIR" "$BONDED" --port "$IN" --streamid "$sid" "$@" <"$fifo" \
        >>"$WORK/bonded.log" 2>&1 &
    PUB_PID=$!
    PIDS+=("$PUB_PID")
}

# The bonded counterpart of start_silent_pub: the group stays connected, no media.
start_silent_bonded() {
    must_be_bonded
    local sid="$1"; shift
    local fifo="$WORK/bond$((++BOND_N)).fifo"
    ensure_seed || return 1
    mkfifo "$fifo"
    ( cat "$WORK/seed.ts"; exec sleep 300 ) >"$fifo" 2>/dev/null &
    PIDS+=("$!")
    LD_LIBRARY_PATH="$LIB_DIR" "$BONDED" --port "$IN" --streamid "$sid" "$@" <"$fifo" \
        >>"$WORK/bonded.log" 2>&1 &
    PUB_PID=$!
    PIDS+=("$PUB_PID")
}

stream_count_is() { [[ "$(status | jq '.streamStates | length')" == "$1" ]]; }
# With two live legs every packet arrives twice; the relay must send it on once.
# The sampled leg counters lag the live forwarded count slightly, hence a wide band.
forwarded_once_not_per_leg() {
    local fwd total
    fwd="$(stream_jq "$1" .forwardedPackets)" || return 1
    total="$(legs_received "$1")" || return 1
    if ((fwd * 10 < total * 7 && fwd * 10 > total * 3)); then return 0; fi
    # One copy per leg would put forwarded near total/2; a leg that never carried data
    # puts it near total. The per-leg counters tell those apart.
    echo "forwarded=$fwd legs_total=$total" >&2
    stream_jq "$1" '[.input.legs[] | {ip, state, recvPacketsTotal, recvUniquePacketsTotal}] | tostring' >&2 || true
    return 1
}
leg_count_is() { field_is "$1" '.input.legs|length' "$2"; }
# Total packets the legs received, and the packets the relay forwarded.
legs_received() { stream_jq "$1" '[.input.legs[].recvPacketsTotal] | add'; }
open_fds() { ls "/proc/$1/fd" | wc -l; }
threads() { ls "/proc/$1/task" | wc -l; }

# --- scenarios --------------------------------------------------------------

scenario_cli() {
    ports 0
    check "--version prints a version and exits 0" bash -c \
        "LD_LIBRARY_PATH='$LIB_DIR' '$BIN' --version | grep -q ."
    check "no arguments exits 1 with usage" bash -c \
        "out=\$(LD_LIBRARY_PATH='$LIB_DIR' '$BIN' 2>&1); [ \$? -eq 1 ] && echo \"\$out\" | grep -q Usage:"
    check "missing config file exits 1" bash -c \
        "LD_LIBRARY_PATH='$LIB_DIR' '$BIN' '$WORK/nope.json' >/dev/null 2>&1; [ \$? -eq 1 ]"
    check "a directory as the config file exits 1" bash -c \
        "LD_LIBRARY_PATH='$LIB_DIR' '$BIN' '$WORK' >/dev/null 2>&1; [ \$? -eq 1 ]"
    local in_uri="srt://127.0.0.1:$IN?passphrase=$PASSPHRASE" out_uri="srt://127.0.0.1:$OUT?passphrase=$PASSPHRASE"
    check "two arguments exit 1 with usage and show no passphrase" bash -c \
        "out=\$(LD_LIBRARY_PATH='$LIB_DIR' timeout 5 '$BIN' '$in_uri' '$out_uri' 2>&1); \
         [ \$? -eq 1 ] && echo \"\$out\" | grep -q Usage: && ! echo \"\$out\" | grep -qE 'Listening|$PASSPHRASE'"
    check "a URI as the config file is refused without logging its passphrase" bash -c \
        "out=\$(LD_LIBRARY_PATH='$LIB_DIR' timeout 5 '$BIN' '$in_uri' 2>&1); \
         [ \$? -eq 1 ] && echo \"\$out\" | grep -q 'Expected a config file, but got a URI' && ! echo \"\$out\" | grep -q '$PASSPHRASE'"
}

scenario_bad_config() {
    ports 1
    local name body
    local six="\"input_host\":\"127.0.0.1\",\"input_port\":$IN,\"output_host\":\"127.0.0.1\",\"output_port\":$OUT,\"status_port\":$STATUS,\"passphrase\":\"\""
    while IFS='|' read -r name body; do
        printf '%s\n' "$body" >"$WORK/bad-$name.json"
        check "config with $name is refused (exit 1, never listens)" bash -c \
            "LD_LIBRARY_PATH='$LIB_DIR' timeout 5 '$BIN' '$WORK/bad-$name.json' >'$WORK/bad-$name.log' 2>&1; \
             [ \$? -eq 1 ] && ! grep -q Listening '$WORK/bad-$name.log'"
    done <<EOF
a missing key|{"input_host":"0.0.0.0","input_port":$IN}
port 0|{"input_host":"127.0.0.1","input_port":0,"output_host":"127.0.0.1","output_port":$OUT,"status_port":$STATUS,"passphrase":""}
port above 65535|{"input_host":"127.0.0.1","input_port":65536,"output_host":"127.0.0.1","output_port":$OUT,"status_port":$STATUS,"passphrase":""}
a port that wraps to a valid one|{"input_host":"127.0.0.1","input_port":$((IN + 4294967296)),"output_host":"127.0.0.1","output_port":$OUT,"status_port":$STATUS,"passphrase":""}
a passphrase shorter than 10 characters|{"input_host":"127.0.0.1","input_port":$IN,"output_host":"127.0.0.1","output_port":$OUT,"status_port":$STATUS,"passphrase":"short"}
a passphrase longer than 79 characters|{"input_host":"127.0.0.1","input_port":$IN,"output_host":"127.0.0.1","output_port":$OUT,"status_port":$STATUS,"passphrase":"$(printf 'p%.0s' $(seq 1 80))"}
a duplicate key|{$six,"input_host":"127.0.0.2"}
a nested object|{$six,"extra":{"output_passphrase":""}}
text after the object|{$six} {$six}
a publish_hook that is not http|{$six,"publish_hook":"https://127.0.0.1/"}
a publish_hook with a bad port|{$six,"publish_hook":"http://127.0.0.1:65536/"}
a publish_hook with userinfo|{$six,"publish_hook":"http://user:pw@127.0.0.1/"}
a publish_hook host that does not resolve|{$six,"publish_hook":"http://$(printf 'h%.0s' $(seq 1 70)).invalid/"}
reader_port and the output keys|{$six,"reader_port":$((OUT + 5))}
reader_port and output_passphrase|{"input_host":"127.0.0.1","input_port":$IN,"status_port":$STATUS,"passphrase":"","reader_port":$OUT,"output_passphrase":""}
neither reader_port nor the output keys|{"input_host":"127.0.0.1","input_port":$IN,"status_port":$STATUS,"passphrase":""}
a reader_port equal to input_port|{"input_host":"127.0.0.1","input_port":$IN,"status_port":$STATUS,"passphrase":"","reader_port":$IN}
a missing comma|{"input_host":"127.0.0.1" "input_port":$IN,"output_host":"127.0.0.1","output_port":$OUT,"status_port":$STATUS,"passphrase":""}
EOF
    check "both modes at once are named in the error" log_has \
        '"reader_port" (serve readers) cannot be combined with "output_host"' "$WORK/bad-reader_port and the output keys.log"
    check "and so is neither" log_has \
        'needs "output_host" and "output_port" to forward, or "reader_port" to serve readers' \
        "$WORK/bad-neither reader_port nor the output keys.log"
    printf '{"input_host":"127.0.0.1","input_port":%d,"status_port":%d,"passphrase":"","reader_port":%d}\n' "$IN" "$STATUS" "$OUT" >"$WORK/busy.json"
    python3 -c "import socket,time; s=socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(('127.0.0.1', $OUT)); time.sleep(20)" &
    PIDS+=("$!")
    wait_for 5 sink_listening
    check "a reader port that is taken stops the relay" bash -c \
        "LD_LIBRARY_PATH='$LIB_DIR' timeout 5 '$BIN' '$WORK/busy.json' >'$WORK/busy.log' 2>&1; [ \$? -eq 1 ] && grep -q 'reader port: srt_bind' '$WORK/busy.log'"
}

# An optional key with a typo is ignored, which changes what the relay does (here the
# output would fall back to the input's passphrase), so the relay says so.
scenario_unknown_key() {
    ports 23
    printf '{"input_host":"127.0.0.1","input_port":%d,"output_host":"127.0.0.1","output_port":%d,"status_port":%d,"passphrase":"","outpt_passphrase":""}\n' \
        "$IN" "$OUT" "$STATUS" >"$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    check "a config with an unknown key still starts" status
    check "the unknown key is named in the log" log_has \
        'ignoring 1 unknown key(s), the first is "outpt_passphrase"' "$WORK/g.log"
}

# The status port has no authentication, so a client that connects and sends nothing
# must not keep the endpoint, or shutdown, waiting.
idle_status_client() { # connects to the status port and sends nothing for 30 s
    sleep 30 3<>"/dev/tcp/127.0.0.1/$STATUS" &
    PIDS+=("$!")
    sleep 0.3
}

scenario_status_idle_client() {
    ports 24
    write_config "$WORK/c.json" ""
    start_goryu "$WORK/c.json" "$WORK/g.log"
    check "status answers" status
    idle_status_client
    check "status answers again within 8 s of a client that connects and sends nothing" \
        wait_for 8 status
    check "the idle client is dropped and logged" wait_for 5 log_has "Status client sent no request" "$WORK/g.log"
    idle_status_client
    kill -TERM "$GPID"
    check "SIGTERM with an idle status client attached exits within 6 s" exited_within "$GPID" 6
}

# The relay used to read 1024 bytes and close, which reset the connection of a client with more
# to send: long cookies, say. One that sends its request slowly gets the 2 s all the same.
status_with_header() { # status_with_header <bytes>
    curl -fsS --max-time 5 -H "X-Pad: $(printf '%*s' "$1" '' | tr ' ' x)" "http://127.0.0.1:$STATUS/status" | jq -e .pid
}
slow_status_client() { # sends a header line forever, a byte every 0.2 s
    ( exec 3<>"/dev/tcp/127.0.0.1/$STATUS"; trap '' PIPE
      printf 'GET /status HTTP/1.1\r\nX-Pad: ' >&3
      for ((i = 0; i < 100; i++)); do printf x >&3 || exit 0; sleep 0.2; done ) 2>/dev/null &
    PIDS+=("$!")
    sleep 0.3
}
scenario_status_requests() {
    ports 76
    write_config "$WORK/c.json" ""
    start_goryu "$WORK/c.json" "$WORK/g.log"
    local bytes
    for bytes in 900 1100 4000 30000; do
        check "a request with a header of $bytes bytes is answered whole" status_with_header "$bytes"
    done
    check "a request sent in two parts is answered whole" bash -c \
        "exec 3<>/dev/tcp/127.0.0.1/$STATUS; printf 'GET / HTTP/1.1\r\n' >&3; sleep 0.5; printf 'Host: a\r\n\r\n' >&3; timeout 3 cat <&3 | grep -q streamStates"
    slow_status_client
    check "a client that never ends its request holds the endpoint for about 2 s" wait_for 4 status
    slow_status_client
    kill -TERM "$GPID"
    check "SIGTERM with such a client attached exits within 6 s" exited_within "$GPID" 6
}

# cpu_ms <pid>: the processor time it has used
cpu_ms() { awk -v hz="$(getconf CLK_TCK)" '{sub(/.*\) /, ""); print int(($12 + $13) * 1000 / hz)}' "/proc/$1/stat"; }
stays_calm() { # stays_calm <pid>: uses less than a quarter of a core for 2 s
    local before after
    before="$(cpu_ms "$1")"; sleep 2; after="$(cpu_ms "$1")"
    echo "used $((after - before)) ms in 2 s" >&2
    ((after - before < 500))
}
log_lines_at_most() { # log_lines_at_most <n> <pattern> <log>
    local n; n="$(grep -c -- "$2" "$3")"
    echo "$n lines" >&2
    ((n <= $1))
}
lowest_free_fd() { local fd=0; while [[ -e "/proc/$1/fd/$fd" ]]; do fd=$((fd + 1)); done; echo "$fd"; }

# No free file descriptor for a status client: it stays queued, so the port stays ready.
scenario_status_no_fds() {
    ports 69
    write_config "$WORK/c.json" ""
    start_goryu "$WORK/c.json" "$WORK/g.log"
    check "status answers" status
    local limit; limit="$(ulimit -Sn)"
    check "the relay is left no file descriptor" prlimit --pid "$GPID" --nofile="$(lowest_free_fd "$GPID"):"
    check "status does not answer" bash -c "! curl -fsS --max-time 1 http://127.0.0.1:$STATUS/status"
    check "the failure is logged" log_has "status accept(): Too many open files" "$WORK/g.log"
    check "the relay does not spin" stays_calm "$GPID"
    check "nor flood the log" log_lines_at_most 3 "status accept()" "$WORK/g.log"
    check "the limit is lifted" prlimit --pid "$GPID" --nofile="$limit:"
    check "status answers again" wait_for 5 status
    kill -TERM "$GPID"
    check "SIGTERM still ends the relay" exited_within "$GPID" 6
}

# start_faulty_goryu <fault> [write_serve_config]; sets GPID. See tests/e2e/accept_faults.c
start_faulty_goryu() {
    "${2:-write_config}" "$WORK/c.json" ""
    ACCEPT_FAULT="$1" LD_PRELOAD="$ACCEPT_FAULTS" LD_LIBRARY_PATH="$LIB_DIR" "$BIN" "$WORK/c.json" >"$WORK/g.log" 2>&1 &
    GPID=$!
    PIDS+=("$GPID")
    check "the relay starts" wait_for 5 status
}

# A caller that leaves while it is queued. One that sent nothing leaves nothing to accept, and
# the accept loop must not wait for the next caller. One that sent something is still accepted,
# because libsrt keeps it queued while that is unread, but it is no publisher any more.
accept_departed() { # accept_departed <plain|bonded>
    local type=broadcast
    [[ "$1" == bonded ]] || type=plain
    start_sink
    start_faulty_goryu late
    start_kind "$1" demo/key
    check "a publisher is served" wait_for 15 active_and_connected demo/key
    # The listener does not block and a session does: one that inherited it would spin.
    check "its session does not spin" stays_calm "$GPID"
    kill -TERM "$PUB_PID"
    check "its session ends" wait_for 15 no_stream demo/key
    start_numbered "$1" demo/sent 100 --hold 0.3
    check "one that sent something and left is logged as that" wait_for 15 log_has \
        "Publisher left before it was accepted peer=127\\.0\\.0\\.[12]:[0-9]*\$" "$WORK/g.log"
    sleep 1
    check "it never became a session" log_lacks "streamid=demo/sent" "$WORK/g.log"
    check "nor an error" log_lacks "rejected" "$WORK/g.log"
    check "nor the relay's last error" status_has '.lastError == null'
    check "another caller connects and leaves at once" env LD_LIBRARY_PATH="$LIB_DIR" \
        timeout 3 "$BONDED" --port "$IN" --streamid demo/gone --type "$type" --locals 127.0.0.1 </dev/null
    sleep 5
    check "it never became a session" log_lacks "streamid=demo/gone" "$WORK/g.log"
    kill -TERM "$GPID"
    check "SIGTERM ends the relay with no further caller" exited_within "$GPID" 6
}
scenario_accept_departed() { ports 70; accept_departed plain; }
scenario_bonded_accept_departed() { ports 71; accept_departed bonded; }

accept_errors() { # accept_errors <fault> <the call that fails>
    start_faulty_goryu "$1"
    start_pub demo/key
    check "the failure is logged" wait_for 10 log_has "$2: " "$WORK/g.log"
    check "the relay does not spin" stays_calm "$GPID"
    check "nor flood the log" log_lines_at_most 3 "$2: " "$WORK/g.log"
    check "status still answers" status
    kill -TERM "$GPID"
    check "SIGTERM ends the relay" exited_within "$GPID" 6
}
scenario_accept_fails() { ports 72; accept_errors fail srt_accept; }
scenario_accept_poll_fails() { ports 73; accept_errors poll srt_epoll_uwait; }

# The reader port, whose errors have their own limit.
serve_accept_errors() { # serve_accept_errors <fault> <the call that fails>
    start_faulty_goryu "$1" write_serve_config
    start_readers one demo/key
    check "the failure is logged" wait_for 10 log_has "reader port: $2: " "$WORK/g.log"
    check "the relay does not spin" stays_calm "$GPID"
    check "nor flood the log" log_lines_at_most 3 "reader port: $2: " "$WORK/g.log"
    kill -TERM "$GPID"
    check "SIGTERM ends the relay" exited_within "$GPID" 6
}
scenario_serve_accept_departed() {
    ports 77
    start_faulty_goryu late write_serve_config
    start_readers one demo/key --seconds 1
    check "the reader has left" exited_within "$READER_PID" 3
    sleep 5
    check "it is no error" log_lacks "reader port: " "$WORK/g.log"
    check "nor the relay's last error" status_has '.lastError == null'
    check "it is not listed" readers_listed 0
    kill -TERM "$GPID"
    check "SIGTERM ends the relay with no further reader" exited_within "$GPID" 6
}
scenario_serve_accept_fails() { ports 74; serve_accept_errors fail srt_accept; }
scenario_serve_accept_poll_fails() { ports 75; serve_accept_errors poll srt_epoll_uwait; }

scenario_forward() {
    ports 2
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    check "relay starts and logs the listener" log_has "Listening on SRT" "$WORK/g.log"
    check "status port is bound to loopback only" listening_on 127.0.0.1
    start_pub "demo/key"
    check "publisher becomes active" wait_for 10 active demo/key
    check "downstream output connects" wait_for 10 connected demo/key
    check "bytes are forwarded and keep growing" forwarding demo/key
    check "plain input is reported as not bonded" field_is demo/key .input.bonded false
    check "a plain input reports belatedAvgMs" wait_for 5 field_is demo/key '.input.belatedAvgMs | type' number
    check "plain input reports the encoder's address" field_is demo/key .input.peer.ip 127.0.0.1
    check "plain input has no legs" field_is demo/key '.input.legs|length' 0
    check "status is valid JSON with the documented top-level fields" status_has \
        '.pid and .startedAtMs and .updatedAtMs and (.activeStreamIds|type=="array") and (.streamStates|type=="array")'
    check "status pid is the relay's pid" status_pid_is "$GPID"
    kill "$PUB_PID" 2>/dev/null
    check "stream disappears after the publisher stops" wait_for 10 no_stream demo/key
    check "close is logged with a reason" log_has "Connection closed .* reason=input_disconnected" "$WORK/g.log"
}

# A publisher may send up to 1456 bytes in a packet, more than libsrt lets out by default. The
# downstream is a second relay that serves, so both modes carry them and every byte is checked.
start_serving_downstream() { # listens on OUT; its reader port is OUT+3
    printf '{"input_host":"127.0.0.1","input_port":%d,"status_port":%d,"passphrase":"","reader_port":%d}\n' \
        "$OUT" "$((OUT + 4))" "$((OUT + 3))" >"$WORK/serve.json"
    LD_LIBRARY_PATH="$LIB_DIR" "$BIN" "$WORK/serve.json" >"$WORK/serve.log" 2>&1 &
    PIDS+=("$!")
    check "the serving relay is up" wait_for 5 log_has "Status HTTP listening" "$WORK/serve.log"
}
large_packets() { # large_packets <plain|bonded>
    write_config "$WORK/c.json" ""
    start_serving_downstream
    start_goryu "$WORK/c.json" "$WORK/g.log"
    OUT="$((OUT + 3))" start_readers all demo/large
    start_numbered "$1" demo/large 1500 --large 1
    check "the publisher sends all 1500 messages" exited_within "$PUB_PID" 30
    sleep 1 # the latency of both relays and the report's interval
    check "every 1456-byte message arrives whole" readers_are all "$WHOLE and .messages == 1500"
    check "the downstream connection never failed" log_lacks "Output send retry" "$WORK/g.log"
}
scenario_large_packets() { ports 84; large_packets plain; }
scenario_bonded_large_packets() { ports 85; large_packets bonded; }

scenario_downstream_down() {
    ports 3
    write_config "$WORK/c.json" ""
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_pub "demo/down"
    check "publisher stays connected with no downstream" wait_for 10 active demo/down
    check "retry failures climb" wait_for 20 field_ge demo/down .retryFailures 2
    check "output is reported disconnected" field_is demo/down .outputConnected false
    check "stream lastError explains the retry" field_has demo/down .lastError "retrying in"
    check "backoff is logged (1000 then 2000 ms)" bash -c \
        "grep -q 'failures=1 retry_ms=1000' '$WORK/g.log' && grep -q 'failures=2 retry_ms=2000' '$WORK/g.log'"
    check "relay is still alive" kill -0 "$GPID"
    start_sink
    check "recovers by itself once the downstream appears" wait_for 25 connected demo/down
    # Cleared once the downstream connection has stayed up for OUTPUT_HEALTHY_MS (10 s).
    check "retry counter resets once the downstream has stayed up" wait_for 15 field_is demo/down .retryFailures 0
    check "data flows after recovery" forwarding demo/down
}

# The downstream accepts the handshake, so every connect succeeds, and drops the
# connection 50 ms later, while the relay is already sending at a real encoder's rate. The retry delay has to
# keep growing across those cycles: a successful connect (or a few packets accepted
# into libsrt's send buffer before the drop) does not mean the downstream is healthy.
scenario_downstream_drops() {
    ports 22
    write_config "$WORK/c.json" ""
    start_goryu "$WORK/c.json" "$WORK/g.log"
    LD_LIBRARY_PATH="$LIB_DIR" "$CLOSING_SINK" --port "$OUT" --hold-ms 50 >"$WORK/closing-sink.log" 2>&1 &
    PIDS+=("$!")
    check "the closing sink is listening" wait_for 5 sink_listening
    PUB_RATE=4M start_pub "demo/drop"
    check "the downstream accepted the relay's connection" wait_for 10 log_has "accepted" "$WORK/closing-sink.log"
    check "send failures are retried with the first delay" wait_for 15 log_has "Output send retry .* failures=1 retry_ms=1000" "$WORK/g.log"
    check "the delay doubles on the next failure" wait_for 15 log_has "Output send retry .* failures=2 retry_ms=2000" "$WORK/g.log"
    check "and again" wait_for 25 log_has "Output send retry .* failures=3 retry_ms=4000" "$WORK/g.log"
    check "the status shows the count" field_ge demo/drop .retryFailures 3
    check "the publisher stays connected" active demo/drop
    check "relay is still alive" kill -0 "$GPID"
}

scenario_duplicate() {
    ports 4
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_pub "demo/dup"
    check "demo/dup is up first" wait_for 10 connected demo/dup
    start_pub "demo/dup" "" 15
    check "second publisher on an active streamid is rejected" wait_for 12 log_has "Duplicate publisher rejected for active streamid=demo/dup" "$WORK/g.log"
    check "the first publisher is unaffected" forwarding demo/dup
}

scenario_takeover() {
    ports 5
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_silent_pub "demo/stale"
    check "the silent publisher is accepted and connected downstream" wait_for 10 active_and_connected demo/stale
    check "it forwards nothing" field_is demo/stale .forwardedBytes 0
    # Past the seed clip. The newcomer waits up to 6 s for the input to have been silent
    # for 5 s, which has to come before the relay closes it at 10 s of silence.
    sleep 3
    start_pub "demo/stale"
    check "the takeover of the stale publisher is logged" wait_for 15 log_has "Duplicate publisher takeover for stale streamid=demo/stale" "$WORK/g.log"
    check "the stale session is closed" wait_for 10 log_has "Connection closed .*streamid=demo/stale" "$WORK/g.log"
    check "the replacement is not rejected" bash -c "! grep -q 'Duplicate publisher rejected' '$WORK/g.log'"
    start_sink # the old downstream connection was closed with the stale session
    check "the replacement connects downstream and forwards" wait_for 25 active_and_connected demo/stale
    check "bytes keep growing" forwarding demo/stale
}

scenario_two_streams() {
    ports 6
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_pub "demo/one"
    check "demo/one is up first" wait_for 10 connected demo/one
    # the single ffmpeg downstream takes one caller, so demo/two keeps retrying
    start_pub "demo/two"
    check "both streams are tracked independently" wait_for 10 both_active demo/one demo/two
    kill "$PUB_PID" 2>/dev/null
    check "stopping one stream removes only that one" wait_for 10 no_stream demo/two
    check "the other stream keeps forwarding" forwarding demo/one
}

scenario_passphrase() {
    ports 7
    write_config "$WORK/c.json" "$PASSPHRASE"
    start_sink "$PASSPHRASE"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    check "the passphrase never appears in the relay's log" bash -c "! grep -q '$PASSPHRASE' '$WORK/g.log'"
    start_pub "demo/enc" "wrong-passphrase-99" 8
    sleep 4
    check "a caller with the wrong passphrase is not accepted" no_stream demo/enc
    start_pub "demo/enc" "" 8
    sleep 4
    check "a caller with no passphrase is not accepted" no_stream demo/enc
    check "no session is logged for either" bash -c "! grep -q 'Accepted' '$WORK/g.log'"
    # A ban rule reads these lines, so the format is pinned (docs/3-operations/1-reliability.md).
    check "the wrong passphrase is logged with the caller's address, the reason and the streamid" \
        log_has_rejection 'reason=passphrase' 'streamid=demo/enc' "$WORK/g.log"
    check "the missing passphrase is logged with the reason encryption" \
        log_has_rejection 'reason=encryption' 'streamid=demo/enc' "$WORK/g.log"
    local rejected_before
    rejected_before="$(grep -c 'Rejected handshake' "$WORK/g.log")"
    start_pub "demo/enc" "$PASSPHRASE"
    check "a caller with the right passphrase is accepted and forwarded" wait_for 10 connected demo/enc
    check "data flows over the encrypted path" forwarding demo/enc
    check "an accepted caller adds no rejection line" bash -c \
        "[ \"\$(grep -c 'Rejected handshake' '$WORK/g.log')\" = '$rejected_before' ]"
    check "the startup line shows the output with its passphrase redacted" log_has "passphrase=<redacted>" "$WORK/g.log"
    check "the passphrase never appears in the log afterwards either" bash -c "! grep -q '$PASSPHRASE' '$WORK/g.log'"
}

scenario_output_passphrase() {
    ports 20
    local p1="$PASSPHRASE" p2="other-passphrase-4567"
    # output_passphrase_case <label> <input-pass> <output-pass or -> <sink-pass> <publisher-pass> <flows|blocked>
    # "-" leaves output_passphrase out of the config, so it defaults to the input's.
    output_passphrase_case() {
        local label="$1" in_pass="$2" out_pass="$3" sink_pass="$4" pub_pass="$5" expect="$6"
        kill_pids 2>/dev/null
        : >"$WORK/g.log"
        if [[ "$out_pass" == "-" ]]; then
            write_config "$WORK/c.json" "$in_pass"
        else
            write_config "$WORK/c.json" "$in_pass" "$out_pass"
        fi
        start_sink "$sink_pass"
        start_goryu "$WORK/c.json" "$WORK/g.log"
        start_pub "demo/op" "$pub_pass"
        if [[ "$expect" == flows ]]; then
            check "$label: the stream reaches the destination" wait_for 12 active_and_connected demo/op
            check "$label: bytes keep growing" forwarding demo/op
        else
            check "$label: the encoder is accepted" wait_for 10 active demo/op
            sleep 7
            check "$label: the destination is refused and retried" field_ge demo/op .retryFailures 1
            check "$label: and never connects" field_is demo/op .outputConnected false
        fi
        check "$label: neither passphrase is in the relay's log" bash -c \
            "! grep -qE '$p1|$p2' '$WORK/g.log'"
    }

    output_passphrase_case "encrypted input, plain destination" "$p1" "" "" "$p1" flows
    output_passphrase_case "a different passphrase on each side" "$p1" "$p2" "$p2" "$p1" flows
    output_passphrase_case "plain input, encrypted destination" "" "$p2" "$p2" "" flows
    output_passphrase_case "no output_passphrase: the destination uses the input's" "$p1" - "$p1" "$p1" flows
    output_passphrase_case "an empty output_passphrase does not fall back to the input's" "$p1" "" "$p1" "$p1" blocked
    output_passphrase_case "the destination uses its own passphrase, not the input's" "$p1" "$p2" "$p1" "$p1" blocked

    # The relay of the last case still runs. lastError holds less than this and the reason.
    local long_id; long_id="$(printf 'x%.0s' $(seq 1 500))"
    start_pub "$long_id" "$p1"
    check "lastError has the reject reason, however long the streamid" wait_for 15 field_has "$long_id" .lastError "reject=.*retrying in"

    kill_pids 2>/dev/null
    write_config "$WORK/bad.json" "$p1" "short"
    check "a too-short output_passphrase is refused" bash -c \
        "LD_LIBRARY_PATH='$LIB_DIR' timeout 5 '$BIN' '$WORK/bad.json' >'$WORK/bad.log' 2>&1; [ \$? -eq 1 ]"
    check "the error names output_passphrase and not its value" bash -c \
        "grep -q 'output_passphrase' '$WORK/bad.log' && ! grep -qE 'short|$p1' '$WORK/bad.log'"
}

scenario_sigterm() {
    ports 8
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_pub "demo/term"
    check "demo/term is up first" wait_for 10 connected demo/term
    kill -TERM "$GPID"
    check "SIGTERM with an active session exits within 6 s" exited_within "$GPID" 6
    local rc=0
    wait "$GPID" 2>/dev/null || rc=$?
    check "and exits with status 0" test "$rc" -eq 0
}


scenario_bonded() {
    ports 10
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    BOND_SECONDS=60 start_bonded demo/bond --locals 127.0.0.1,127.0.0.2 --drop-leg 1 --drop-after 14
    check "a bonded group is accepted and logged as bonded" wait_for 10 log_has "Accepted bonded SRT source" "$WORK/g.log"
    check "downstream connects" wait_for 10 active_and_connected demo/bond
    check "the input is reported as bonded" field_is demo/bond .input.bonded true
    check "a bonded input has no single peer" field_is demo/bond '.input.peer == null' true
    check "both legs are listed" wait_for 8 leg_count_is demo/bond 2
    check "each leg's arrival is logged" bash -c \
        "grep -q 'Bonded leg joined streamid=demo/bond leg=127.0.0.1:.* legs=' '$WORK/g.log' && grep -q 'Bonded leg joined streamid=demo/bond leg=127.0.0.2:.* legs=2' '$WORK/g.log'"
    # Leg state and counters are sampled once a second, so a leg that has just joined can
    # still read idle with no packets (seen on the Nov 16 nightly).
    check "both legs are running" wait_for 5 field_is demo/bond '[.input.legs[].state] | unique | join(",")' running
    check "each leg has its own source address" field_is demo/bond '[.input.legs[].ip] | sort | join(",")' 127.0.0.1,127.0.0.2
    check "each leg has received data" wait_for 5 field_is demo/bond '[.input.legs[].recvUniquePacketsTotal > 0] | all' true
    check "each leg reports its RTT" field_is demo/bond '[.input.legs[].rttMs | type] | unique | join(",")' number
    check "latency is the negotiated 240 ms, derived from the legs" field_is demo/bond .input.latencyMs 240
    check "group-level bandwidth is null, as documented" field_is demo/bond '.input.bandwidthMbps == null' true
    check "group-level belatedAvgMs is null, as documented" field_is demo/bond '.input.belatedAvgMs == null' true
    check "group-level loss is null, as documented" field_is demo/bond '.input.recvLossTotal == null' true
    check "bytes are forwarded and keep growing" forwarding demo/bond
    sleep 5
    check "the relay forwards each packet once, not once per leg" forwarded_once_not_per_leg demo/bond
    check "a leg that goes down disappears from legs[]" wait_for 15 leg_count_is demo/bond 1
    check "the remaining leg is the one that was not dropped" field_is demo/bond '.input.legs[0].ip' 127.0.0.1
    check "the lost leg is logged with its address and the legs left" wait_for 5 log_has "Bonded leg left streamid=demo/bond leg=127.0.0.2:[0-9]* legs=1" "$WORK/g.log"
    check "exactly two joins were logged, none for a leg that stayed" bash -c \
        "[ \$(grep -c 'Bonded leg joined streamid=demo/bond' '$WORK/g.log') -eq 2 ] && [ \$(grep -c 'Bonded leg left streamid=demo/bond' '$WORK/g.log') -eq 1 ]"
    check "the stream is still bonded and active" field_is demo/bond '[.input.bonded, .inputActive] | all' true
    check "forwarding continues on the surviving leg" forwarding demo/bond
    kill "$PUB_PID" 2>/dev/null
    check "the stream disappears when the group ends" wait_for 10 no_stream demo/bond
    check "the close is logged" wait_for 5 log_has "Connection closed .*streamid=demo/bond" "$WORK/g.log"
}

scenario_bonded_legs() {
    ports 11
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    BOND_SECONDS=40 start_bonded demo/legs --locals 127.0.0.1 --add-local 127.0.0.2 --add-after 6
    check "a group with a single leg is already bonded" wait_for 10 field_is demo/legs .input.bonded true
    check "it starts with one leg" wait_for 5 leg_count_is demo/legs 1
    check "a leg that joins later is added to the same stream" wait_for 15 leg_count_is demo/legs 2
    check "the late leg's arrival is logged with the new leg count" wait_for 5 log_has "Bonded leg joined streamid=demo/legs leg=127.0.0.2:[0-9]* legs=2" "$WORK/g.log"
    check "there is still only one stream" stream_count_is 1
    check "the relay logged one accepted session per leg connection" bash -c "[ \$(grep -c 'Accepted bonded' '$WORK/g.log') -ge 1 ]"
    check "forwarding continues with the extra leg" forwarding demo/legs
}

scenario_bonded_duplicate() {
    ports 12
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    BOND_SECONDS=40 start_bonded demo/dup
    check "demo/dup is up first" wait_for 10 active_and_connected demo/dup
    start_pub "demo/dup" "" 15
    check "a plain publisher on an active bonded streamid is rejected" wait_for 12 log_has "Duplicate publisher rejected for active streamid=demo/dup" "$WORK/g.log"
    check "the bonded stream keeps forwarding" forwarding demo/dup
}

scenario_bonded_takeover() {
    ports 13
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_silent_bonded demo/stale --locals 127.0.0.1,127.0.0.2
    check "the silent bonded publisher is accepted" wait_for 10 active_and_connected demo/stale
    check "its group has both legs" wait_for 8 leg_count_is demo/stale 2
    sleep 3 # past the seed clip, and well before the 10 s silence close (see scenario_takeover)
    BOND_SECONDS=40 start_bonded demo/stale
    check "the takeover of the stale bonded publisher is logged" wait_for 15 log_has "Duplicate publisher takeover for stale streamid=demo/stale" "$WORK/g.log"
    check "the stale group's session is closed" wait_for 10 log_has "Connection closed .*streamid=demo/stale" "$WORK/g.log"
    start_sink
    check "the replacement forwards" wait_for 25 active_and_connected demo/stale
    check "bytes keep growing" forwarding demo/stale
    check "the relay is still running" kill -0 "$GPID"
}

scenario_bonded_passphrase() {
    ports 14
    write_config "$WORK/c.json" "$PASSPHRASE"
    start_sink "$PASSPHRASE"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    check "a bonded caller with the wrong passphrase cannot connect" bash -c \
        "LD_LIBRARY_PATH='$LIB_DIR' timeout 15 '$BONDED' --port $IN --streamid demo/enc --passphrase wrong-passphrase-99 </dev/null >/dev/null 2>&1; [ \$? -ne 0 ]"
    check "a bonded caller with no passphrase cannot connect" bash -c \
        "LD_LIBRARY_PATH='$LIB_DIR' timeout 15 '$BONDED' --port $IN --streamid demo/enc </dev/null >/dev/null 2>&1; [ \$? -ne 0 ]"
    check "and no session was created for it" bash -c "! grep -q Accepted '$WORK/g.log'"
    check "the rejected bonded callers are logged with the reason" \
        log_has_rejection 'reason=passphrase' 'streamid=demo/enc' "$WORK/g.log"
    check "the missing passphrase is logged as encryption for a bonded caller too" \
        log_has_rejection 'reason=encryption' 'streamid=demo/enc' "$WORK/g.log"
    BOND_SECONDS=30 start_bonded demo/enc --passphrase "$PASSPHRASE"
    check "a bonded caller with the right passphrase is accepted" wait_for 10 active_and_connected demo/enc
    check "data flows over the encrypted group" forwarding demo/enc
    check "the passphrase is not in the relay's log" bash -c "! grep -q '$PASSPHRASE' '$WORK/g.log'"
}

scenario_bonded_shutdown() {
    ports 15
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    BOND_SECONDS=40 start_bonded demo/term
    check "demo/term is up first" wait_for 10 active_and_connected demo/term
    kill -TERM "$GPID"
    check "SIGTERM with an active bonded session exits within 6 s" exited_within "$GPID" 6
    local rc=0
    wait "$GPID" 2>/dev/null || rc=$?
    check "and exits with status 0" test "$rc" -eq 0
}

scenario_bonded_abrupt_end() {
    ports 16
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    BOND_SECONDS=40 start_bonded demo/kill
    check "demo/kill is up first" wait_for 10 active_and_connected demo/kill
    kill -KILL "$PUB_PID"
    check "a bonded caller that vanishes (all legs silent) ends its session" wait_for 15 no_stream demo/kill
    check "and the close is logged" wait_for 5 log_has "Connection closed .*streamid=demo/kill" "$WORK/g.log"
    check "the relay is still running" kill -0 "$GPID"
}


scenario_shutdown_silent() {
    ports 18
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_silent_pub "demo/plain-silent"
    check "demo/plain-silent is up first" wait_for 10 active demo/plain-silent
    start_silent_bonded "demo/bonded-silent" --locals 127.0.0.1,127.0.0.2
    check "demo/bonded-silent is up first" wait_for 10 active demo/bonded-silent
    sleep 3 # past the seed clip: both publishers are now connected and silent
    kill -TERM "$GPID"
    check "SIGTERM with a silent plain and a silent bonded session exits within 6 s" exited_within "$GPID" 6
    local rc=0
    wait "$GPID" 2>/dev/null || rc=$?
    check "and exits with status 0" test "$rc" -eq 0
}

# A caller that connects and sends nothing would otherwise keep its session as long as
# its connection stays up; enough of them fill the session table.
scenario_silent() {
    ports 27
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_pub "demo/live" "" 60
    start_silent_pub "demo/quiet"
    check "the silent publisher is accepted" wait_for 10 active demo/quiet
    check "it is closed after 10 s without a packet" wait_for 16 log_has "Connection closed .*streamid=demo/quiet reason=input_silent" "$WORK/g.log"
    check "and its stream is gone" wait_for 3 no_stream demo/quiet
    check "a publisher that keeps sending is not closed" bash -c "! grep -q 'Connection closed .*streamid=demo/live' '$WORK/g.log'"
    check "and keeps forwarding" forwarding demo/live
    start_numbered plain demo/stops 1200 --hold 30 # about 3.6 s at 2 Mbit/s
    check "a publisher's receive rate is reported" wait_for 5 field_is demo/stops '.input.recvRateMbps > 1' true
    check "and falls to 0 when it stops sending" wait_for 8 field_is demo/stops '.input.recvRateMbps == 0' true
}

scenario_bonded_silent() {
    ports 28
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_silent_bonded demo/quiet --locals 127.0.0.1,127.0.0.2
    check "the silent bonded publisher is accepted" wait_for 10 active demo/quiet
    check "both legs brought something" wait_for 5 field_is demo/quiet '.input.legs | length == 2 and all(.recvPacketsTotal > 0)' true
    check "their receive rates fall to 0" wait_for 6 field_is demo/quiet '.input.legs | length == 2 and all(.recvRateMbps == 0)' true
    check "it is closed after 10 s without a packet" wait_for 16 log_has "Connection closed .*streamid=demo/quiet reason=input_silent" "$WORK/g.log"
    check "and its stream is gone" wait_for 3 no_stream demo/quiet
    check "the relay is still running" kill -0 "$GPID"
}

scenario_bonded_backup() {
    ports 21
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    # 127.0.0.1 has the higher weight, so it is the main leg; it is closed at 24 s.
    BOND_SECONDS=45 BOND_RATE=4M start_bonded demo/bk --type backup \
        --locals 127.0.0.1,127.0.0.2 --weights 10,5 --drop-leg 0 --drop-after 24
    check "a main/backup group is accepted and forwarded" wait_for 12 active_and_connected demo/bk
    check "it is reported as bonded with both legs" wait_for 8 leg_count_is demo/bk 2
    leg_field() { stream_jq demo/bk "[.input.legs[] | select(.ip==\"$1\") | $2][0]"; }
    check "the main leg (higher weight) carries the stream" wait_for 15 bash -c \
        "$(declare -f stream_jq status leg_field); STATUS=$STATUS; [ \"\$(leg_field 127.0.0.1 .state)\" = running ]"
    check "the backup leg is idle" wait_for 15 bash -c \
        "$(declare -f stream_jq status leg_field); STATUS=$STATUS; [ \"\$(leg_field 127.0.0.2 .state)\" = idle ]"
    check "the idle backup carries no data" bash -c \
        "$(declare -f stream_jq status leg_field); STATUS=$STATUS; [ \"\$(leg_field 127.0.0.2 '.recvRateMbps < 0.2')\" = true ]"
    # A one-second rate sample can dip on a starved runner, so give it a few tries.
    check "the main leg carries the whole stream" wait_for 10 bash -c \
        "$(declare -f stream_jq status leg_field); STATUS=$STATUS; [ \"\$(leg_field 127.0.0.1 '.recvRateMbps > 2')\" = true ]"
    check "bytes keep growing" forwarding demo/bk
    check "the loss of the main leg is logged" wait_for 30 log_has "Bonded leg left streamid=demo/bk leg=127.0.0.1:[0-9]* legs=1" "$WORK/g.log"
    check "the backup leg takes over and is now running" wait_for 10 bash -c \
        "$(declare -f stream_jq status leg_field); STATUS=$STATUS; [ \"\$(leg_field 127.0.0.2 .state)\" = running ]"
    check "forwarding continues on the backup leg" forwarding demo/bk
    check "the downstream never reconnected" field_is demo/bk .retryFailures 0
    check "and is still connected" field_is demo/bk .outputConnected true
}

# What the main leg brought is still in the latency buffer when it closes. libsrt's blocking
# receive skips a closed leg, and it spun until libsrt had removed the leg, so those packets were
# lost and, with nothing more to receive, a core was busy for a minute.
scenario_bonded_leg_closes() {
    ports 86
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_readers moving demo/moving
    start_readers quiet demo/quiet
    local backup=(--type backup --locals 127.0.0.1,127.0.0.2 --weights 10,1 --latency 1000 --drop-leg 0 --drop-after 2)
    NUMBERED_RATE=4000 start_numbered bonded demo/moving 4000 "${backup[@]}" --hold 2
    check "the backup group sends on after its main leg closed" exited_within "$PUB_PID" 40
    check "no packet is lost with the leg" readers_are moving "$WHOLE and .messages == 4000"
    # The leg closes just after the last message, and nothing follows.
    NUMBERED_RATE=4000 start_numbered bonded demo/quiet 1345 "${backup[@]}" --hold 30
    check "the group goes quiet as its main leg closes" wait_for 10 log_has "Bonded leg left streamid=demo/quiet" "$WORK/g.log"
    check "without costing a core" stays_calm "$GPID"
    check "what the leg had brought still arrives" readers_are quiet "$WHOLE and .messages == 1345"
    check "and the silent publisher is closed in time" wait_for 14 log_has \
        "Connection closed .*streamid=demo/quiet reason=input_silent" "$WORK/g.log"
}

# The only leg is replaced while the session waits for a downstream that does not answer, so it
# sees neither the leg close nor the group without one. libsrt had marked the group as failed by
# then, for good: waiting for that mark as well as for packets, the session never waited again.
scenario_bonded_leg_replaced() {
    ports 87
    write_config "$WORK/c.json" ""
    python3 -c "import socket,time; s=socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(('127.0.0.1', $OUT)); time.sleep(60)" &
    local deaf=$!
    PIDS+=("$deaf")
    wait_for 5 sink_listening
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_numbered bonded demo/swap 20000 --locals 127.0.0.1 --swap-local 127.0.0.2 --swap-after 1
    check "the first connect gets no answer" wait_for 8 log_has "Output publish retry streamid=demo/swap failures=1" "$WORK/g.log"
    check "the leg was replaced meanwhile" log_has "swapped leg 0" "$WORK/bonded.log"
    kill "$deaf"; wait "$deaf" 2>/dev/null
    start_serving_downstream
    check "the stream reaches the downstream" wait_for 20 active_and_connected demo/swap
    check "over the new leg" wait_for 5 field_is demo/swap '[.input.legs[].ip] | tostring' '["127.0.0.2"]'
    check "without costing a core" stays_calm "$GPID"
    check "and it is still flowing" forwarding demo/swap
}

scenario_bonded_flap() {
    ports 19
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    BOND_SECONDS=60 start_bonded demo/flap --locals 127.0.0.1,127.0.0.2 \
        --flap-leg 1 --flap-interval 1.2 --flap-toggles 18
    check "the flapping group is accepted" wait_for 10 active_and_connected demo/flap
    check "the relay keeps forwarding while a leg flaps" forwarding demo/flap
    # 2 joins at the start and about 18 changes: more than the 12 lines allowed per 30 s
    check "the flapping is summarised once its window ends" wait_for 50 log_has \
        "Bonded leg events suppressed streamid=demo/flap count=[0-9]*" "$WORK/g.log"
    check "no more than 12 leg lines were written in that window" bash -c \
        "[ \$(grep -cE 'Bonded leg (joined|left) streamid=demo/flap' '$WORK/g.log') -eq 12 ]"
    check "the relay is still running and the stream is up" active demo/flap
}

scenario_churn() {
    ports 17
    write_config "$WORK/c.json" ""
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    sleep 1
    local fds_before threads_before i
    fds_before="$(open_fds "$GPID")"; threads_before="$(threads "$GPID")"
    for i in 1 2 3 4 5 6; do
        BOND_SECONDS=3 start_bonded demo/churn
        wait_for 10 active demo/churn || break
        sleep 2
        kill "$PUB_PID" 2>/dev/null
        wait_for 15 no_stream demo/churn || break
    done
    for i in 1 2 3 4 5 6; do
        start_pub "demo/churnp" "" 3
        wait_for 10 active demo/churnp || break
        sleep 2
        kill "$PUB_PID" 2>/dev/null
        wait_for 15 no_stream demo/churnp || break
    done
    check "twelve connect/disconnect cycles leave no stream behind" stream_count_is 0
    sleep 3
    check "the relay is still running" kill -0 "$GPID"
    check "open file descriptors did not grow (before $fds_before, after $(open_fds "$GPID"))" \
        test "$(open_fds "$GPID")" -le $((fds_before + 3))
    check "threads did not grow (before $threads_before, after $(threads "$GPID"))" \
        test "$(threads "$GPID")" -le $((threads_before + 1))
}

# glibc sizes a thread's stack from the stack limit of the process. The status reply
# used to build its snapshot of the whole session table (about 1.5 MB) on the status
# thread's stack, so under a 1 MB limit the first status request crashed the relay.
scenario_status_small_stack() {
    ports 26
    write_config "$WORK/c.json" ""
    (ulimit -s 1024; exec env LD_LIBRARY_PATH="$LIB_DIR" "$BIN" "$WORK/c.json" >"$WORK/g.log" 2>&1) &
    GPID=$!
    PIDS+=("$GPID")
    check "the status endpoint answers under a 1 MB stack limit" wait_for 5 status
    check "it answers again" status_has '.streamStates | length == 0'
    check "the relay is still alive" kill -0 "$GPID"
}

# --- the publish hook -------------------------------------------------------

# start_kind <plain|bonded> <streamid>: a publisher of that kind; sets PUB_PID
start_kind() { if [[ "$1" == bonded ]]; then start_bonded "$2"; else start_pub "$2"; fi; }

hook_decides() { # hook_decides <plain|bonded>
    write_hook_config "$WORK/c.json"
    start_hook 403
    # Says "accepted" for any connection the relay makes downstream.
    LD_LIBRARY_PATH="$LIB_DIR" "$CLOSING_SINK" --port "$OUT" >"$WORK/closing-sink.log" 2>&1 &
    local closing_sink=$!
    PIDS+=("$closing_sink")
    check "the closing sink is listening" wait_for 5 sink_listening
    start_goryu "$WORK/c.json" "$WORK/g.log"
    check "the startup log names the hook's host and port" log_has "Publish hook on: asking 127.0.0.1:$HOOK " "$WORK/g.log"

    start_kind "$1" demo/no
    check "a publisher the hook refuses is logged with the status" wait_for 10 log_has \
        "Publisher refused peer=127\\.0\\.0\\.[12]:[0-9]* reason=hook_refused status=403 streamid=demo/no\$" "$WORK/g.log"
    check "it is disconnected" exited_within "$PUB_PID" 10
    check "it has no stream" no_stream demo/no
    sleep 1
    check "and no downstream connection was made" log_lacks accepted "$WORK/closing-sink.log"
    check "the hook got the streamid and the address in a POST" log_has \
        'request=POST /sekret-path?token=sekret-token HTTP/1.1 body={"streamid":"demo/no","ip":"127\.0\.0\.[12]"}$' "$WORK/hook.log"

    kill "$closing_sink"; wait "$closing_sink" 2>/dev/null
    start_sink
    hook_answers 200
    start_kind "$1" demo/yes
    check "a publisher the hook allows is forwarded" wait_for 10 active_and_connected demo/yes
    check "bytes keep growing" forwarding demo/yes
    # Only the allowed one is counted. A refused group can be asked about twice: when its first
    # leg is closed before the second connects, the second is a publisher of its own.
    check "the hook was asked once about the publisher it allows" hook_requests_for demo/yes 1
    hook_answers 403
    check "a later refusal does not touch a running stream" forwarding demo/yes
    check "the hook's path and query are not in the relay's log" log_lacks sekret "$WORK/g.log"
}
scenario_hook() { ports 29; hook_decides plain; }
scenario_bonded_hook() { ports 30; hook_decides bonded; }

scenario_hook_off() {
    ports 31
    printf '{"input_host":"127.0.0.1","input_port":%d,"output_host":"127.0.0.1","output_port":%d,"status_port":%d,"passphrase":"","publish_hook":""}\n' \
        "$IN" "$OUT" "$STATUS" >"$WORK/c.json"
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    check "an empty publish_hook is off, and the log says so" log_has "Publish hook off" "$WORK/g.log"
    start_pub demo/key
    check "publishers are forwarded without asking" wait_for 10 active_and_connected demo/key
}

# A hook that is down or hangs refuses newcomers only.
scenario_hook_down() {
    ports 32
    write_hook_config "$WORK/c.json"
    start_hook 200
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_pub demo/live
    check "a stream is up" wait_for 10 active_and_connected demo/live

    hook_answers hang
    start_pub demo/hang
    check "the hook has the question and does not answer" wait_for 10 log_has '"streamid":"demo/hang"' "$WORK/hook.log"
    check "the live stream keeps flowing meanwhile" forwarding demo/live
    check "a hook that never answers refuses the publisher" wait_for 5 log_has \
        'Publisher refused .* reason=hook_failed error="timed out waiting for the reply" streamid=demo/hang$' "$WORK/g.log"
    check "within the 2 s deadline" log_gap_at_most 2200 "Accepted .*streamid=demo/hang" "Publisher refused .*streamid=demo/hang" "$WORK/g.log"
    check "and it is disconnected" exited_within "$PUB_PID" 10

    kill "$HOOK_PID"; wait "$HOOK_PID" 2>/dev/null
    start_pub demo/down
    check "a hook that is down refuses the publisher" wait_for 10 log_has \
        'Publisher refused .* reason=hook_failed error="connect: Connection refused" streamid=demo/down$' "$WORK/g.log"
    check "without waiting for the deadline" log_gap_at_most 1000 "Accepted .*streamid=demo/down" "Publisher refused .*streamid=demo/down" "$WORK/g.log"
    check "and it is disconnected too" exited_within "$PUB_PID" 10
    check "neither has a stream" stream_count_is 1
    check "the live stream still flows" forwarding demo/live
    check "and never lost its downstream" field_is demo/live .retryFailures 0

    start_hook 200
    start_pub demo/back
    check "publishers are allowed again once the hook is back" wait_for 10 active demo/back
    check "the hook's path and query are not in the relay's log" log_lacks sekret "$WORK/g.log"
}

# The hook is asked before the claim: a refused publisher must not close a stale session.
hook_guards_a_stale_stream() { # hook_guards_a_stale_stream <plain|bonded>
    write_hook_config "$WORK/c.json"
    start_hook 200
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    if [[ "$1" == bonded ]]; then start_silent_bonded demo/stale; else start_silent_pub demo/stale; fi
    check "the silent publisher is accepted" wait_for 10 active demo/stale
    sleep 3 # as in scenario_takeover: a duplicate that is let in now would take over
    hook_answers 403
    start_kind "$1" demo/stale
    check "the newcomer is refused by the hook" wait_for 10 log_has "Publisher refused .* status=403 streamid=demo/stale" "$WORK/g.log"
    check "the stale stream ends by its own silence limit" wait_for 12 log_has "Connection closed .*streamid=demo/stale reason=input_silent" "$WORK/g.log"
    check "and was not taken over" log_lacks "Duplicate publisher" "$WORK/g.log"
}
scenario_hook_takeover() { ports 33; hook_guards_a_stale_stream plain; }
scenario_bonded_hook_takeover() { ports 34; hook_guards_a_stale_stream bonded; }

scenario_hook_shutdown() {
    ports 35
    write_hook_config "$WORK/c.json"
    start_hook hang
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_pub demo/wait
    check "a request is pending" wait_for 10 log_has '"streamid":"demo/wait"' "$WORK/hook.log"
    local t0 t1 rc=0
    t0="$(uptime_ms)"
    kill -TERM "$GPID"
    check "SIGTERM with a pending request exits" exited_within "$GPID" 6
    t1="$(uptime_ms)"
    check "within the deadline (took $((t1 - t0)) ms)" test $((t1 - t0)) -le 2500
    wait "$GPID" 2>/dev/null || rc=$?
    check "and exits with status 0" test "$rc" -eq 0
}

# A publisher that leaves while its question is pending must not claim the stream or make a
# downstream connection once the hook allows it. The answer is held back until the relay has
# had time to see it leave, and still has to arrive within the hook's 2 s.
hook_outlives_its_publisher() { # hook_outlives_its_publisher <plain|bonded>
    write_hook_config "$WORK/c.json"
    start_hook wait
    LD_LIBRARY_PATH="$LIB_DIR" "$CLOSING_SINK" --port "$OUT" >"$WORK/closing-sink.log" 2>&1 &
    PIDS+=("$!")
    check "the closing sink is listening" wait_for 5 sink_listening
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_kind "$1" demo/gone
    check "a request is pending" wait_for 10 log_has '"streamid":"demo/gone"' "$WORK/hook.log"
    # Either publisher has to close its connection, or the relay sees nothing for 5 s. The
    # bonded caller does when its input ends, so its ffmpeg is the one to stop.
    local source="$PUB_PID"
    [[ "$1" == bonded ]] && source="${PIDS[${#PIDS[@]} - 2]}"
    kill "$source"
    # Not waiting for the process: libsrt's cleanup in it can take about a second.
    sleep 0.8
    hook_answers 200
    check "the session ends when the answer comes, and says why" wait_for 5 log_has \
        "Publisher dropped after the publish hook answered peer=127\\.0\\.0\\.[12]:[0-9]* reason=input_disconnected streamid=demo/gone\$" "$WORK/g.log"
    sleep 1
    check "no downstream connection was made" log_lacks accepted "$WORK/closing-sink.log"
    check "it has no stream" no_stream demo/gone
}
scenario_hook_departed() { ports 43; hook_outlives_its_publisher plain; }
scenario_bonded_hook_departed() { ports 44; hook_outlives_its_publisher bonded; }

# An answer that allows the publisher after shutdown began ends the session too.
scenario_hook_shutdown_answered() {
    ports 45
    write_hook_config "$WORK/c.json"
    start_hook wait
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_pub demo/wait
    check "a request is pending" wait_for 10 log_has '"streamid":"demo/wait"' "$WORK/hook.log"
    kill -TERM "$GPID"
    sleep 0.3
    hook_answers 200
    check "SIGTERM exits" exited_within "$GPID" 6
    check "the dropped publisher is logged" log_has \
        "Publisher dropped after the publish hook answered .* reason=shutdown streamid=demo/wait\$" "$WORK/g.log"
    check "and no downstream connect was tried" log_lacks "srt_connect" "$WORK/g.log"
}

# The hook is asked again before a downstream reconnect, so a key revoked while its stream
# is up ends the session once the downstream drops the stream, and not before.
hook_revokes_a_live_stream() { # hook_revokes_a_live_stream <plain|bonded>
    write_hook_config "$WORK/c.json"
    start_hook 200
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_kind "$1" demo/live
    check "a stream is up" wait_for 10 active_and_connected demo/live
    hook_answers 403
    check "it keeps flowing after the key is revoked" forwarding demo/live
    sleep 3
    check "and still does later" forwarding demo/live
    check "nobody asked while it was connected" hook_requests_are 1

    kill "$SINK_PID"; wait "$SINK_PID" 2>/dev/null
    check "the session ends once the downstream drops the stream" wait_for 15 log_has \
        "Connection closed .*streamid=demo/live reason=hook_refused" "$WORK/g.log"
    check "the publisher is disconnected" exited_within "$PUB_PID" 10
    check "the stream is gone" no_stream demo/live
    check "the hook was asked once more" hook_requests_are 2
    check "and no reconnect was tried" log_lacks "srt_connect failed" "$WORK/g.log"
}
hook_requests_for() { # hook_requests_for <streamid> <expected number>
    local n; n="$(grep -c "\"streamid\":\"$1\"" "$WORK/hook.log")"
    echo "asked $n time(s) about $1" >&2
    ((n == $2))
}
hook_requests_are() { [[ "$(wc -l <"$WORK/hook.log")" -eq "$1" ]]; }
scenario_hook_revoked() { ports 36; hook_revokes_a_live_stream plain; }
scenario_bonded_hook_revoked() { ports 37; hook_revokes_a_live_stream bonded; }

# A broken hook must not end a live stream, which is the opposite of its effect on a new one.
hook_down_reconnects() { # hook_down_reconnects <plain|bonded>
    write_hook_config "$WORK/c.json"
    start_hook 200
    start_sink
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_kind "$1" demo/live
    check "a stream is up" wait_for 10 active_and_connected demo/live
    kill "$HOOK_PID"; wait "$HOOK_PID" 2>/dev/null
    kill "$SINK_PID"; wait "$SINK_PID" 2>/dev/null
    check "the downstream's loss is noticed" wait_for 10 log_has "Output send retry streamid=demo/live" "$WORK/g.log"
    start_sink
    check "the stream recovers with the hook down" wait_for 25 active_and_connected demo/live
    check "bytes keep growing" forwarding demo/live
    check "the failed question is logged with its cause" log_has \
        'Publish hook failed, reconnecting anyway peer=127\.0\.0\.[12]:[0-9]* error="connect: Connection refused" streamid=demo/live$' "$WORK/g.log"
    check "the publisher never left" kill -0 "$PUB_PID"
    check "and its session is the same one" log_lacks "Connection closed" "$WORK/g.log"
    check "the hook's path and query are not in the relay's log" log_lacks sekret "$WORK/g.log"
}
scenario_hook_down_reconnect() { ports 38; hook_down_reconnects plain; }
scenario_bonded_hook_down_reconnect() { ports 39; hook_down_reconnects bonded; }

# The session does not read its input while it asks (1 s) or connects (3 s). A duplicate that
# waits through both must not find the stream stale. It has to begin its 6 s wait just after
# the stall begins, or it is rejected before a stall that is too long would show, so the
# hook hangs for the running session's question only.
hook_stall_is_not_stale() { # hook_stall_is_not_stale <plain|bonded>
    write_hook_config "$WORK/c.json"
    start_hook 200
    start_goryu "$WORK/c.json" "$WORK/g.log" # and no downstream: a connect takes its 3 s
    start_kind "$1" demo/key
    local holder="$PUB_PID"
    check "the downstream is retried" wait_for 20 log_has "retry_ms=2000" "$WORK/g.log"
    hook_answers hang
    check "the hook hangs before the next reconnect" wait_for 5 log_has "answer=hang" "$WORK/hook.log"
    hook_answers 200
    start_kind "$1" demo/key
    check "a duplicate waits and is rejected" wait_for 12 log_has "Duplicate publisher rejected for active streamid=demo/key" "$WORK/g.log"
    check "the running session's question timed out" log_has \
        'Publish hook failed, reconnecting anyway .* error="timed out waiting for the reply" streamid=demo/key$' "$WORK/g.log"
    check "and its connect timed out while the duplicate waited" log_has "retry_ms=4000" "$WORK/g.log"
    check "the flowing stream was not taken over" log_lacks takeover "$WORK/g.log"
    check "its publisher is still connected" kill -0 "$holder"
    check "and active" active demo/key
}
scenario_hook_stall() { ports 40; hook_stall_is_not_stale plain; }
scenario_bonded_hook_stall() { ports 41; hook_stall_is_not_stale bonded; }

# Shutdown while a running session asks: it must not go on to a 3 s connect afterwards.
scenario_hook_reconnect_shutdown() {
    ports 42
    write_hook_config "$WORK/c.json"
    start_hook 200
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_pub demo/key
    check "the first connect fails" wait_for 10 log_has "retry_ms=1000" "$WORK/g.log"
    hook_answers hang
    check "a request before the reconnect is pending" wait_for 5 log_has "answer=hang" "$WORK/hook.log"
    local t0 t1
    t0="$(uptime_ms)"
    kill -TERM "$GPID"
    check "SIGTERM exits" exited_within "$GPID" 6
    t1="$(uptime_ms)"
    check "without a connect after the answer (took $((t1 - t0)) ms)" test $((t1 - t0)) -le 2500
}

# --- serve mode -------------------------------------------------------------

# In these scenarios the relay has a reader_port (OUT) instead of a downstream. The
# publisher sends a numbered stream and tests/e2e/reader_client.c says what each reader got.

write_serve_config() { # write_serve_config <file> [<more keys, starting with a comma>]
    printf '{"input_host":"%s","input_port":%d,"status_port":%d,"passphrase":"","reader_port":%d%s}\n' \
        "${INPUT_HOST:-0.0.0.0}" "$IN" "$STATUS" "$OUT" "${2:-}" >"$1"
}

# start_readers <name> <streamid> [reader_client options...]: sets READER_PID; the report is
# $WORK/<name>.json. Waits until every connection has been tried, so it removes the report of
# an earlier use of the name.
start_readers() {
    local name="$1" sid="$2"; shift 2
    rm -f "$WORK/$name.json"
    LD_LIBRARY_PATH="$LIB_DIR" "$READER_CLIENT" --port "$OUT" --streamid "$sid" --report "$WORK/$name.json" "$@" \
        >>"$WORK/reader.log" 2>&1 &
    READER_PID=$!
    PIDS+=("$READER_PID")
    wait_for 30 test -s "$WORK/$name.json" || echo "start_readers: no report from $name after 30 s" >&2
}

# start_numbered <plain|bonded> <streamid> <messages> [bonded_caller options...]; sets PUB_PID.
# NUMBERED_RATE is in kbit/s: at 2000, 100 messages take about 0.3 s.
start_numbered() {
    local type=broadcast sid="$2" messages="$3"
    if [[ "$1" == plain ]]; then type=plain; else must_be_bonded; fi
    shift 3
    LD_LIBRARY_PATH="$LIB_DIR" "$BONDED" --port "$IN" --streamid "$sid" --type "$type" \
        --sequence "${NUMBERED_RATE:-2000}" --messages "$messages" "$@" </dev/null >>"$WORK/bonded.log" 2>&1 &
    PUB_PID=$!
    PIDS+=("$PUB_PID")
}

# readers_are <name> <jq condition on one reader>: true for every reader of the report
readers_are() {
    jq -e "length > 0 and all(.[]; $2)" "$WORK/$1.json" && return 0
    jq -c "[.[] | select(($2) | not)][:2][]" "$WORK/$1.json" >&2
    return 1
}
WHOLE='.missing == 0 and .disordered == 0 and .bad == 0'
log_count_is() { # log_count_is <n> <pattern> <log>
    local n; n="$(grep -c -- "$2" "$3")"
    echo "count=$n" >&2
    [[ "$n" == "$1" ]]
}

# Every reader in the status, under its stream or waiting.
ALL_READERS='[.streamStates[].readers[], .waitingReaders[]]'
# listed <name> <jq expression>: over the status entries of the readers in that report. A
# report's readers share a port, up to 32 to each.
listed() {
    local port; port="$(jq '.[0].port' "$WORK/$1.json")" || return 1
    status | jq -e --argjson port "$port" "$ALL_READERS | map(select(.port == \$port)) | $2"
}
# total <name> <field>: that field, summed over the report's readers.
total() { listed "$1" "map(.$2) | add // 0"; }
grows() { # grows <name> <field>
    local a b
    a="$(total "$1" "$2")" || return 1
    sleep 1.5
    b="$(total "$1" "$2")" || return 1
    echo "$2 of $1: $a, then $b" >&2
    ((b > a))
}
stands_still() { # stands_still <name> <field>: above 0 and not growing
    local a b
    a="$(total "$1" "$2")" || return 1
    sleep 2.5
    b="$(total "$1" "$2")" || return 1
    echo "$2 of $1: $a, then $b" >&2
    ((a > 0 && b == a))
}
# The payload of messages 0 to n-1 of the numbered stream (tests/e2e/numbered_ts.h).
numbered_bytes() { local n="$1" r=$(($1 % 7)); echo $((188 * (n / 7 * 28 + r * (r + 1) / 2))); }

serve_basics() { # serve_basics <plain|bonded>
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    check "the log says where readers are served" log_has "serving readers on 127.0.0.1:$OUT" "$WORK/g.log"
    start_readers early demo/key --count 5
    start_readers other demo/other --count 1
    check "readers that connect first are logged as waiting" log_count_is 5 \
        "Reader joined peer=127.0.0.1:[0-9]* publisher=no streamid=demo/key\$" "$WORK/g.log"
    start_numbered "$1" demo/key 3000
    local pub="$PUB_PID"
    start_numbered plain demo/other 1500
    check "the publisher's stream is active" wait_for 5 active demo/key
    check "its input is reported as $1" field_is demo/key .input.bonded "$([[ "$1" == bonded ]] && echo true || echo false)"
    sleep 1 # past the publisher's latency, so that messages have gone out
    start_readers late demo/key --count 3
    check "a reader that joins a live stream is logged so" log_count_is 3 \
        "Reader joined peer=127.0.0.1:[0-9]* publisher=yes streamid=demo/key\$" "$WORK/g.log"
    check "the stream lists its 8 readers" field_is demo/key '.readers | length' 8
    check "the other stream its own" field_is demo/other '.readers | length' 1
    check "none is waiting" status_has '.waitingReaders == []'
    check "a serving stream has nothing to say about a downstream" status_has \
        '.streamStates | all(.outputConnected == false and .retryFailures == 0 and .forwardedPackets == 0
            and .forwardedBytes == 0 and .lastPacketAt == 0 and .output == null)'
    check "a reader has a port, a time and what it was sent" wait_for 3 listed late \
        'length == 3 and all(.port > 0 and .connectedAt > 1700000000000 and .bytesSent > 0 and .packetsDropped == 0)'
    check "the bytes of a healthy reader grow" grows early bytesSent
    check "the publisher sends all 3000 messages" exited_within "$pub" 30
    sleep 0.5 # the readers' own latency, and the report's interval
    check "readers that were there first got every message, whole and in order" \
        readers_are early "$WHOLE and .messages == 3000 and .first == 0 and .last == 2999"
    check "late readers got every message from when they joined" \
        readers_are late "$WHOLE and .first > 0 and .last == 2999 and .messages == 3000 - .first"
    check "the other stream's reader got its own publisher only" \
        readers_are other "$WHOLE and .messages == 1500 and .publishers == 1"
    check "the publisher's close line counts what it sent" \
        log_has "Connection closed .*streamid=demo/key reason=input_disconnected .*packets_received=3000\$" "$WORK/g.log"
    check "readers stay when the publisher goes" readers_are early '.state == "open"'
    check "bytesSent is the payload each reader got" listed early \
        "length == 5 and all(.bytesSent == $(numbered_bytes 3000))"
    check "and they are listed as waiting" wait_for 8 status_has \
        '.streamStates == [] and (.waitingReaders | length == 9 and all(.streamId | startswith("demo/")))'
    check "and are closed 10 s later" wait_for 13 log_count_is 8 \
        "Reader closed peer=127.0.0.1:[0-9]* reason=no_publisher .*packets_dropped=0 streamid=demo/key\$" "$WORK/g.log"
    check "and leave the status" status_has '.waitingReaders | all(.streamId != "demo/key")'
    # The wait begins just before the session writes its close line, so the gap between the
    # two lines can be some milliseconds under 10 s.
    check "not sooner" log_gap_between 9900 12000 "Connection closed .*streamid=demo/key" \
        "Reader closed .*streamid=demo/key" "$WORK/g.log"
    check "the relay is still running" kill -0 "$GPID"
}
log_gap_between() { # log_gap_between <min ms> <max ms> <first pattern> <second pattern> <log>
    local gap=$(($(log_time_ms "$4" "$5") - $(log_time_ms "$3" "$5")))
    echo "gap=${gap}ms" >&2
    ((gap >= $1 && gap <= $2))
}
scenario_serve() { ports 46; serve_basics plain; }
scenario_bonded_serve() { ports 47; serve_basics bonded; }

# Real programs on both ends: what the numbered stream cannot show is that a player's or an
# encoder's libsrt settings get along with the relay's.
scenario_serve_ffmpeg() {
    ports 48
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    ffmpeg -nostdin -hide_banner -loglevel error -i "srt://127.0.0.1:$OUT?mode=caller&transtype=live&streamid=demo/key" \
        -t 4 -c copy -f mpegts "$WORK/read.ts" >>"$WORK/sink.log" 2>&1 &
    local reader=$!
    PIDS+=("$reader")
    check "an ffmpeg reader waits for the publisher" wait_for 5 log_has "Reader joined .*publisher=no" "$WORK/g.log"
    PUB_RATE=4M start_pub demo/key
    check "it records 4 s of the stream" exited_within "$reader" 20
    check "the recording decodes without an error" bash -c \
        "out=\$(ffmpeg -nostdin -v error -i '$WORK/read.ts' -f null - 2>&1); echo \"\$out\" >&2; [ -s '$WORK/read.ts' ] && [ -z \"\$out\" ]"
    check "its end is logged" wait_for 5 log_has "Reader closed .*reason=disconnected .*streamid=demo/key" "$WORK/g.log"
    check "the publisher is unaffected" active demo/key
}

scenario_serve_waiting() {
    ports 49
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_readers nameless ""
    check "a reader without a streamid is refused" log_has \
        "Reader refused peer=127.0.0.1:[0-9]* reason=no_streamid streamid=(empty)\$" "$WORK/g.log"
    check "and disconnected" wait_for 8 readers_are nameless '.state == "closed" and .messages == 0'
    start_numbered plain "" 100
    check "a publisher without a streamid is refused" wait_for 5 log_has \
        "Publisher refused peer=127.0.0.1:[0-9]* reason=no_streamid\$" "$WORK/g.log"
    check "and disconnected" exited_within "$PUB_PID" 8
    check "and has no stream" stream_count_is 0
    local joined_at=$SECONDS
    start_readers alone demo/none
    start_readers patient demo/late
    start_readers leaver demo/leaver
    check "waiting readers are listed with their streams" status_has \
        '[.waitingReaders[].streamId] | sort == ["demo/late", "demo/leaver", "demo/none"]'
    check "and make no stream" status_has '.activeStreamIds == [] and .streamStates == []'
    check "with nothing sent" status_has '.waitingReaders | all(.bytesSent == 0 and .packetsDropped == 0 and .port > 0)'
    kill "$READER_PID"
    check "a reader that leaves while it waits is noticed" wait_for 7 log_has \
        "Reader closed .*reason=disconnected .*streamid=demo/leaver" "$WORK/g.log"
    check "and is no longer listed" status_has '.waitingReaders | all(.streamId != "demo/leaver")'
    while ((SECONDS - joined_at < 6)); do sleep 0.2; done
    check "both readers still wait" bash -c "[ \$(jq -s 'add | map(select(.state == \"open\")) | length' '$WORK/alone.json' '$WORK/patient.json') -eq 2 ]"
    start_numbered plain demo/late 2500
    check "the reader without a publisher is closed after 10 s" wait_for 8 \
        readers_are alone '.state == "closed" and .closed_ms >= 9900 and .closed_ms < 12000'
    check "and the log says why" log_has "Reader closed .*reason=no_publisher .*streamid=demo/none" "$WORK/g.log"
    check "the publisher that came in time finishes" exited_within "$PUB_PID" 20
    sleep 0.5
    check "its reader got all of it, for longer than 10 s after connecting" \
        readers_are patient "$WHOLE and .state == \"open\" and .messages == 2500 and .first == 0"
}

serve_reconnect() { # serve_reconnect <plain|bonded>
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_readers steady demo/key --count 4
    start_numbered "$1" demo/key 800
    check "the first publisher finishes" exited_within "$PUB_PID" 20
    check "its session ends" wait_for 8 log_has "Connection closed .*streamid=demo/key" "$WORK/g.log"
    sleep 3
    start_readers between demo/key --count 2
    start_numbered "$1" demo/key 800
    check "the second publisher finishes" exited_within "$PUB_PID" 20
    sleep 0.5
    check "the readers stayed and got both runs whole" readers_are steady \
        "$WHOLE and .state == \"open\" and .publishers == 2 and .late_starts == 0 and .messages == 1600"
    check "readers that came between the two got the second one whole" readers_are between \
        "$WHOLE and .state == \"open\" and .publishers == 1 and .late_starts == 0 and .messages == 800"
    check "no reader was closed" log_lacks "Reader closed" "$WORK/g.log"
}
scenario_serve_reconnect() { ports 50; serve_reconnect plain; }
scenario_bonded_serve_reconnect() { ports 51; serve_reconnect bonded; }

serve_takeover() { # serve_takeover <plain|bonded>
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_readers steady demo/key --count 4
    start_numbered "$1" demo/key 300 --hold 300
    check "the first publisher's stream reaches its end" wait_for 10 readers_are steady '.last == 299'
    sleep 1
    # The newcomer waits until the holder has been silent for 5 s, and sends all the while.
    start_numbered "$1" demo/key 2500
    check "the newcomer is accepted and waits" wait_for 5 log_count_is 2 "Accepted $1 SRT source" "$WORK/g.log"
    start_readers during demo/key --count 2
    check "each reader is listed once while the publisher is changing" status_has "$ALL_READERS | length == 6"
    check "the takeover is logged" wait_for 8 log_has "Duplicate publisher takeover for stale streamid=demo/key" "$WORK/g.log"
    check "and once right after" status_has "$ALL_READERS | length == 6"
    start_readers just_after demo/key --count 2
    check "the newcomer finishes" exited_within "$PUB_PID" 20
    sleep 0.5
    # A reader fed by both sessions would see the publishers alternate.
    check "the readers stayed and got both publishers, one after the other" readers_are steady \
        "$WHOLE and .state == \"open\" and .publishers == 2 and .late_starts == 0 and .messages == 2800"
    check "readers that came while the publisher was changing got the new one whole" readers_are during \
        "$WHOLE and .state == \"open\" and .publishers == 1 and .late_starts == 0 and .messages == 2500"
    check "and so did those that came right after, from when they joined" readers_are just_after \
        "$WHOLE and .state == \"open\" and .publishers == 1 and .last == 2499"
    check "no reader was closed" log_lacks "Reader closed" "$WORK/g.log"
}
# An encoder that crashes and is back at once finds its own old session, which goes stale or is
# dropped by libsrt 5 s after its last packet: within the newcomer's wait, but only just.
crash_reconnect() { # crash_reconnect <plain|bonded>
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_readers all demo/key
    NUMBERED_RATE=400 start_numbered "$1" demo/key 100000
    check "the publisher reaches the reader" wait_for 10 readers_are all '.last > 100'
    { kill -KILL "$PUB_PID"; wait "$PUB_PID"; } 2>/dev/null
    NUMBERED_RATE=400 start_numbered "$1" demo/key 500 # about 10 s, which outlasts the wait
    check "it is back, and its whole stream reaches the reader" wait_for 20 readers_are all '.publishers == 2 and .last == 499'
    check "it was not rejected" log_lacks "Duplicate publisher rejected" "$WORK/g.log"
}
scenario_crash_reconnect() { ports 88; crash_reconnect plain; }
scenario_bonded_crash_reconnect() { ports 89; crash_reconnect bonded; }

scenario_serve_takeover() { ports 52; serve_takeover plain; }
scenario_bonded_serve_takeover() { ports 53; serve_takeover bonded; }

# An encoder that stops for a moment. libsrt 1.5.6 can miss that a group's last packets are
# due, and nothing wakes it while no new ones come (INPUT_RECV_TIMEOUT_MS in src/input.h). It
# misses about one pause in thirty, hence many streams and many pauses.
serve_pauses() { # serve_pauses <plain|bonded>
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    local i pubs=()
    for i in {1..16}; do start_readers "r$i" "demo/$i"; done
    for i in {1..16}; do
        start_numbered "$1" "demo/$i" 1500 --burst 100 --pause 1.3
        pubs+=("$PUB_PID")
    done
    check "the publishers finish" wait_for 50 bash -c "! kill -0 ${pubs[*]} 2>/dev/null"
    sleep 0.5
    jq -s add "$WORK"/r{1..16}.json >"$WORK/all.json"
    check "every reader got every message, up to the last" \
        readers_are all "$WHOLE and .messages == 1500 and .last == 1499"
    # The two latencies are about 0.4 s; a missed wakeup used to add a second.
    check "and none was held up" readers_are all '.max_delay_ms < 1000'
}
scenario_serve_pauses() { ports 63; serve_pauses plain; }
scenario_bonded_serve_pauses() { ports 64; serve_pauses bonded; }

# Three ways to stop reading. A process that is stopped answers nothing, and libsrt drops its
# connection after 5 s. One that runs but does not read keeps its connection: its own buffer
# fills, then the relay's, which libsrt keeps at about a second by dropping; or, if the reader
# turned that off, which fills to 8192 packets and then takes no more.
serve_frozen() { # serve_frozen <plain|bonded>
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_readers healthy demo/key --count 5
    start_readers stopped demo/key
    local stopped="$READER_PID"
    start_readers deaf demo/key --count 2 --freeze 1 --freeze-after 2 --rcvbuf 200000
    start_readers hoarder demo/key --freeze 1 --rcvbuf 200000 --tlpktdrop 0
    # 8192 packets in about 6 s
    NUMBERED_RATE=8000 start_numbered "$1" demo/key 30000
    sleep 2
    kill -STOP "$stopped"
    check "drops of a reader that does not read are counted" wait_for 8 listed deaf 'map(.packetsDropped) | add > 0'
    check "and go on growing" grows deaf packetsDropped
    check "as do the bytes of the healthy ones" grows healthy bytesSent
    check "what libsrt cannot send to a reader that lets nothing be dropped is not counted" \
        stands_still hoarder bytesSent
    check "and the healthy readers have no drops" listed healthy 'length == 5 and all(.packetsDropped == 0)'
    check "the stopped reader is dropped by libsrt" wait_for 12 log_has \
        "Reader closed .*reason=disconnected .*streamid=demo/key" "$WORK/g.log"
    check "the reader that does not read is closed as too slow" wait_for 15 log_has \
        "Reader closed .*reason=too_slow .*packets_dropped=[1-9][0-9]* streamid=demo/key" "$WORK/g.log"
    check "and so is the one that lets nothing be dropped" wait_for 15 log_count_is 2 "reason=too_slow" "$WORK/g.log"
    check "neither before 10 s" bash -c \
        "! grep 'reason=too_slow' '$WORK/g.log' | grep -qE 'duration_ms=[0-9]{1,4} '"
    check "both were told" wait_for 3 bash -c \
        "[ \$(jq -s 'add | map(select(.frozen and .state == \"closed\")) | length' '$WORK/deaf.json' '$WORK/hoarder.json') -eq 2 ]"
    check "the publisher finishes" exited_within "$PUB_PID" 40
    sleep 0.5
    check "the other readers lost nothing" readers_are healthy "$WHOLE and .messages == 30000 and .last == 29999"
    check "and their bytesSent is the payload, no more" wait_for 4 listed healthy \
        "length == 5 and all(.bytesSent == $(numbered_bytes 30000))"
    check "and never waited" readers_are healthy '.max_pause_ms < 500'
    check "a healthy reader in the frozen one's process neither" bash -c \
        "jq -e '.[1] | .missing == 0 and .messages == 30000' '$WORK/deaf.json'"
    check "the relay read the publisher without delay" log_has \
        "Connection closed .*reason=input_disconnected .*packets_received=30000\$" "$WORK/g.log"
    kill -CONT "$stopped"
}
scenario_serve_frozen() { ports 54; serve_frozen plain; }
scenario_bonded_serve_frozen() { ports 55; serve_frozen bonded; }

# Takes the status a little at a time, as a busy poller would, and counts a stream's readers.
SLOW_POLLER='
import json, socket, sys, time
port, streamid, count = int(sys.argv[1]), sys.argv[2], int(sys.argv[3])
start = time.monotonic()
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
s.settimeout(2)
s.connect(("127.0.0.1", port))
s.sendall(b"GET /status HTTP/1.1\r\n\r\n")
body = b""
while chunk := s.recv(2048):
    body += chunk
    time.sleep(0.02)
took = time.monotonic() - start
status = json.loads(body.split(b"\r\n\r\n", 1)[1])
readers = [r for e in status["streamStates"] if e["streamId"] == streamid for r in e["readers"]]
print(f"{len(body)} bytes, {len(readers)} readers, {took:.2f} s", file=sys.stderr)
sys.exit(0 if len(readers) == count and took < 2 else 1)
'

scenario_serve_limit() {
    ports 56
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    local threads_before; threads_before="$(threads "$GPID")"
    # 10 messages a second: with 512 readers more would starve the
    # scenarios beside it. The limit is what is tested, not throughput.
    NUMBERED_RATE=60 start_numbered plain demo/key 0
    check "a stream is live" wait_for 5 active demo/key
    start_readers crowd demo/key --count 520 --rcvbuf 200000
    readers_open() { [[ "$(jq '[.[] | select(.state == "open")] | length' "$WORK/crowd.json")" == "$1" ]]; }
    # A refusal that crosses the caller's own handshake is lost, and the caller then notices by
    # libsrt's 5 s idle timeout.
    check "512 readers are served" wait_for 8 readers_open 512
    check "a slow poller gets all of them within 2 s" python3 -I -c "$SLOW_POLLER" "$STATUS" demo/key 512
    check "the next 8 are refused, with a line each" log_count_is 8 \
        "Reader refused peer=127.0.0.1:[0-9]* reason=limit streamid=demo/key\$" "$WORK/g.log"
    check "a flood of join lines is cut and counted" wait_for 15 log_has \
        "Reader joined: [0-9]* more suppressed in the last 10 s (rate limit)" "$WORK/g.log"
    start_numbered plain demo/more 200
    check "publishers can still connect" wait_for 5 active demo/more
    check "every reader is still served in full" readers_are crowd "$WHOLE and (.state == \"closed\" or .messages > 20)"
    check "readers add no thread of their own (before $threads_before, now $(threads "$GPID"))" \
        test "$(threads "$GPID")" -le $((threads_before + 6))
    # A slot is free again once its reader has gone.
    kill "$READER_PID"
    wait_for 10 exited_within "$READER_PID" 1
    sleep 1.5
    start_readers after demo/key --count 3
    check "readers are taken again when others have left" wait_for 5 readers_are after "$WHOLE and .messages > 10"
}

scenario_serve_loopback() {
    ports 57
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    check "the reader port is bound to 127.0.0.1 and nothing else" bash -c \
        "[ \"\$(ss -Hlun 'sport = :$OUT' | awk '{print \$4}')\" = '127.0.0.1:$OUT' ]"
    local address
    for address in 127.0.0.2 $(ip -4 -o addr show scope global | awk '{sub("/.*", "", $4); print $4; exit}'); do
        start_readers "from-$address" demo/key --host "$address"
        check "a reader cannot connect to $address" readers_are "from-$address" '.state == "failed"'
    done
    start_readers encrypted demo/key --passphrase "$PASSPHRASE"
    check "a reader with a passphrase is refused" readers_are encrypted '.state == "failed"'
    check "and logged" log_has_rejection 'reason=encryption' 'streamid=demo/key' "$WORK/g.log"
    start_readers group demo/key --group 1
    check "a group is refused" readers_are group '.state == "failed"'
    check "and logged" log_has_rejection 'reason=group' 'streamid=demo/key' "$WORK/g.log"
    check "none of them became a reader" log_lacks "Reader joined" "$WORK/g.log"
    start_readers local demo/key
    check "a plain local reader is taken" log_has "Reader joined" "$WORK/g.log"
}

# libsrt takes a streamid of at most 512 bytes, and a reader of that stream must get it.
serve_long_streamid() { # serve_long_streamid <plain|bonded>
    local long_id
    long_id="$(printf 'x%.0s' $(seq 1 512))"
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_readers long "$long_id"
    check "a reader with a 512-byte streamid is taken" log_has "Reader joined .*streamid=$long_id\$" "$WORK/g.log"
    start_numbered "$1" "$long_id" 100
    check "its publisher finishes" exited_within "$PUB_PID" 20
    check "and it got all of it" wait_for 5 readers_are long "$WHOLE and .state == \"open\" and .messages == 100"
}

scenario_serve_long_streamid() { ports 67; serve_long_streamid plain; }
scenario_bonded_serve_long_streamid() { ports 68; serve_long_streamid bonded; }

# A publisher that never held the stream feeds nobody.
scenario_serve_duplicate() {
    ports 58
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_readers steady demo/key --count 3
    start_numbered plain demo/key 3500
    local holder="$PUB_PID"
    check "a stream is live" wait_for 5 active demo/key
    start_numbered bonded demo/key 3500
    start_readers during demo/key --count 2
    check "the duplicate is rejected" wait_for 9 log_has "Duplicate publisher rejected for active streamid=demo/key" "$WORK/g.log"
    check "the holder finishes" exited_within "$holder" 30
    sleep 0.5
    check "the readers got the holder's stream only" readers_are steady "$WHOLE and .publishers == 1 and .messages == 3500"
    check "also those that came while the duplicate waited" readers_are during "$WHOLE and .publishers == 1 and .last == 3499"
}

scenario_serve_hook() {
    ports 59
    write_serve_config "$WORK/c.json" ",\"publish_hook\":\"http://127.0.0.1:$HOOK/ask\""
    start_hook 403
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_readers waiting demo/key --count 2
    check "the hook is not asked about readers" log_lacks demo/key "$WORK/hook.log"
    start_numbered plain demo/key 400
    check "the hook refuses the publisher" wait_for 5 log_has "Publisher refused .*status=403 streamid=demo/key" "$WORK/g.log"
    check "which is disconnected" exited_within "$PUB_PID" 8
    check "the waiting readers got nothing" readers_are waiting '.messages == 0 and .state == "open"'
    hook_answers 200
    start_numbered plain demo/key 400
    check "a publisher the hook allows finishes" exited_within "$PUB_PID" 15
    sleep 0.5
    check "and is served to them" readers_are waiting "$WHOLE and .publishers == 1 and .messages == 400"
}

serve_shutdown() { # serve_shutdown <plain|bonded>
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_readers attached demo/key --count 20
    start_readers frozen demo/key --freeze 1 --rcvbuf 200000
    start_readers waiting demo/none --count 20
    start_numbered "$1" demo/key 0
    check "readers are being served" wait_for 8 readers_are attached '.messages > 200'
    kill -TERM "$GPID"
    check "SIGTERM with readers attached and waiting exits within 6 s" exited_within "$GPID" 6
    local rc=0
    wait "$GPID" 2>/dev/null || rc=$?
    check "and exits with status 0" test "$rc" -eq 0
    check "every reader is closed and logged" log_count_is 41 "Reader closed .*reason=shutdown" "$WORK/g.log"
    check "the attached ones were told" wait_for 3 readers_are attached '.state == "closed"'
    check "and the waiting ones" wait_for 3 readers_are waiting '.state == "closed"'
}
scenario_serve_shutdown() { ports 60; serve_shutdown plain; }
scenario_bonded_serve_shutdown() { ports 61; serve_shutdown bonded; }

scenario_serve_churn() {
    ports 62
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    start_readers steady demo/key --count 3
    start_numbered plain demo/key 6000
    check "a stream is live" wait_for 5 active demo/key
    local fds_before threads_before cycle
    fds_before="$(open_fds "$GPID")"; threads_before="$(threads "$GPID")"
    # Half leave politely, half vanish.
    for cycle in $(seq 1 10); do
        start_readers "churn$cycle" demo/key --count 9
        sleep 0.3
        kill -$((cycle % 2 ? 15 : 9)) "$READER_PID"
    done
    check "the publisher finishes" exited_within "$PUB_PID" 40
    sleep 0.5
    check "readers that stayed lost nothing" readers_are steady "$WHOLE and .messages == 6000"
    check "all that left were closed" wait_for 8 log_count_is 90 "Reader closed .*reason=disconnected" "$WORK/g.log"
    check "and are gone from the status" status_has "$ALL_READERS | length == 3"
    check "open file descriptors did not grow (before $fds_before, after $(open_fds "$GPID"))" \
        test "$(open_fds "$GPID")" -le "$fds_before"
    check "threads did not grow (before $threads_before, after $(threads "$GPID"))" \
        test "$(threads "$GPID")" -le "$threads_before"
}

# The load test, run by scripts/test-load.sh and not by default. 99 healthy readers and a frozen
# one on a 10 Mbit/s stream for LOAD_SECONDS, while its publisher is replaced about once a
# minute (it leaves, it vanishes, it falls silent and is taken over) and 10 more readers come and
# go all the time. A frozen reader is closed as too slow, so another one takes its place.
#
# A new publisher comes 4 s after the old one stopped, so what it sends while it waits for the
# stream is about a second. More of that is a burst that 100 readers cannot all be sent within
# libsrt's drop limit (docs/3-operations/1-reliability.md#how-many-readers), and then losses
# would have to be excused here. As it is, no message may be missing at all.

frozen_readers() { # frozen_readers <name>: runs until killed
    while :; do
        rm -f "$WORK/$1.json"
        LD_LIBRARY_PATH="$LIB_DIR" "$READER_CLIENT" --port "$OUT" --streamid demo/key \
            --report "$WORK/$1.json" --freeze 1 >>"$WORK/reader.log" 2>&1 &
        trap "kill -KILL $!; exit" TERM
        until jq -e '.[0].state != "open"' "$WORK/$1.json" >/dev/null 2>&1; do sleep 0.5; done
        kill -KILL "$!"
        wait "$!"
    done 2>/dev/null
}
# One line a second: time in us, CPU ticks used, resident kB, threads.
sample_process() { # sample_process <pid> <file>
    local stat rss at
    while read -ra stat <"/proc/$1/stat"; do
        at="$EPOCHREALTIME"
        rss="$(awk '/^VmRSS/ {print $2}' "/proc/$1/status")"
        echo "${at/[.,]/} $((stat[13] + stat[14])) $rss ${stat[19]}"
        sleep 1
    done >"$2" 2>/dev/null
}
usage_summary() { # usage_summary <samples>: CPU in % of one core
    awk -v hz="$(getconf CLK_TCK)" '
        NR == 1 { t0 = $1; c0 = $2 }
        NR > 1 { cpu = ($2 - c) / hz / ($1 - t) * 1e8; if (cpu > peak) peak = cpu }
        { t = $1; c = $2; if ($3 > rss) rss = $3; if ($4 > threads) threads = $4 }
        END { printf "%d s, CPU %.0f %% of a core on average and %.0f %% in the busiest second, at most %.0f MB and %d threads\n",
              (t - t0) / 1e6, (c - c0) / hz / (t - t0) * 1e8, peak, rss / 1024, threads }' "$1"
}
readers_listed() { status_has "$ALL_READERS | length == $1"; } # readers_listed <n>
packets_received() { # over all sessions of demo/key that have ended
    sed -n 's/.*Connection closed .*streamid=demo\/key .*packets_received=\([0-9]*\)$/\1/p' "$WORK/g.log" |
        awk '{ n += $1 } END { print n + 0 }'
}
largest() { # largest <"kB threads">...: the largest of each
    printf '%s\n' "$@" | awk '{ if ($1 > a) a = $1; if ($2 > b) b = $2 } END { print a, b }'
}
sessions_ended() { log_count_is "$1" "Connection closed .*streamid=demo/key" "$WORK/g.log"; }

serve_load() { # serve_load <plain|bonded>
    local kind="$1" seconds="${LOAD_SECONDS:-600}" run_seconds="${LOAD_RUN_SECONDS:-60}"
    # Messages of 1316 bytes, as encoders send: what a reader costs is per packet.
    local NUMBERED_RATE=10000 per_run=$((run_seconds * 950))
    write_serve_config "$WORK/c.json"
    start_goryu "$WORK/c.json" "$WORK/g.log"
    sample_process "$GPID" "$WORK/usage.log" &
    PIDS+=("$!")
    start_readers healthy demo/key --count 99
    frozen_readers frozen &
    local frozen="$!"
    PIDS+=("$frozen")

    local start=$SECONDS runs=0 churned=0 old="" how=leaves run_start cycle rss threads
    local marks=()
    # Ends with a publisher that leaves, so the last message is known to have arrived.
    while ((SECONDS - start < seconds || runs < 7)) || [[ "$how" != vanishes ]]; do
        run_start=$SECONDS
        case "$how" in # how this publisher will end
        leaves) start_numbered "$kind" demo/key "$per_run" --full 1 ;;
        vanishes) start_numbered "$kind" demo/key 0 --full 1 ;;
        silent) start_numbered "$kind" demo/key "$per_run" --full 1 --hold 60 ;;
        esac
        runs=$((runs + 1))
        # Half leave politely, half vanish. The last ones are gone well before the run ends.
        cycle=0
        while ((SECONDS - run_start < run_seconds - 15)); do
            start_readers churn demo/key --count 10
            sleep 2
            readers_are churn '.messages > 0' &>/dev/null && churned=$((churned + 10))
            kill -$((cycle++ % 2 ? 9 : 15)) "$READER_PID"
            { wait "$READER_PID"; } 2>/dev/null
        done
        [[ -z "$old" ]] || { kill -KILL "$old"; wait "$old"; } 2>/dev/null
        old=""
        # The same state in every run: a live stream, 99 healthy readers, a frozen one.
        check "run $runs, publisher $how: only the 100 readers are left" wait_for 10 readers_listed 100
        rss="$(awk '/^VmRSS/ {print $2}' "/proc/$GPID/status")"; threads="$(threads "$GPID")"
        marks+=("$rss $threads")
        echo "  after $((SECONDS - start)) s and $churned readers that came and went: $((rss / 1024)) MB, $threads threads"
        case "$how" in
        leaves)
            check "its last message is sent" exited_within "$PUB_PID" "$run_seconds"
            how=vanishes ;;
        vanishes)
            while ((SECONDS - run_start < run_seconds)); do sleep 0.2; done
            { kill -KILL "$PUB_PID"; wait "$PUB_PID"; } 2>/dev/null
            sleep 4 # an encoder that restarts; libsrt has not given up on the old one yet
            how=silent ;;
        silent)
            check "its last message arrives" wait_for "$run_seconds" readers_are healthy ".last == $((per_run - 1))"
            old="$PUB_PID"
            sleep 4 # the next one waits the rest of the 5 s after which this one is stale
            how=leaves ;;
        esac
    done
    kill "$frozen"
    check "every publisher's session has ended" wait_for 10 sessions_ended "$runs"
    sleep 1 # the readers' latency, and the report's interval

    local received; received="$(packets_received)"
    check "each of the 99 healthy readers got all $received messages the relay received, from $runs publishers" \
        readers_are healthy "$WHOLE and .state == \"open\" and .late_starts == 0 and .publishers == $runs and .messages == $received"
    check "there was a takeover" log_has "Duplicate publisher takeover for stale streamid=demo/key" "$WORK/g.log"
    check "readers came and went" test "$churned" -gt 0
    check "no session or reader was refused, and none failed" log_lacks "refused\|rejected\|_failed\|_error" "$WORK/g.log"
    check "frozen readers were closed as too slow" log_has "Reader closed .*reason=too_slow" "$WORK/g.log"
    # A publisher that takes over has sent for about a second before it is served, and the
    # readers' send buffers keep the size that takes. So the first takeover raises the memory for
    # good, by design, and it is in the first half; a leak would go on in the second.
    local half=$(((runs + 1) / 2)) first last
    first=($(largest "${marks[@]:0:half}")); last=($(largest "${marks[@]:half}"))
    check "threads did not grow (${first[1]} in the first half, ${last[1]} in the second)" \
        test "${last[1]}" -le "${first[1]}"
    check "memory did not grow ($((first / 1024)) MB in the first half, $((last / 1024)) MB in the second)" \
        test "$last" -le $((first + first / 10))

    echo "  relay: $(usage_summary "$WORK/usage.log")"
    echo "  healthy readers: longest time from sending to reading $(jq 'map(.max_delay_ms) | max' "$WORK/healthy.json") ms"
    echo "  frozen readers closed as too slow, by age: $(sed -n 's/.*Reader closed .*reason=too_slow duration_ms=\([0-9]*\)[0-9]\{3\} .*/\1/p' "$WORK/g.log" | sort -n | uniq -c | awk '{printf "%s%d at %d s", (NR > 1 ? ", " : ""), $1, $2}')"
}
scenario_serve_load() { ports 65; serve_load plain; }
scenario_bonded_serve_load() { ports 66; serve_load bonded; }

# --- bad links --------------------------------------------------------------

# Bonded input over links that lose, delay and reorder packets, or go dead. Each of these
# scenarios runs alone in a container that has only a loopback interface of its own, where
# `tc netem` impairs a link in both directions (the publisher's data; the relay's ACKs and
# NAKs) without touching this machine's network. A link is a range of source addresses of the
# publisher. The readers and the downstream use 127.0.0.1, which nothing impairs. Every
# scenario checks netem's own counters, or a control that has to fail, for proof that the
# impairment happened. The numbered stream has about 330 messages a second.
RELAY_IP=10.0.0.10
LINK1=10.0.1.20
LINK2=10.0.2.20

# Netem band 1:<2n> carries link n to the relay and 1:<2n+1> back; 1:1 is everything else.
links_up() {
    local ip n
    for ip in "$RELAY_IP" "$LINK1" 10.0.2.{20..23}; do ip addr add "$ip/32" dev lo || return 1; done
    tc qdisc add dev lo root handle 1: prio bands 5 priomap 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 || return 1
    for n in 1 2; do
        tc qdisc add dev lo parent "1:$((2 * n))" netem limit 10000 || return 1
        tc qdisc add dev lo parent "1:$((2 * n + 1))" netem limit 10000 || return 1
        tc filter add dev lo parent 1: protocol ip u32 match ip src "10.0.$n.0/24" flowid "1:$((2 * n))" || return 1
        tc filter add dev lo parent 1: protocol ip u32 match ip dst "10.0.$n.0/24" flowid "1:$((2 * n + 1))" || return 1
    done
}
link() { # link <1|2> <netem options...>: the link's impairment from now on, in both directions
    local n="$1" band; shift
    for band in $((2 * n)) $((2 * n + 1)); do
        tc qdisc change dev lo parent "1:$band" netem limit 10000 "$@" || return 1
    done
}
# link_packets <1|2>: how many netem has let through, both ways
link_packets() {
    tc -s -j qdisc show dev lo | jq --argjson n "$1" \
        '[.[] | select(.parent == "1:\(2 * $n)" or .parent == "1:\(2 * $n + 1)") | .packets] | add'
}
# lost_percent <1|2> <up|down>: what netem dropped of all it was given
lost_percent() {
    local band=$((2 * $1)); [[ "$2" == up ]] || band=$((band + 1))
    tc -s -j qdisc show dev lo | jq -e --arg p "1:$band" \
        '.[] | select(.parent == $p) | .drops * 100 / (.packets + .drops)'
}
lost_between() { # lost_between <min %> <max %> <1|2>: in each direction
    local dir percent
    for dir in up down; do
        percent="$(lost_percent "$3" "$dir")" || return 1
        echo "link $3 $dir: netem dropped $percent %" | tee -a "$WORK/links.log" >&2
        jq -en "$percent >= $1 and $percent <= $2" || return 1
    done
}

# links_relay: the links, both with a round trip of 40 ms, and a relay in serve mode that
# listens on them.
links_relay() {
    check "the container's links can be impaired" links_up
    ((FAIL == 0)) || return 1
    check "both links delay" both_links delay 20ms
    INPUT_HOST="$RELAY_IP" write_serve_config "$WORK/c.json"
    check "the relay starts" start_goryu "$WORK/c.json" "$WORK/g.log"
}
both_links() { link 1 "$@" && link 2 "$@"; }
# start_linked <streamid> <messages> [bonded_caller options...]: a bond with a leg on each link
start_linked() {
    local sid="$1" messages="$2"; shift 2
    start_numbered bonded "$sid" "$messages" --host "$RELAY_IP" --locals "$LINK1,$LINK2" "$@"
}
leg_sum() { stream_jq "$1" "[.input.legs[] | select(.ip | startswith(\"$2\")) | $3] | add"; } # leg_sum <streamid> <ip> <jq>
leg_ge() { (("$(leg_sum "$1" "$2" "$3")" >= $4)); } # leg_ge <streamid> <ip> <jq> <number>
published() { exited_within "$PUB_PID" "$1" && log_has "sent [0-9]* message(s)" "$WORK/bonded.log"; }
one_session() { # one_session <streamid>: the relay accepted it once
    log_count_is 1 "Accepted .*streamid=$1\$" "$WORK/g.log"
}

# One bad leg. The control is a plain publisher on the bad link.
scenario_bonded_link_loss_one() {
    ports 78
    links_relay || return
    start_readers bond demo/bond
    start_readers plain demo/plain
    start_numbered plain demo/plain 5000 --host "$RELAY_IP" --locals "$LINK2"
    start_linked demo/bond 5000
    check "the bond has both legs" wait_for 5 leg_count_is demo/bond 2
    check "link 2 loses 60 %" link 2 delay 20ms loss 60%
    sleep 8
    check "the lossy leg stays up and reports its loss" leg_ge demo/bond "$LINK2" .recvLossTotal 500
    check "the good leg reports none" field_is demo/bond ".input.legs[] | select(.ip == \"$LINK1\") | .recvLossTotal" 0
    check "the publisher sends all 5000 messages" published 20
    sleep 1 # the latencies, and the report's interval
    check "link 2 lost over a third of its packets" lost_between 35 65 2
    check "link 1 lost none" lost_between 0 0 1
    check "the bond's reader got every message once and in order" readers_are bond "$WHOLE and .messages == 5000"
    check "a plain publisher on link 2 loses messages" readers_are plain ".missing > 50"
}

# Both legs lose 15 %, each on its own, for at least 8 s: about 60 messages are lost on both,
# so the bond is whole only if retransmission brings them back within the latency. The loss ends
# before the stream does, because libsrt cannot recover the last packet: the receiver misses a
# packet only when a later one arrives.
scenario_bonded_link_loss_both() {
    ports 79
    links_relay || return
    start_readers bond demo/bond
    start_linked demo/bond 5000 --latency 500
    check "the bond has both legs" wait_for 5 leg_count_is demo/bond 2
    check "both links lose 15 %" both_links delay 20ms loss 15%
    sleep 8
    check "leg 1 reports loss" leg_ge demo/bond "$LINK1" .recvLossTotal 100
    check "leg 2 reports loss" leg_ge demo/bond "$LINK2" .recvLossTotal 100
    check "leg 1 got retransmissions" leg_ge demo/bond "$LINK1" .retransTotal 100
    check "leg 2 got retransmissions" leg_ge demo/bond "$LINK2" .retransTotal 100
    check "link 1 lost packets both ways" lost_between 8 20 1
    check "link 2 lost packets both ways" lost_between 8 20 2
    check "the loss ends while the publisher still sends" kill -0 "$PUB_PID"
    check "both links stop losing" both_links delay 20ms
    check "the publisher sends all 5000 messages" published 20
    sleep 1
    check "the reader got every message once and in order" readers_are bond "$WHOLE and .messages == 5000"
}

# Link 2 goes dead without a word, so libsrt has to notice, and comes back. The relay is in
# forward mode; its downstream is a second relay in serve mode, whose reader checks the stream.
scenario_bonded_link_dead() {
    ports 80
    check "the container's links can be impaired" links_up
    ((FAIL == 0)) || return
    check "both links delay" both_links delay 20ms
    local relay_status="$STATUS" relay_in="$IN" relay_out="$OUT"
    IN="$relay_out" OUT=$((HOOK + 1)) STATUS=$((HOOK + 2)) # the downstream's
    INPUT_HOST=127.0.0.1 write_serve_config "$WORK/down.json"
    check "the downstream starts" start_goryu "$WORK/down.json" "$WORK/sink.log"
    start_readers bond demo/dead
    IN="$relay_in" OUT="$relay_out" STATUS="$relay_status"
    write_config "$WORK/c.json" ""
    sed -i "s/\"input_host\":\"127.0.0.1\"/\"input_host\":\"$RELAY_IP\"/" "$WORK/c.json"
    check "the relay starts" start_goryu "$WORK/c.json" "$WORK/g.log"
    start_linked demo/dead 10000 --reconnect 1
    check "the bond has both legs and an output" wait_for 5 both_legs_and_output demo/dead
    sleep 1
    local logged; logged="$(wc -l <"$WORK/g.log")"

    check "link 2 goes dead" link 2 loss 100%
    sleep 2 # what was under way has arrived
    local through; through="$(link_packets 2)"
    check "nobody closed the leg: it is still listed" leg_count_is demo/dead 2
    check "libsrt gives it up and it leaves the status" wait_for 10 leg_count_is demo/dead 1
    check "the leg on link 1 is the one that stays" field_is demo/dead '.input.legs[0].ip' "$LINK1"
    check "the log says which leg left" wait_for 2 log_has \
        "Bonded leg left streamid=demo/dead leg=10\\.0\\.2\\.20:[0-9]* legs=1" "$WORK/g.log"
    check "bytes are forwarded with the link down" forwarding demo/dead
    # The second try means that the first has failed.
    check "the publisher tries the dead link again, and again" wait_for 8 log_count_at_least 2 "leg 1 is broken" "$WORK/bonded.log"
    check "netem let nothing through on it since" test "$(link_packets 2)" = "$through"

    check "link 2 comes back" link 2 delay 20ms
    check "the leg rejoins" wait_for 8 leg_count_is demo/dead 2
    check "and carries the stream" wait_for 3 leg_ge demo/dead "$LINK2" .recvPacketsTotal 200
    check "it was logged once as it left and once as it joined, the failed tries not at all" \
        leg_events_since "$logged" "left legs=1 joined legs=2 "
    check "the output is connected and never failed" field_is demo/dead '[.outputConnected, .retryFailures] | tostring' "[true,0]"
    check "the publisher sends all 10000 messages" published 30
    sleep 1
    check "the downstream had one connection" log_count_is 1 "Accepted .*streamid=demo/dead\$" "$WORK/sink.log"
    check "the relay had one session" one_session demo/dead
    check "the reader got every message once and in order" readers_are bond "$WHOLE and .messages == 10000"
}
log_count_at_least() { (("$(grep -c -- "$2" "$3")" >= $1)); } # log_count_at_least <n> <pattern> <log>
leg_events_since() { # leg_events_since <relay log line> <expected>
    local events
    events="$(tail -n "+$(($1 + 1))" "$WORK/g.log" | sed -nE 's/.*Bonded leg (joined|left) .* (legs=[0-9]+)$/\1 \2/p' | tr '\n' ' ')"
    echo "events: $events" >&2
    [[ "$events" == "$2" ]]
}
both_legs_and_output() { leg_count_is "$1" 2 && connected "$1"; }

# Four legs share the link that fails, so one failure makes 13 log lines: 5 joined, 4 left and
# 4 joined again. 12 are allowed in 30 s.
scenario_bonded_link_dead_shared() {
    ports 81
    links_relay || return
    start_readers bond demo/shared
    start_numbered bonded demo/shared 11000 --host "$RELAY_IP" --reconnect 1 \
        --locals "$LINK1,10.0.2.20,10.0.2.21,10.0.2.22,10.0.2.23"
    check "the bond has five legs" wait_for 5 leg_count_is demo/shared 5
    check "link 2 goes dead" link 2 loss 100%
    check "its four legs leave" wait_for 12 leg_count_is demo/shared 1
    check "link 2 comes back" link 2 delay 20ms
    check "they rejoin" wait_for 10 leg_count_is demo/shared 5
    check "the lines over the limit are summarised" wait_for 25 log_has \
        "Bonded leg events suppressed streamid=demo/shared count=[1-9]" "$WORK/g.log"
    check "12 were written" log_count_is 12 "Bonded leg \\(joined\\|left\\) streamid=demo/shared" "$WORK/g.log"
    check "the publisher sends all 11000 messages" published 20
    sleep 1
    check "the relay had one session" one_session demo/shared
    check "the reader stayed and got every message once and in order" readers_are bond \
        "$WHOLE and .messages == 11000 and .state == \"open\""
}

# Every packet is late by 20 to 100 ms, so most overtake another, and the latency is 240 ms.
scenario_bonded_link_jitter() {
    ports 82
    links_relay || return
    start_readers bond demo/bond
    start_linked demo/bond 4000
    check "the bond has both legs" wait_for 5 leg_count_is demo/bond 2
    check "both links jitter" both_links delay 60ms 40ms
    sleep 6
    check "leg 1 reports reordering" leg_ge demo/bond "$LINK1" .reorderDistance 5
    check "leg 2 reports reordering" leg_ge demo/bond "$LINK2" .reorderDistance 5
    check "the publisher sends all 4000 messages" published 20
    sleep 1
    check "the reader got every message once and in order" readers_are bond "$WHOLE and .messages == 4000"
}

# Every packet is late by 50 to 750 ms and the latency is 240 ms, until the links improve.
scenario_bonded_link_late() {
    ports 83
    links_relay || return
    start_readers bond demo/bond
    start_linked demo/bond 6000
    check "the bond has both legs" wait_for 5 leg_count_is demo/bond 2
    sleep 1
    check "nothing is missing before" readers_are bond "$WHOLE and .messages > 100"
    check "both links delay beyond the latency" both_links delay 400ms 350ms
    sleep 5
    check "both links improve" both_links delay 20ms
    sleep 3 # the late packets, the latencies, and the status' sampling
    local missing; missing="$(jq '.[0].missing' "$WORK/bond.json")"
    stream_jq demo/bond .input >"$WORK/input.json"
    check "the publisher sends all 6000 messages" published 20
    sleep 1
    check "messages were lost while the links were bad" test "$missing" -gt 100
    check "the group's recvDropTotal is what the reader misses, $missing" test "$(jq .recvDropTotal "$WORK/input.json")" = "$missing"
    check "each leg reports belated packets" jq -e '.legs | length == 2 and all(.belatedTotal > 100)' "$WORK/input.json"
    check "none after they improved, up to the last one" readers_are bond \
        ".missing == $missing and .last == 5999 and .disordered == 0 and .bad == 0"
    check "the relay had one session" one_session demo/bond
}

# --- run --------------------------------------------------------------------

ALL=(cli bad_config unknown_key output_passphrase forward large_packets bonded_large_packets downstream_down downstream_drops duplicate takeover two_streams passphrase sigterm
    status_idle_client shutdown_silent silent churn bonded bonded_legs bonded_leg_closes bonded_leg_replaced bonded_flap bonded_backup bonded_duplicate bonded_takeover bonded_passphrase bonded_silent bonded_shutdown
    bonded_abrupt_end status_small_stack hook hook_off hook_down hook_takeover hook_shutdown bonded_hook bonded_hook_takeover
    hook_revoked hook_down_reconnect hook_stall hook_reconnect_shutdown bonded_hook_revoked bonded_hook_down_reconnect bonded_hook_stall
    hook_departed bonded_hook_departed hook_shutdown_answered
    status_no_fds status_requests accept_departed bonded_accept_departed accept_fails accept_poll_fails serve_accept_departed serve_accept_fails serve_accept_poll_fails
    serve serve_ffmpeg serve_waiting serve_pauses serve_reconnect serve_takeover crash_reconnect serve_frozen serve_limit serve_loopback serve_long_streamid serve_duplicate serve_hook serve_shutdown serve_churn
    bonded_serve bonded_serve_pauses bonded_serve_reconnect bonded_serve_takeover bonded_crash_reconnect bonded_serve_frozen bonded_serve_shutdown bonded_serve_long_streamid)
# Run by scripts/test-load.sh and scripts/test-links.sh.
APART=(serve_load bonded_serve_load
    bonded_link_loss_one bonded_link_loss_both bonded_link_dead bonded_link_dead_shared bonded_link_jitter bonded_link_late)
SELECTED=("${@:-${ALL[@]}}")
# A scenario left out of ALL never runs, and two on one port number fail only in parallel.
for name in $(compgen -A function scenario_); do
    [[ " ${ALL[*]} ${APART[*]} " == *" ${name#scenario_} "* ]] ||
        { echo "ERROR: ${name#scenario_} is not in ALL or APART" >&2; exit 2; }
done
[[ -z "$(grep -oE 'ports [0-9]+' "$REPO_DIR/scripts/test-e2e.sh" | sort | uniq -d)" ]] ||
    { echo "ERROR: two scenarios have the same port number" >&2; exit 2; }
for name in "${SELECTED[@]}"; do
    declare -F "scenario_$name" >/dev/null || { echo "ERROR: no scenario named $name" >&2; exit 2; }
done
[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || { echo "ERROR: E2E_JOBS must be a positive number" >&2; exit 2; }

# A run against a binary that is not built from src/ says nothing about src/. GORYU_PATH is
# somebody else's build on purpose. Asked once: a scenario running in parallel is this script again.
STALE=""
if [[ -z "${GORYU_PATH:-}" && -z "${E2E_CHILD:-}" &&
    "$(cat "$BIN.sha" 2>/dev/null)" != "$(bash "$REPO_DIR/scripts/source-sha.sh" src scripts/goryu.Dockerfile)" ]]; then
    STALE="WARNING: objs/goryu was not built from the current src/ and scripts/goryu.Dockerfile; run scripts/build-local.sh"
    echo "$STALE" >&2
fi

summary() {
    echo
    echo "passed: $PASS, failed: $FAIL"
    [[ -z "$STALE" ]] || echo "$STALE"
    if ((FAIL > 0)); then
        printf '  - %s\n' "${FAILED[@]}"
        exit 1
    fi
}

keep_logs() { # keep_logs <scenario>
    [[ -n "${E2E_KEEP:-}" ]] || return 0
    mkdir -p "$E2E_KEEP/$1"
    find "$WORK" -maxdepth 1 -type f \( -name '*.log' -o -name '*.json' \) -exec cp -t "$E2E_KEEP/$1" {} +
}

# shutdown_silent has a bonded publisher beside its plain one.
is_bonded() { [[ "$1" == bonded* || "$1" == churn || "$1" == shutdown_silent || "$1" == serve_duplicate ]]; } # is_bonded <scenario>
# A scenario missing from it would run with E2E_SKIP_BONDED=1, so it fails always.
must_be_bonded() { is_bonded "$CURRENT" || { echo "ERROR: $CURRENT starts a bonded publisher; add it to is_bonded" >&2; exit 2; }; }
skipped() { [[ "${E2E_SKIP_BONDED:-0}" == 1 ]] && is_bonded "$1"; }

# Builds the programs in tests/e2e/. All of them for any scenario: they are built once and
# kept, and a list of who needs which went stale without anyone noticing.
build_tools() {
    build_bonded_caller && build_test_tool reader-client && build_test_tool closing-sink &&
        build_test_tool hook-server && build_test_tool accept-faults -shared -fPIC -ldl
}

# add_result <scenario> <exit code> <output>: for a scenario that another run of this script ran.
# Prints its output whole and adds up its counts.
add_result() {
    local name="$1" rc="$2" out="$3" counts
    sed '/^passed: [0-9]*, failed: [0-9]*$/,$d' "$out" | sed '${/^$/d}'
    counts="$(sed -n 's/^passed: \([0-9]*\), failed: \([0-9]*\)$/\1 \2/p' "$out")"
    if [[ -z "$counts" ]] || { ((rc != 0)) && [[ "$counts" == *" 0" ]]; }; then
        FAIL=$((FAIL + 1)); FAILED+=("$name: ended without a result (exit code $rc)")
        echo "  FAIL  $name ended without a result (exit code $rc)"
        return
    fi
    PASS=$((PASS + ${counts% *})); FAIL=$((FAIL + ${counts#* }))
    while IFS= read -r line; do FAILED+=("$line"); done < <(sed -n '/^passed: /,$s/^  - //p' "$out")
}

# --- in a container ---------------------------------------------------------

needs_container() { [[ "$1" == bonded_link_* && -z "${E2E_IN_CONTAINER:-}" ]]; }
build_links_image() { # sets LINKS_IMAGE; the tag says what it was built from
    LINKS_IMAGE="goryu-links:$(bash "$REPO_DIR/scripts/source-sha.sh" scripts/links.Dockerfile | cut -c1-12)"
    docker image inspect "$LINKS_IMAGE" >/dev/null 2>&1 ||
        docker build -q -t "$LINKS_IMAGE" - <"$REPO_DIR/scripts/links.Dockerfile" >/dev/null
}
# NET_ADMIN reaches no further than the container's own network, which has no way out. The
# programs run as this user, so the kept logs are this user's too.
run_in_container() { # run_in_container <scenario>
    local rc=0 path mounts=() caps=+net_admin
    for path in "$REPO_DIR" "$(realpath "$BIN")" "$(realpath "$LIB_DIR")" "$(realpath "$BONDED")"; do
        mounts+=(-v "$path:$path:ro")
    done
    if [[ -n "${E2E_KEEP:-}" ]]; then
        mkdir -p "$E2E_KEEP"
        mounts+=(-v "$(realpath "$E2E_KEEP"):/keep" -e E2E_KEEP=/keep)
    fi
    CONTAINER="goryu-links-$$-$1"
    docker run --rm --init --name "$CONTAINER" --network none --cap-add NET_ADMIN "${mounts[@]}" \
        -e E2E_IN_CONTAINER=1 -e E2E_CHILD=1 -e "GORYU_PATH=$(realpath "$BIN")" \
        -e "GORYU_LIB_DIR=$(realpath "$LIB_DIR")" -e "BONDED_CALLER_PATH=$(realpath "$BONDED")" "$LINKS_IMAGE" \
        setpriv --reuid "$(id -u)" --regid "$(id -g)" --clear-groups --inh-caps "$caps" --ambient-caps "$caps" \
        bash "$REPO_DIR/scripts/test-e2e.sh" "$1" >"$WORK/$1.out" 2>&1 &
    wait "$!" || rc=$? # in the background, so that a signal is handled at once
    CONTAINER=""
    add_result "$1" "$rc" "$WORK/$1.out"
}

# --- in parallel ------------------------------------------------------------

# Waits for one running scenario and adds its result.
reap_one() {
    local pid="" rc=0 name
    wait -n -p pid "${!RUNNING[@]}" || rc=$?
    name="${RUNNING[$pid]}"
    unset "RUNNING[$pid]"
    add_result "$name" "$rc" "$WORK/$name.out"
}

# Each scenario has its own ports (`ports N`), so they can share a machine as long as none
# runs twice. The test tools are built first, or the scenarios would race to write them.
if ((JOBS > 1 && ${#SELECTED[@]} > 1)); then
    [[ -z "$(printf '%s\n' "${SELECTED[@]}" | sort | uniq -d)" ]] ||
        { echo "ERROR: a scenario is named twice; its ports would clash with E2E_JOBS" >&2; exit 2; }
    build_tools || true # a failure is reported by each scenario
    for name in "${SELECTED[@]}"; do
        if needs_container "$name"; then build_links_image; break; fi
    done
    for name in "${SELECTED[@]}"; do
        ((${#RUNNING[@]} >= JOBS)) && reap_one
        E2E_CHILD=1 E2E_JOBS=1 bash "$REPO_DIR/scripts/test-e2e.sh" "$name" >"$WORK/$name.out" 2>&1 &
        RUNNING[$!]="$name"
    done
    while ((${#RUNNING[@]})); do reap_one; done
    summary
    exit 0
fi

# --- one at a time ----------------------------------------------------------

for name in "${SELECTED[@]}"; do
    CURRENT="$name"
    if skipped "$name"; then echo "== $name (skipped)"; continue; fi
    needs_container "$name" || echo "== $name" # the run in the container says it
    WORK="$ROOT/$name"
    rm -rf "$WORK"; mkdir "$WORK" # empty also when a scenario is named twice
    if ! build_tools; then
        FAIL=$((FAIL + 1)); FAILED+=("$name: its test programs could not be built"); echo "  FAIL  the test programs are available"
        continue
    fi
    if needs_container "$name"; then
        if build_links_image; then
            run_in_container "$name"
        else
            FAIL=$((FAIL + 1)); FAILED+=("$name: its image could not be built"); echo "  FAIL  the image of $name could be built"
        fi
        continue
    fi
    for log in g sink pub bonded hook reader; do : >"$WORK/$log.log"; done
    failed_before=$FAIL
    SNAPSHOT_TAKEN=
    "scenario_$name"
    if ((FAIL > failed_before)); then
        # The work dir is removed on exit; E2E_KEEP keeps the whole logs.
        echo "  --- relay log, last 40 lines"
        tail -n 40 "$WORK/g.log" 2>/dev/null | cut -c1-300 | sed 's/^/  | /'
        echo "  --- publisher log, last 20 lines"
        tail -n 20 "$WORK/pub.log" 2>/dev/null | cut -c1-300 | sed 's/^/  | /'
        echo "  --- downstream sink log, last 20 lines"
        tail -n 20 "$WORK/sink.log" 2>/dev/null | cut -c1-300 | sed 's/^/  | /'
        echo "  --- bonded caller log, last 20 lines"
        tail -n 20 "$WORK/bonded.log" 2>/dev/null | cut -c1-300 | sed 's/^/  | /'
        echo "  --- hook server log, last 20 lines"
        tail -n 20 "$WORK/hook.log" 2>/dev/null | cut -c1-300 | sed 's/^/  | /'
        echo "  --- reader client log, last 20 lines"
        tail -n 20 "$WORK/reader.log" 2>/dev/null | cut -c1-300 | sed 's/^/  | /'
        echo "  --- status"
        status 2>/dev/null | jq -c . 2>/dev/null | cut -c1-2000 | sed 's/^/  | /'
    fi
    keep_logs "$name"
    kill_pids 2>/dev/null
done
summary
