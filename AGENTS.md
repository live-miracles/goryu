# Agent Guide

## Project overview

Goryu is a small SRT bonding server for Linux: one C binary on
top of libsrt 1.5.6, with a short JSON config and a loopback JSON status
API. It accepts a bonded SRT socket group, or an ordinary single-link SRT
caller, on one listener and merges the legs into one deduplicated MPEG-TS stream. A process
then either forwards every stream to a downstream SRT server under the same `streamid`
(forward mode) or serves it to SRT readers on its own host (serve mode, `reader_port`).

It is a standalone project, and it is also the bonded-SRT ingress of
[Bunryu](https://github.com/live-miracles/bunryu), which pins a release,
generates `goryu.json` and polls the status API. Read `docs/` before changing
behavior; `docs/4-reference/2-architecture.md` is the shortest tour. Use the terms
in `GLOSSARY.md` (a *session* holds a *stream*; they are not the same thing), and read
the decision records in `docs/adr/` that touch the area before you change it: each
names the alternatives that were rejected and why. A new decision that is hard to
reverse, surprising without context and a real trade-off gets the next number there.

## Compatibility contract

Bunryu is a consumer you cannot see from this repo, so these are interfaces:

- **Release asset name** `goryu-linux-x86_64.tar.gz` (unpacking to `bin/goryu`
  and `lib/`) and `checksums.sha256`. Bunryu's installer and Docker image
  download it by name.
- **Status API shape** (`docs/4-reference/1-status-api.md`). Bunryu's
  `src/services/srtRelay.ts` mirrors the field names and the `null` rules (for
  example, a bonded input leaves `bandwidthMbps`..`rcvBufMs` null and a failed
  leg disappears from `legs[]`). Adding a field is safe; anything else is a
  breaking change ([ADR 0003](docs/adr/0003-bunryu-compatibility-contract.md)).
- **The `goryu.json` keys** (six required, and the optional `output_passphrase` and
  `publish_hook`; `reader_port` replaces the output keys) and the two-URI command line
  (deprecated: add nothing to it).

## Highest priority: stability and reliability

Goryu sits in front of a live ingest path. It must run for weeks through bad
networks, a dead or rejecting downstream, and misbehaving encoders.

- One bad stream must not affect another or crash the process. A session failure
  ends that session, not the relay.
- Every retry, wait and buffer is bounded (backoff caps at 16 s, the takeover
  wait is 5 s, a status client and the publish hook get 2 s, the hook 1 s before a reconnect,
  the session table has 256 entries, the reader table 512, and a reader may wait or be too
  slow for 10 s). Don't add an unbounded loop, a tight retry or a growing allocation; no tight
  polling.
- The status thread never calls libsrt; session threads (and the reader thread) sample and the status
  thread copies ([ADR 0002](docs/adr/0002-status-thread-never-calls-libsrt.md)).
- The status port stays bound to `127.0.0.1`. It reports encoder addresses and has no
  authentication ([ADR 0013](docs/adr/0013-status-api-is-loopback-only-and-unauthenticated.md)).
- Shutdown must close sockets and join session threads (`on_signal` in
  `runtime.c`, `tracker_close_all`, `tracker_wait_all`); a change to session
  lifecycle is high-risk.
- Prefer small, reversible changes. No new dependencies; the build is one
  `gcc` line against libsrt, libssl and libcrypto.

## Logging

Every failure or recovery path leaves a line that explains it afterwards, through
`relay_logf`. The format, the rate limits and what counts as handled are in
[CODING_STANDARDS.md](CODING_STANDARDS.md#logging).

Logs hold streamids (often stream keys) and peer addresses unredacted. The passphrase never
goes in one: log a URI only through `redact_srt_uri()`, and keep config values out of error
messages (a config error names the key and the passphrase's length). The publish hook's URL may
hold a token: log its host and port only.

## Code map

What each module in `src/` does and how they fit together is the
[Modules table](docs/4-reference/2-architecture.md#modules); the comments in
each header have the detail. Where to start:

- **A session's life:** `session.c` (the order), `input.c` (publisher), `output.c`
  (downstream, retry), `publish_hook.c`, `tracker.c` (slots, streamid claim, takeover, release).
- **Readers (serve mode):** `readers.c` (the table, the limits, the locks in its header),
  `reader_server.c` (libsrt, the reader thread).
- **Status API:** `stats.c` (reads libsrt) → `telemetry.c` (the rules) → `stream_state.c` →
  `status_json.c` → `status_api.c`. Serve mode's readers come from `readers_snapshot`.
- **Startup and shutdown:** `goryu.c`, `relay_options.c`, `relay_config.c` (goryu.json), `srt_uri.c`
  (the two URIs).
- **Limits and timeouts:** `relay_common.h`.

Not visible from the files themselves:

- `input.c`, `output.c` and `readers.c` never call libsrt (`srt_close` aside); `srt_input.c`,
  `srt_output.c` and `reader_server.c` do, behind a transport the unit tests script.
  `tests/unit/fake/srt/srt.h` stands in for libsrt there.
- The shutdown order is written in one place, `shutdown_relay` in `goryu.c`.
- `now_ms` (monotonic) is for every decision, `wall_ms` only for status timestamps.
- The exact libsrt source is in the build image, so read it there and not from GitHub:
  `docker run --rm goryu-dev:<SRT_TAG> ls /src/srt/srtcore`.
- `scripts/goryu.Dockerfile` builds the binary; `docker/Dockerfile` only installs a
  published release.

The code is C, built with `gcc -O2 -Wall -Wextra` and kept warning-free. Goryu uses only
libsrt's plain C API (`srt.h`).

## Repo skills

Skills live in `skills/` and are shared with Claude Code and Codex through the
symlinks `.claude/skills` and `.agents/skills`; add new ones there, not in a tool
folder.

## Documentation is part of every change

When you change behavior, limits, the status API, configuration or an
operational guarantee, update every page that describes it in the same change.
Search `docs/` and `README.md` for the name of the thing;
[CODING_STANDARDS.md](CODING_STANDARDS.md#documentation) lists which page owns what and how
the pages are written.

## Testing

Four layers, all run by CI (details in `docs/4-reference/3-development.md`):

- `bash scripts/test-unit.sh` - no Docker, under a minute. Pure modules, under sanitizers.
- `bash scripts/smoke-test.sh` (needs Docker) - rebuilds and starts the binary from `goryu.json`.
- `E2E_JOBS=4 bash scripts/test-e2e.sh` (needs ffmpeg, jq, Docker) - the relay with real
  publishers, downstreams and readers. One scenario at a time it comes close to a 10-minute command limit.
- `bash scripts/test-links.sh` (needs Docker, and `sch_netem` in the kernel) - bonded input over
  links with loss, jitter and an outage, made with `tc netem` in containers.

Run all four for a code change. A change to how packets reach readers also needs the load test,
`bash scripts/test-load.sh`, which is too long for CI (its header says how long). Rules:

- For a bug fix, write the failing test first and confirm it fails for the right
  reason (the passphrase bugs were pinned this way: red against the old binary,
  green after). Put the check in the unit tests when it is a pure function and in
  `test-e2e.sh` when it needs the process.
- A new behavior gets a scenario or unit check for the normal case and the failure
  case. A test that passes for the wrong reason is worse than none; see how the
  takeover scenario holds a connection open instead of `SIGSTOP`ping a publisher.
- For a change to session, retry or shutdown code, also try the failure by hand
  with `run-goryu` and say what you saw.
- Bonded input is simulated by `tests/e2e/bonded_caller.c` (legs on 127.0.0.1 and
  127.0.0.2), and on links that lose, delay and reorder packets or go dead by
  `test-links.sh`. Neither has bursts of loss, a link short of bandwidth or real
  interfaces: a change to loss, retransmission or latency handling still needs a test on
  real links, and you should say so if you could not.
- Reproduce a bug on both kinds of input. The first bonded-takeover test failed
  while the plain one passed, which is how a long-standing bug was found.
- Account for every failed check in a red CI run by name, on `master` too, and tell the user. A
  later green run explains none of them.

## Pre-commit checks

Before committing, review the complete diff for bugs, regressions, unsafe
assumptions and unintended changes. Run `bash scripts/format.sh` for any change to
`src/` or `tests/`, `bash scripts/check-calls.sh` for one to `src/`, `bash scripts/check-secrets.sh` always, and the four test layers for every code change. A documentation-only change needs
no build; check by eye that relative links and anchors resolve.

Committing, pushing a branch and opening a PR are fine as part of the task. A
version bump, a tag and a release need the user's approval first: don't change
`VERSION`, create or push a tag, or publish a release without it. A release is a tag
equal to `VERSION`; a published release is never overwritten, so fix forward with a
new version. The `release-goryu` skill has the steps and the release notes format.

**This repository is public on GitHub.** Never commit real streamids that are
stream keys, SRT passphrases, downstream hostnames that identify a customer, or
encoder/customer IP addresses, in code, config, docs or examples (use
placeholders such as `camera1/main`, `10.0.1.20`, `<redacted-srt-passphrase>`).
The checked-in `goryu.json` must keep `"passphrase": ""`. Log and status excerpts
pasted into docs, commit messages or issues are the usual leak: re-read them line
by line. If a real secret is committed and pushed, treat it as compromised and
rotate it; a history rewrite alone does not undo the exposure.
