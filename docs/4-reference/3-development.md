# Development

## Build

```bash
bash scripts/build-local.sh
./objs/goryu --version
```

The local build compiles libsrt 1.5.6 with bonding in Docker and produces
`./objs/goryu` and its libraries in `./objs/lib`.

## Run and test

```bash
bash scripts/run.sh          # runs ./objs/goryu with ./goryu.json
bash scripts/format.sh       # format src/ and tests/ (clang-format 21)
bash scripts/format.sh check # check only, as CI does
bash scripts/check-secrets.sh # no passphrase in goryu.json, only placeholder addresses
bash scripts/check-calls.sh  # no atoi, perror or direct stderr in src/
bash scripts/lint.sh         # stricter warnings and gcc's analyzer on src/ (in the build image)
bash scripts/test-unit.sh    # unit tests (gcc with sanitizers; no Docker)
bash scripts/smoke-test.sh   # build, start on spare ports, check /status
bash scripts/test-e2e.sh     # end-to-end scenarios against ./objs/goryu
bash scripts/try-failure.sh bonded # kill and restart the downstream, print what the relay reports
bash scripts/test-links.sh   # bonded input over links with loss, jitter and an outage
bash scripts/test-load.sh    # 100 readers in serve mode; long, not in CI
bash scripts/benchmark.sh quick # Goryu, SRS and MediaMTX as SRT servers; see Benchmarks
bash scripts/test-docker.sh  # the image and compose file in docker/ (DEMO=1 adds a bonded stream)
```

Turn on the pre-commit hook once per clone with `git config core.hooksPath .githooks`. It runs the
secrets check on every commit and, when C files are committed, the banned calls, format and lint
checks (the lint only once `build-local.sh` has made its image). It checks the working tree, not what
is staged.

[Benchmarks](4-benchmarks.md) describes `benchmark.sh`; it is run by hand, not in CI.

`run.sh` honours `GORYU_PATH`, `GORYU_LIB_DIR` and `GORYU_CONFIG_PATH`. The smoke
test checks that a call with no arguments prints the usage text and fails, that
the process starts from `goryu.json` (on spare ports, `SMOKE_PORT`), and that the status endpoint answers with
a `streamStates` field and the pid of the process it started.

### Tests

- **Unit tests** (`tests/unit/`) cover the code that needs no libsrt; the comment at the top of
  each says what it covers. A module that only needs libsrt's types is built with the stand-in
  `srt/srt.h` in `tests/unit/fake/`, and time and connections are scripted, so a retry schedule
  or a takeover runs without waiting. Each test is built with the release's `gcc -Wall -Wextra`
  plus `-Werror`, under AddressSanitizer and UndefinedBehaviorSanitizer. The tests that start
  threads run again under ThreadSanitizer. The fakes that several tests share (the clock, the log
  and `srt_close`) are the `fake_*.h` headers there. `test_tracker_threads` and `test_readers_threads` exist
  for that run: the scripted threads of the other tests never contend for a lock. A new check goes
  in the matching `tests/unit/test_*.c`, and a new file in the list in `scripts/test-unit.sh`.
- **End-to-end tests** (`scripts/test-e2e.sh`) start the relay, a downstream and
  ffmpeg publishers on spare ports (`E2E_BASE_PORT`, default 24000) and a private
  work dir, so a running relay is not touched. They need `ffmpeg` with SRT, `curl`,
  `jq` and `ss` (plus Docker to build the programs in `tests/e2e/`, all of them on the first run of any
  scenario), and take about seven minutes one at a
  time, or two with `E2E_JOBS=4`, which runs four scenarios at once (each has its own ports).
  A scenario with a failed check prints the relay's last 40 log lines, the tails of the
  publisher, downstream sink and bonded caller logs, and the status
  API response, because the work dir is gone when the script ends. `E2E_KEEP=<dir>` keeps every scenario's
  full logs and configs in `<dir>/<scenario>/`; CI uploads them as the `e2e-logs` artifact when a run fails.
  `BONDED_CALLER_PATH` runs another build of the bonded caller. The status response is also
  printed at the scenario's first failed check, since by the end the session is gone and
  a race (a bonded leg still joining) is no longer visible. Pass scenario names to run some; `ALL` near the end of
  the script lists them; the script refuses to run if a scenario is missing there or two use the
  same port number.
- **Config and status edge cases.** `bad_config` refuses malformed files (a duplicate key,
  a nested object, text after the object, a missing comma) and `unknown_key` checks that a
  misspelled key starts the relay and is named in the log. `status_idle_client` opens a
  connection to the status port that sends nothing (bash's `/dev/tcp`) and checks that the
  endpoint answers again within 8 s and that `SIGTERM` still stops the relay within 6 s.
- **Bonded input is simulated.** ffmpeg cannot open a socket group, so
  `tests/e2e/bonded_caller.c` does: a small libsrt caller that reads MPEG-TS from
  stdin and sends it as a broadcast group (or a main/backup one, `--type backup
  --weights 10,5`) with one leg per `--locals` address. Legs
  bound to `127.0.0.1` and `127.0.0.2` look like two links to the relay, and the
  caller can drop a leg or add one later. The scenarios `bonded*` check the legs in
  the status API, deduplication (each packet forwarded once, not once per leg), a
  single-leg and a late-joining group, a dropped leg, duplicates and stale takeover,
  passphrase, SIGTERM, a vanished caller, a main/backup group (`bonded_backup`: the standby
  is idle and takes over when the main leg is closed) and a flapping leg (`bonded_flap`:
  its join and leave log lines are limited, then summarised); `churn` repeats connect/disconnect
  and checks that file descriptors and threads do not grow. The caller is built
  into `objs/bonded-caller`, and again when its source or `scripts/goryu.Dockerfile` changes, with the Docker image `scripts/build-local.sh` makes;
  `E2E_SKIP_BONDED=1` skips these scenarios. Loopback loses and delays nothing; the bad-link
  tests below are for that.
- **Bad links** (`scripts/test-links.sh`) are the `bonded_link_*` scenarios of `test-e2e.sh`. Each
  runs in a container of its own (`scripts/links.Dockerfile`) that has no network but loopback and
  the `NET_ADMIN` capability, so `tc netem` can impair the legs in both directions and touches
  neither the machine's network nor the readers' or downstream's connection. The publisher sends the
  numbered stream, and the reader has to get every message once and in order: with heavy loss on one
  leg (a plain publisher on the same link is the control, and has to lose messages), with loss on both
  legs, with a link that goes dead and comes back (`--reconnect` makes the caller connect a broken
  leg again), and with jitter within the latency. With delays beyond the latency messages are lost,
  so what the status reports is compared with what the reader misses, and the loss has to end when
  the links improve. The impairment is checked too, in netem's counters or in the legs' own. They need
  the kernel module `sch_netem` and fail without it. What they do not
  show: the loss is random and even, not the bursts of a cellular uplink, no link is short of
  bandwidth, and nothing is routed over real interfaces, so a change to loss or latency handling
  still deserves a run on real links.
- **A downstream that accepts and then drops** is `tests/e2e/closing_sink.c`: a libsrt
  listener that accepts the handshake and closes the connection 50 ms later, as a
  downstream does when its own publish hook refuses the stream key. ffmpeg as a listener
  cannot do it. `downstream_drops` uses it with a 4 Mbps publisher (`PUB_RATE`) and checks that
  the retry delay keeps doubling: a quiet publisher would let a fix that is wrong for a
  real encoder pass, because it rarely has a packet to send inside those 50 ms. It is
  built into `objs/closing-sink` like the bonded caller.
- **A port that fails** is made with `tests/e2e/accept_faults.c`, a library preloaded into the
  relay: `*accept_fails` and `*accept_poll_fails` check that an error that stays neither spins nor
  floods the log, and `*accept_departed` that a caller that left before it was accepted cannot hold
  up shutdown and gets no session. `status_no_fds` takes away the relay's file descriptors instead, and `status_requests`
  sends the status port long, split and endless requests.
- **A publish hook** is `tests/e2e/hook_server.c`: an HTTP server that logs each request
  and answers with the status in a file, or never (`hang`), so a scenario changes the
  answer while the relay runs. The `*hook*` scenarios cover plain and bonded publishers,
  a hook that is down or hangs beside a live stream, a refused publisher on a stale
  stream, SIGTERM with a request pending, a key revoked while its stream is up, a downstream
  restart with the hook down, and a duplicate that waits while the hook hangs and the
  downstream does not answer (`*hook_stall`: it starts just after the stall does, or its 6 s
  would end before a stall that is too long showed). To check that a refused publisher causes no
  downstream connection they use the closing sink, which logs every connection.
- **Readers** in the `*serve*` scenarios are `tests/e2e/reader_client.c`: any number of SRT
  readers in one process, some of which can stop reading. The publisher is the bonded caller with
  `--sequence` (`--type plain` for one ordinary connection), which sends numbered messages of
  varying length (`tests/e2e/numbered_ts.h`), so a report per reader says whether a message was
  lost, repeated, reordered, held up, cut or came from another publisher. `*serve_pauses` sends
  in bursts (`--burst`), because a bonded input could stall when its publisher paused.
  `serve_ffmpeg` has ffmpeg on both ends.
- **Load test** (`scripts/test-load.sh`, not in CI). Runs two scenarios that `test-e2e.sh` leaves
  out by default, `bonded_serve_load` and `serve_load` (the script says how long they take): a 10 Mbit/s publisher, 99
  healthy readers and one that does not read, and ten more that come and go all the time. About once a
  minute the publisher is replaced: it leaves, is killed, or falls silent and is taken over. A frozen
  reader is closed as too slow after about 20 s and the next one takes its place. It
  fails when a healthy reader misses any message the relay received, or when memory or threads
  are higher in the second half of the run than in the first (10 % is allowed for memory). It
  prints the CPU and memory used without judging them; the last figures are in
  [Reliability](../3-operations/1-reliability.md#how-many-readers), so update those after a
  run that changes them. Its messages are 1316 bytes, as encoders send (`--full 1`): the load is per packet, and
  the varying ones of the other scenarios are 1.75 times as many. The readers and the
  publisher need several cores of their own, so the script refuses to start while another load test
  runs on the machine. Logs go to `objs/load/`.
- **ThreadSanitizer, end to end.** To run the scenarios against an instrumented relay, build
  `src/*.c` with `-fsanitize=thread -g -O1` in the `goryu-dev` image (linking libsrt and
  libcrypto, not libssl, which the host's may be too old for), put `libtsan.so.2` from the image
  in a directory with the other libraries (`GORYU_LIB_DIR`), and point `GORYU_PATH` at a wrapper
  that starts it with `setarch -R` and
  `TSAN_OPTIONS="log_path=<file> exitcode=0 suppressions=<file>"`. No report file means no race was
  seen. libsrt is not instrumented, so its own locking is reported as races; the suppression
  `race:^srt::` hides those, and with them any race in the handshake callback, which libsrt calls.
- **Docker packaging** (`scripts/test-docker.sh`) builds `docker/Dockerfile`, which
  installs a published release, and checks the version, that it does not run as root,
  that a missing config is refused, that the status API answers, that `docker stop`
  ends it with exit 0 in under 5 s (it is PID 1, so this proves SIGTERM is handled), and
  that `compose.yaml` is valid. It tests the packaging of a release, not the commit's
  source. `DEMO=1` also runs the compose stack (which pulls the published `latest` image) with the
  bonded test sender and reads the stream back from MediaMTX; CI only builds the sender.
- The takeover scenario holds a publisher's SRT connection open without sending
  media (ffmpeg remuxing a FIFO). A `SIGSTOP`ped ffmpeg does not work: libsrt's own
  5 s idle timeout drops its connection before the relay's staleness check can run.

## CI

`.github/workflows/ci.yml` runs on every push to `master` or `main`, on pull
requests, daily at 03:17 UTC on the default branch and on demand (`workflow_dispatch`).
The daily run is there to catch a flaky scenario or a changed runner image without a
push; a failure of the same scenario on several days is the sign of a flake, not of a
change. GitHub pauses scheduled workflows after 60 days without repository activity.
It runs:

- **Format check:** `clang-format` over the C sources and tests. The version is pinned (21.1.8, installed with `pipx`) and `scripts/format.sh` refuses another major version, because 18 and 21 format macro braces differently and a mismatch fails CI for code that passes locally.
- **Secrets check:** `scripts/check-secrets.sh`, in the same job: `goryu.json` has no passphrase and every IPv4 address is a placeholder.
- **Banned calls:** `scripts/check-calls.sh`, in the same job: `src/` has no `atoi` family call, no `perror` and nothing written to stderr outside `log.c` and the usage text.
- **Unit tests:** `scripts/test-unit.sh`.
- **Lint:** `scripts/lint.sh`, after the smoke test, which builds its image. clang-tidy and cppcheck
  were tried and left out: on this code they reported only noise.
- **Build, smoke and end-to-end tests:** the Docker build, `scripts/smoke-test.sh`,
  then `scripts/test-e2e.sh` with three scenarios at a time.
- **Bad links:** the Docker build, then `scripts/test-links.sh`; a failed run uploads the `links-logs` artifact.
- **Docker image:** `scripts/test-docker.sh`, then a build of the demo sender.

The release workflow (`release.yml`) runs that CI, builds and attests the archive,
publishes the GitHub Release, and then builds `docker/Dockerfile` for that tag and
pushes it to GHCR and, when the `DOCKERHUB_USERNAME` and `DOCKERHUB_TOKEN` secrets
are set, Docker Hub (`nandisha0/goryu`, description synced from
`docker/README.dockerhub.md`). The image job runs after the release because the image
installs it, and it checks that the pushed image reports the tag's version. If it
fails, the release stays published; re-run the job, since a published release is never
overwritten.

## Versioning

The version lives in the `VERSION` file (for example `v3.2.0`) and is embedded
into the binary at build time, so `goryu --version` prints it. Changing
`VERSION` after an archive was built does not change that archive.

## Releases

A release is created by pushing a tag equal to `VERSION`. To cut one, update
`VERSION`, write `.github/release-notes/<tag>.md` (see the newest one for the shape:
what changed for users, an Upgrading section, install lines and the compare link),
commit, then:

```bash
git tag v3.2.1
git push origin master v3.2.1
```

The release workflow (`.github/workflows/release.yml`) runs the CI jobs first,
then fails if the tag and `VERSION` differ, builds the archive with Docker,
attests its build provenance, and creates the GitHub Release with the notes file
(generated commit titles with a warning if the file is missing). The release
carries the archive and `checksums.sha256`.

A published release is never overwritten: if the release already exists the
workflow fails. Fix forward with a new version.

To build the archive locally:

```bash
bash scripts/build-release.sh   # writes build/goryu-linux-x86_64.tar.gz and build/checksums.sha256
```

### Pinned build inputs

`scripts/goryu.Dockerfile` pins the base image by digest and checks that the
libsrt tag resolves to a known commit, so a moved tag fails the build instead of
changing what ships. To update either one:

- Base image: `docker buildx imagetools inspect ubuntu:24.04`, then copy the
  top-level `Digest:` into the `FROM` line here, in `scripts/links.Dockerfile` and
  in `docker/Dockerfile`. A newer Ubuntu release also raises the oldest glibc the
  archive runs on: update [Install](../1-getting-started/2-install.md) and tell the
  Bunryu side.
- libsrt: `git ls-remote https://github.com/Haivision/srt 'refs/tags/vX.Y.Z'`,
  then set `SRT_TAG` and `SRT_COMMIT` in the Dockerfile. To try another version
  locally without editing files, set both `SRT_TAG` and `SRT_COMMIT` in the
  environment.

The libsrt pin is written once: `scripts/build-local.sh`, `scripts/test-e2e.sh`, `scripts/lint.sh`,
`scripts/benchmark.sh` and `docker/demo-sender/Dockerfile` read the tag (and the demo sender the commit) out of
`scripts/goryu.Dockerfile`, so they follow without an edit.

`docker/Dockerfile` repeats the base image digest (it must match the one the release
is built on, because the archive links against that glibc), so change both together.
It is a copy because that image is built from `docker/` alone, which cannot read the
other file; `scripts/test-docker.sh` fails when the two differ, and CI and the release
run it.

Projects that pin a Goryu release (such as Bunryu's installer and Docker image)
download `goryu-linux-x86_64.tar.gz` from the release, so the asset name is part
of the interface; keep it stable.
