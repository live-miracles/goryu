# Agent Guide

Goryu is a small SRT bonding server for Linux: one C binary on libsrt with a JSON config and a
loopback status API. It merges the legs of a bonded SRT group (or takes a plain SRT caller) into one
MPEG-TS stream, and either forwards every stream to a downstream SRT server under the same
`streamid` (forward mode) or serves it to SRT readers itself (serve mode, `reader_port`). It is used
on its own and as the SRT server of [Bunryu](https://github.com/live-miracles/bunryu), which pins a
release.

## Priority: stability and reliability

Goryu sits in front of a live ingest path and runs for weeks through bad networks, a dead or
rejecting downstream and misbehaving encoders. Prefer small, reversible changes.

- One bad stream never affects another or crashes the process: a session failure ends that session.
- Every retry, wait, buffer and table is bounded ([limits](docs/1-getting-started/1-introduction.md#limits)).
  No unbounded loop, tight retry or poll, or growing allocation.
- Every failure or recovery leaves a log line that explains it afterwards.
- The status thread never calls libsrt ([ADR 0002](docs/adr/0002-status-thread-never-calls-libsrt.md)),
  and the status port stays on `127.0.0.1`
  ([ADR 0013](docs/adr/0013-status-api-is-loopback-only-and-unauthenticated.md)).
- A change to session lifecycle or shutdown is high-risk: shutdown closes every socket and joins every
  session thread, in the order written in one place, `shutdown_relay` in `goryu.c`.
- No new dependencies: the build is one `gcc` line against libsrt (its plain C API, `srt.h`), libssl
  and libcrypto, kept warning-free.

## Compatibility contract

Bunryu consumes these and you cannot see it from here
([ADR 0003](docs/adr/0003-bunryu-compatibility-contract.md)):

- **Release assets**: `goryu-linux-x86_64.tar.gz` (unpacks to `bin/goryu` and `lib/`) and
  `checksums.sha256`.
- **Status API** (`docs/4-reference/1-status-api.md`): field names and the `null` rules. Adding a field
  is safe, anything else is breaking.
- **The `goryu.json` keys.**

## Where things are

- [`CODING_STANDARDS.md`](CODING_STANDARDS.md): read before changing code; it also says which doc page
  owns what.
- [Architecture](docs/4-reference/2-architecture.md): the modules, threads and locks.
- [`GLOSSARY.md`](GLOSSARY.md): the terms (a *session* holds a *stream*; they are not the same thing).
- [`docs/adr/`](docs/adr): read the ones that touch the area, and say so when you contradict one. A new
  decision that is hard to reverse, surprising and a real trade-off gets the next number.
- [`docs/agents/issue-tracker.md`](docs/agents/issue-tracker.md): GitHub Issues and triage labels.
- `skills/`: shared by Claude Code and Codex through symlinks; add new skills there.

Not visible from the files themselves:

- `input.c`, `output.c` and `readers.c` never call libsrt (`srt_close` aside); `srt_input.c`,
  `srt_output.c` and `reader_server.c` do, behind a transport the unit tests script.
- `now_ms` (monotonic) is for every decision, `wall_ms` only for status timestamps.
- The exact libsrt source is in the build image, so read it there and not on GitHub:
  `docker run --rm goryu-dev:<SRT_TAG> ls /src/srt/srtcore`.
- `scripts/goryu.Dockerfile` builds the binary; `docker/Dockerfile` only installs a published release.

## Testing

Run all four layers for a code change ([what they cover](docs/4-reference/3-development.md#tests)):

- `bash scripts/test-unit.sh`
- `bash scripts/smoke-test.sh`
- `E2E_JOBS=4 bash scripts/test-e2e.sh`: without `E2E_JOBS` it comes close to a 10-minute command limit
- `bash scripts/test-links.sh`

A change to how packets reach readers also needs `bash scripts/test-load.sh`, which is not in CI.

- Reproduce a bug on plain and on bonded input, with a failing test first: a bonded takeover bug once
  hid behind a passing plain test.
- For a change to session, retry or shutdown code, also try the failure by hand and say what you
  saw: `bash scripts/try-failure.sh plain` and `bonded` for a lost downstream, the `run-goryu` skill for
  the others.
- The simulated links have no loss bursts, bandwidth limit or real interfaces. A change to loss,
  retransmission or latency handling still needs a run on real links; say so if you could not do one.
- Account for every failed check in a red CI run by name, on `master` too, and tell the user. A later
  green run explains none of them.

## Before committing

Review the whole diff: the hook cannot recognise a stream key or a hostname. The pre-commit hook
runs the secrets check, and for C files the banned calls, format and lint checks; turn it on once
per clone with `git config core.hooksPath .githooks`. `bash scripts/format.sh` formats. A
documentation-only change needs no build, but check its links and anchors.

Committing, pushing a branch and opening a PR are fine as part of the task. **Changing `VERSION`,
tagging and releasing need the user's approval first** (`release-goryu` skill). A published release
is never overwritten: fix forward with a new version.

**This repository is public.** No real stream key (streamids often are one), SRT passphrase, customer
hostname, or encoder or customer IP in code, config, docs, issues or commit messages; log and status
excerpts are the usual leak. Use placeholders such as `camera1/main`, `10.0.1.20` and
`<redacted-srt-passphrase>`; `goryu.json` keeps `"passphrase": ""`. A secret that was pushed is
compromised: tell the user to rotate it.
