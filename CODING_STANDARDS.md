# Coding standards

What a reviewer checks in a diff. How to work in the repository is in
[AGENTS.md](AGENTS.md); formatting is `scripts/format.sh`, and CI enforces it.

## Logging

- Use `relay_logf` and the existing `key=value` style (`streamid=`, `peer=`, `reason=`,
  `duration_ms=`). It timestamps the line and writes control characters and invalid UTF-8 as `?`, so a
  caller's streamid cannot forge one; nothing writes to stderr around it,
  `perror` included (`scripts/check-calls.sh`; the usage text is the exception).
- Anything that can repeat per packet or per failure is bounded, with a `LOG_LIMIT`
  (`src/log_limit.h`), which also counts what it left out. libsrt's own log is capped
  at 20 lines/s process-wide
  ([ADR 0007](docs/adr/0007-cap-libsrt-log-output-process-wide.md)); its log level stays at
  errors only.
- Streamids and peer addresses are logged unredacted, a passphrase never: a config error names the key
  and the passphrase's length. The publish hook's URL may hold a token, so log its host and port only.
- An error is either logged or put in `lastError` (the process's or the stream's). One that is
  tolerated says why.

## Code

- Numbers in text are never read with the `atoi` family, which reads `abc` as 0
  (`scripts/check-calls.sh`); `parse_number` in `relay_config.c` is one that checks.
- A timeout, cap or backoff has its reason written down: the incident or measurement behind
  it, as with the libsrt log cap.

## Tests

- A new behavior has a check for the normal case and one for the failure case.
- A test can fail. A setup step whose result is ignored lets a scenario pass with no stream
  at all, so wrap it in `check`; `ss` exits 0 with no match, so test its output.
- A bug fix was reproduced on plain and bonded input.

## Documentation

A change to one of these updates its page in the same diff:

| What changed | Page |
|---|---|
| Status API fields | `docs/4-reference/1-status-api.md`; its example and field notes equal `status_json_write` |
| Retry, takeover, logging, limits | `docs/3-operations/1-reliability.md`, and the Limits table in `docs/1-getting-started/1-introduction.md` |
| Config fields, command line | `docs/2-usage/1-configuration.md` |
| Sender and server recipes, tested versions | `docs/2-usage/2-sending-bonded-srt.md`, `docs/2-usage/3-downstream-servers.md`; claiming a new server works means the test was re-run |
| Modules, threads, session table, stats collection | `docs/4-reference/2-architecture.md` |
| Benchmark script, or its results re-measured | `docs/4-reference/4-benchmarks.md`, with the date, versions and hardware; the README chart `.github/assets/footprint.svg` and its alt text |
| Build, CI, release, pinned inputs | `docs/4-reference/3-development.md` |

- Text the change makes wrong is removed or corrected, not appended to.
- Pages are lean. Users get what a feature is and the steps to use it; developers get the
  problem that justifies a choice. No changelog narration, and no text that restates the code.
- A number that drifts (a duration, a line count) is written in one place at most.
- A new page is linked from `docs/README.md`, and relative links resolve.
