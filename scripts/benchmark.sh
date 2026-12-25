#!/usr/bin/env bash
# Goryu in serve mode, SRS and MediaMTX as SRT servers: one publisher and many readers on one
# machine, each server alone on cores of its own. The method, the results and how to read them
# are in docs/4-reference/4-benchmarks.md.
#
#   sudo bash scripts/benchmark.sh quick     about a minute: does it all work? Not for publishing
#   sudo bash scripts/benchmark.sh selftest  a publisher that leaves out packets: are they noticed?
#   sudo bash scripts/benchmark.sh load      CPU, memory and loss at fixed numbers of readers
#   sudo bash scripts/benchmark.sh limit     the most readers that lose nothing
#   bash scripts/benchmark.sh report         the tables again, from the last results
#
# As root, so that the readers' UDP buffers can be large; without it the readers lose packets
# themselves at high loads. Needs Docker, ffmpeg, jq, util-linux, and an idle machine: the runs are one after
# another, because two servers at once would share caches and memory.
#
#   BENCH_READERS="10 50 100"   BENCH_REPEATS=3   BENCH_SECONDS=20   BENCH_SERVERS="goryu srs mediamtx"
#   BENCH_SERVER_CORES=4        physical cores of the server; the load generator has the others
#   BENCH_MAX=500 BENCH_STEP=50 of the limit; it is found to half a step
#   BENCH_DIR=objs/bench        results.jsonl and the logs of every run
set -euo pipefail

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BENCH_DIR="${BENCH_DIR:-$REPO_DIR/objs/bench}"
RESULTS="$BENCH_DIR/results.jsonl"
SECONDS_MEASURED="${BENCH_SECONDS:-20}" WARMUP=5
read -ra SERVERS <<<"${BENCH_SERVERS:-goryu srs mediamtx}"
read -ra LOADS <<<"${BENCH_READERS:-10 50 100}"
REPEATS="${BENCH_REPEATS:-3}" MAX="${BENCH_MAX:-500}" STEP="${BENCH_STEP:-50}"
RATE=10000000 CLIP_SECONDS=90 SKIP=0
IN=24910 OUT=24911 # Goryu has a port for each; the others use the first
READERS_PER_PROCESS=50
MAX_LOAD_CPU=80 # %: above it the load generator may be what loses packets

declare -A IMAGE=(
    [goryu]="ghcr.io/live-miracles/goryu:4.1.0@sha256:38c9a4d5f9c64d1b5470b2afd16b489b1af89fc8abd1992535ac3e0fdbf968da"
    [srs]="ossrs/srs:v7.0-r0@sha256:09104dff9bbf9c88dc5823bda0e2302ac52418da67cac6c4a0cc7222a4c770b9"
    [mediamtx]="bluenviron/mediamtx:1.23.0@sha256:f4834aaaae8fc4ddd120c19e2355d970a3d261202a9050c4fa69e56c55ef8b4a"
)
declare -A PUBLISH=([goryu]="bench/clip" [srs]="#!::r=bench/clip,m=publish" [mediamtx]="publish:bench/clip")
declare -A READ=([goryu]="bench/clip" [srs]="#!::r=bench/clip,m=request" [mediamtx]="read:bench/clip")

die() { echo "ERROR: $*" >&2; exit 1; }

# --- setup ------------------------------------------------------------------

write_configs() {
    mkdir -p "$BENCH_DIR/conf"
    cat >"$BENCH_DIR/conf/goryu.json" <<JSON
{ "input_host": "127.0.0.1", "input_port": $IN, "reader_port": $OUT, "status_port": 24912, "passphrase": "" }
JSON
    # Defaults, with what is not SRT left off and the latency that the clients ask for.
    cat >"$BENCH_DIR/conf/srs.conf" <<CONF
max_connections 1000;
daemon off;
srs_log_tank console;
rtmp { listen 127.0.0.1:24913; }
srt_server { enabled on; listen $IN; latency 200; }
vhost __defaultVhost__ { srt { enabled on; srt_to_rtmp off; } }
CONF
    cat >"$BENCH_DIR/conf/mediamtx.yml" <<YML
rtsp: no
rtmp: no
hls: no
webrtc: no
moq: no
srt: yes
srtAddress: 127.0.0.1:$IN
paths:
  all_others:
YML
    chmod -R a+rX "$BENCH_DIR/conf"
}

# The server gets the first physical cores with all their threads, the load generator the
# others, less one for everything else when there are enough.
split_cores() {
    local cores all server load
    mapfile -t cores < <(cat /sys/devices/system/cpu/cpu[0-9]*/topology/thread_siblings_list | sort -un)
    all=${#cores[@]}
    ((all >= 4)) || die "at least 4 physical cores are needed"
    server="${BENCH_SERVER_CORES:-4}"
    ((server <= all / 2)) || server=$((all / 2))
    load=$((all - server))
    ((all < 8)) || load=$((load - 1))
    SERVER_CPUS="$(IFS=,; echo "${cores[*]:0:server}")"
    LOAD_CPUS="$(IFS=,; echo "${cores[*]:server:load}")"
    echo "Server: $server cores (CPUs $SERVER_CPUS). Load generator: $load cores (CPUs $LOAD_CPUS)."
}

setup() {
    local tool
    for tool in docker ffmpeg jq taskset; do command -v "$tool" >/dev/null || die "$tool is needed"; done
    mkdir -p "$BENCH_DIR"
    exec 9>"$BENCH_DIR/lock"
    flock -n 9 || die "another benchmark is running"
    write_configs
    split_cores
    CLIENT="${BENCH_CLIENT:-$BENCH_DIR/bench-client}"
    if [[ -z "${BENCH_CLIENT:-}" ]]; then
        docker run --rm --user "$(id -u):$(id -g)" -v "$REPO_DIR":/w:ro -v "$BENCH_DIR":/out \
            "goryu-dev:$(sed -n 's/^ARG SRT_TAG=//p' "$REPO_DIR/scripts/goryu.Dockerfile")" sh -c \
            'gcc -O2 -Wall -Wextra -o /out/bench-client /w/tests/bench/bench_client.c $(pkg-config --cflags --libs srt) -lpthread &&
             mkdir -p /out/lib && for lib in libsrt.so.1.5 libcrypto.so.3 libstdc++.so.6 libgcc_s.so.1; do
                 cp -L "$(ldd /out/bench-client | sed -n "s|.*$lib => \\([^ ]*\\) .*|\\1|p")" /out/lib/ || exit 1; done' || die "the client did not build; run scripts/build-local.sh first"
    fi
    CLIENT=(env "LD_LIBRARY_PATH=$BENCH_DIR/lib" taskset -c "$LOAD_CPUS" "$CLIENT") # execs, so signals reach it
    CLIP="$BENCH_DIR/clip.ts"
    if ! "${CLIENT[@]}" check --file "$CLIP" >/dev/null 2>&1; then
        echo "Encoding the clip ..."
        ffmpeg -v error -f lavfi -i testsrc2=s=1920x1080:r=25 -f lavfi -i sine=440:r=48000 -t "$CLIP_SECONDS" \
            -vf noise=alls=20:allf=t -c:v libx264 -preset ultrafast -pix_fmt yuv420p -bf 0 -g 50 -sc_threshold 0 \
            -b:v 9400k -maxrate 9400k -bufsize 4700k -x264-params nal-hrd=cbr -c:a aac -b:a 128k \
            -f mpegts -muxrate "$RATE" -y "$CLIP" </dev/null
        "${CLIENT[@]}" check --file "$CLIP" || die "the clip is not usable"
    fi
    for tool in "${SERVERS[@]}"; do
        [[ -n "${IMAGE[$tool]:-}" ]] || die "no server named $tool"
        docker image inspect "${IMAGE[$tool]}" >/dev/null 2>&1 || docker pull -q "${IMAGE[$tool]}"
    done
}

# --- one run ----------------------------------------------------------------

CONTAINER=goryu-bench-server
PIDS=()
cleanup() {
    ((${#PIDS[@]} == 0)) || kill -KILL "${PIDS[@]}" 2>/dev/null || true
    wait 2>/dev/null || true
    PIDS=()
    docker rm -f "$CONTAINER" >/dev/null 2>&1 || true
}

start_server() { # start_server <server>
    local args=(--name "$CONTAINER" --network host --cpuset-cpus "$SERVER_CPUS" --ulimit nofile=65536)
    case "$1" in
    goryu) docker run -d "${args[@]}" -v "$BENCH_DIR/conf/goryu.json:/etc/goryu/goryu.json:ro" "${IMAGE[goryu]}" ;;
    srs) docker run -d "${args[@]}" -v "$BENCH_DIR/conf/srs.conf:/bench.conf:ro" "${IMAGE[srs]}" ./objs/srs -c /bench.conf ;;
    mediamtx) docker run -d "${args[@]}" -v "$BENCH_DIR/conf/mediamtx.yml:/mediamtx.yml:ro" "${IMAGE[mediamtx]}" ;;
    esac >/dev/null
    local port="$IN"; [[ "$1" != goryu ]] || port="$OUT"
    port="$(printf ':%04X ' "$port")"
    for _ in {1..100}; do
        ! grep -q "$port" /proc/net/udp || return 0
        sleep 0.1
    done
    return 1
}
ready() { # ready <seconds> <file>...: every client is connected
    local until=$((SECONDS + $1)) file; shift
    for file in "$@"; do
        until grep -qs ready "$file"; do
            ((SECONDS < until)) || return 1
            sleep 0.1
        done
    done
}
server_cpu_us() { sed -n 's/^usage_usec //p' "$CGROUP/cpu.stat"; }
server_rss_kb() { awk '/^VmRSS/ {print $2}' "/proc/$SERVER_PID/status"; }
server_udp_drops() { awk -v a="$(printf ':%04X' $IN)" -v b="$(printf ':%04X' $OUT)" \
    'index($2, a) || index($2, b) { n += $NF } END { print n + 0 }' /proc/net/udp; }
# <busy> <steal> <all> ticks of the load generator's CPUs, and the steal of the server's
cpu_ticks() {
    awk -v load_cpus="$LOAD_CPUS" -v server_cpus="$SERVER_CPUS" '
        function has(list, n,   a, i, r) {
            split(list, a, ",")
            for (i in a) { split(a[i], r, "-"); if (r[2] == "") r[2] = r[1]; if (n >= r[1] && n <= r[2]) return 1 }
            return 0
        }
        /^cpu[0-9]/ {
            n = substr($1, 4) + 0; total = 0
            for (i = 2; i <= 9; ++i) total += $i
            if (has(load_cpus, n)) { all += total; busy += total - $5 - $6 - $9 }
            if (has(load_cpus, n) || has(server_cpus, n)) { steal += $9; every += total }
        }
        END { printf "%.0f %.0f %.0f %.0f\n", busy, all, steal, every }' /proc/stat
}
mean_mhz() { awk -F: '/^cpu MHz/ { s += $2; ++n } END { printf "%.0f\n", n ? s / n : 0 }' /proc/cpuinfo; }

# run <server> <readers> <phase>: one line in results.jsonl, and in $LAST
run() {
    local server="$1" readers="$2" phase="$3" dir i n left log="" files=()
    dir="$BENCH_DIR/logs/$(date +%H%M%S)-$server-$readers"
    mkdir -p "$dir"
    cleanup
    start_server "$server" || { docker logs "$CONTAINER" 2>&1 | tail -n 5 >&2; die "$server did not start"; }
    SERVER_PID="$(docker inspect -f '{{.State.Pid}}' "$CONTAINER")"
    CGROUP="/sys/fs/cgroup$(cut -d: -f3 "/proc/$SERVER_PID/cgroup")"
    "${CLIENT[@]}" publish --port "$IN" --streamid "${PUBLISH[$server]}" --file "$CLIP" \
        --rate "$RATE" --skip "$SKIP" >"$dir/publish.out" 2>"$dir/publish.err" 9>&- &
    PIDS+=("$!")
    ready 10 "$dir/publish.out" || die "$server refused the publisher, see $dir"
    sleep 2 # MediaMTX turns readers away until it knows the tracks
    local port="$IN"; [[ "$server" != goryu ]] || port="$OUT"
    for ((left = readers, i = 0; left > 0; left -= n, ++i)); do
        n=$((left < READERS_PER_PROCESS ? left : READERS_PER_PROCESS))
        "${CLIENT[@]}" read --port "$port" --streamid "${READ[$server]}" --file "$CLIP" \
            --count "$n" >"$dir/read-$i.out" 2>"$dir/read-$i.err" 9>&- &
        PIDS+=("$!")
        files+=("$dir/read-$i.out")
    done
    ready 40 "${files[@]}" || log="readers did not connect in 40 s"
    sleep "$WARMUP"

    local t0 t1 cpu0 cpu1 a b drops0 drops1 rss=0 now mhz=0 failed=0
    kill -USR1 "${PIDS[@]}" 2>/dev/null || true
    t0="${EPOCHREALTIME/[.,]/}" cpu0="$(server_cpu_us)" a="$(cpu_ticks)" drops0="$(server_udp_drops)"
    for ((i = 0; i < SECONDS_MEASURED; ++i)); do
        sleep 1
        now="$(server_rss_kb)"; ((${now:-0} <= rss)) || rss="$now"
        mhz=$((mhz + $(mean_mhz)))
    done
    t1="${EPOCHREALTIME/[.,]/}" cpu1="$(server_cpu_us)" b="$(cpu_ticks)" drops1="$(server_udp_drops)"
    kill -USR2 "${PIDS[@]}" 2>/dev/null || true
    for i in "${PIDS[@]}"; do wait "$i" || failed=$((failed + 1)); done
    PIDS=()
    docker logs "$CONTAINER" >"$dir/server.log" 2>&1 || true
    cleanup

    read -ra a <<<"$a"; read -ra b <<<"$b"
    ((${b[1]:-0} > ${a[1]:-0} && cpu1 > cpu0)) || die "the CPU use could not be read"
    LAST="$(jq -cn --arg server "$server" --argjson readers "$readers" --arg phase "$phase" --arg log "$log" \
        --argjson failed "$failed" --argjson max_load "$MAX_LOAD_CPU" --argjson mhz $((mhz / SECONDS_MEASURED)) \
        --argjson cores "$(((cpu1 - cpu0) * 1000 / (t1 - t0)))e-3" --argjson rss_mb "$((rss / 1024))" \
        --argjson load_cpu "$((100 * (b[0] - a[0]) / (b[1] - a[1])))" \
        --argjson steal "$((10000 * (b[2] - a[2]) / (b[3] - a[3])))e-2" --argjson server_udp_drops $((drops1 - drops0)) \
        --slurpfile p <(grep -h '^{' "$dir/publish.out") --slurpfile r <(grep -h '^{' "${files[@]}") '
        ($r | map(to_entries) | add // [] | group_by(.key) | map({(.[0].key): map(.value) | add}) | add // {}) as $sum
        | {server: $server, phase: $phase, readers: $readers, cores: $cores, rss_mb: $rss_mb, load_cpu: $load_cpu,
           steal: $steal, mhz: $mhz, server_udp_drops: $server_udp_drops, clients_failed: $failed, note: $log,
           publisher: ($p[0] // {}), result: ($sum | del(.readers))}
        | .ok = (.result.clean == $readers and $failed == 0)
        # A run that says more about the load generator or the machine than about the server.
        | .invalid = (if .load_cpu > $max_load then "load generator busy"
                      elif (.result.udp_drops // 0) > 0 then "readers lost packets themselves"
                      elif (.publisher.max_late_ms // 0) > 100 then "publisher was late"
                      elif .steal > 1 then "CPU was stolen"
                      else null end)')"
    [[ -n "$LAST" ]] || die "the run gave no result, see $dir"
    echo "$LAST" >>"$RESULTS"
    jq -r '"\(.server) \(.readers) readers: \(.cores) cores, \(.rss_mb) MB, \(.result.clean // 0) clean, " +
        "\(.result.missing // 0) frames missing, \(.result.damaged // 0) damaged; load CPU \(.load_cpu) %, steal \(.steal) %" +
        (if .invalid then " INVALID: \(.invalid)" else "" end)' <<<"$LAST"
}
# Like run, but again when the run was invalid, three times in all. Fails when none was valid.
run_valid() {
    local _
    for _ in 1 2 3; do
        run "$@"
        [[ "$(jq -r '.invalid // empty' <<<"$LAST")" ]] || return 0
    done
    return 1
}
last_ok() { jq -e .ok <<<"$LAST" >/dev/null; }

# --- the phases -------------------------------------------------------------

load() { # rotates the order, so that no server always runs first
    local repeat readers i
    for ((repeat = 0; repeat < REPEATS; ++repeat)); do
        for readers in "${LOADS[@]}"; do
            for i in "${!SERVERS[@]}"; do
                run_valid "${SERVERS[(i + repeat) % ${#SERVERS[@]}]}" "$readers" load || true
            done
        done
    done
}

# The most readers of which none lost a frame in three runs. A step has to fail twice.
limit() {
    local server n good bad i half=$((STEP / 2)) stop
    for server in "${SERVERS[@]}"; do
        good=0 bad=0 stop=""
        for ((n = STEP; n <= MAX; n += STEP)); do
            run_valid "$server" "$n" limit || { stop="load generator"; break; }
            last_ok || { run_valid "$server" "$n" limit || { stop="load generator"; break; }; }
            if last_ok; then good=$n; else bad=$n; break; fi
        done
        if ((bad && half)); then
            run_valid "$server" $((bad - half)) limit && last_ok && good=$((bad - half))
        fi
        while ((good > 0)); do
            for ((i = 0; i < 3; ++i)); do
                run_valid "$server" "$good" confirm || break
                last_ok || break
            done
            ((i < 3)) || break
            [[ "$(jq -r '.invalid // empty' <<<"$LAST")" ]] || stop=""
            good=$((good - half))
        done
        ((n <= MAX || bad)) || stop="end of the test"
        jq -cn --arg server "$server" --argjson readers "$good" --arg stop "$stop" \
            '{phase: "limit-found", server: $server, readers: $readers, stopped_by: $stop}' | tee -a "$RESULTS"
    done
}

report() {
    echo "| Readers | Server | CPU (cores) | Memory (MB) | Readers that lost nothing | Frames lost |"
    echo "|---|---|---|---|---|---|"
    jq -rs 'def med: sort | .[(length - 1) / 2 | floor];
        def range: "\(min) to \(max)";
        map(select(.phase == "load" and .invalid == null)) | group_by([.readers, .server])[]
        | "| \(.[0].readers) | \(.[0].server) | \(map(.cores) | "\(med) (\(range))") | \(map(.rss_mb) | "\(med) (\(range))") | " +
          "\(map(.result.clean // 0) | "\(add)") of \(map(.readers) | add) | \(map((.result.missing // 0) + (.result.damaged // 0)) | add) |"' "$RESULTS"
    echo
    jq -r 'select(.phase == "limit-found") | "\(.server): \(if .stopped_by != "" then "at least " else "" end)\(.readers) readers"' "$RESULTS"
}

mode="${1:-}"
case "$mode" in
report) report; exit ;;
quick | selftest | load | limit) ;;
*) sed -n '2,/^set /p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 2 ;;
esac
setup
trap cleanup EXIT
trap 'exit 130' INT TERM
case "$mode" in
quick)
    RESULTS="$BENCH_DIR/quick.jsonl" SECONDS_MEASURED=8 WARMUP=4 LOADS=(10) REPEATS=1
    : >"$RESULTS"
    load
    jq -se --argjson n ${#SERVERS[@]} 'length == $n and all(.ok)' "$RESULTS" >/dev/null || die "a server lost frames with 10 readers, see $BENCH_DIR/logs" ;;
selftest) # 15 or 16 of the messages in 8 s, so that many frames of each reader and no more. MediaMTX
    # starts a reader at a keyframe, which may be one of the damaged: a few frames go unaligned.
    RESULTS="$BENCH_DIR/selftest.jsonl" SECONDS_MEASURED=8 WARMUP=4 LOADS=(10) REPEATS=1 SKIP=500
    : >"$RESULTS"
    load
    jq -se --argjson n ${#SERVERS[@]} 'length == $n and all(.result.clean == 0 and .result.unaligned <= 200
                and .result.open == 10 and (.result.missing + .result.damaged | . >= 140 and . <= 250))' "$RESULTS" >/dev/null ||
        die "lost packets were not noticed as they should be, see $RESULTS" ;;
*) "$mode" ;;
esac
report
