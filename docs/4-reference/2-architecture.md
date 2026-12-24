# Architecture

Goryu is one C process on top of libsrt, split into the
small modules listed [below](#modules). It has three kinds of thread, and a fourth when it
serves readers.

## Threads

- **Main (accept loop).** Polls the listener with `srt_epoll_uwait`. Each
  accepted connection, whether the first leg of a new group or a later leg
  joining an existing group in the background, spawns a session thread tracked
  in a fixed-size session table (256 entries). A publisher that left while it was queued gets no
  session, so it cannot claim a streamid: `Publisher left before it was accepted peer=...`.
- **Session threads.** One per accepted stream. Each reads the deduplicated
  payload off the group socket with `srt_recvmsg2`, writes it downstream, or to each of its
  readers, with `srt_sendmsg2`, and samples SRT statistics (below).
- **Status HTTP thread.** Serves the [status API](1-status-api.md), one client at a time with a 2 s limit for each, on a
  loopback-only port.
- **Reader thread** (only with a `reader_port`). Accepts readers, looks at each twice a second
  (gone, waited too long, too slow) and is the only thread that closes one. The packets are sent
  by the publisher's session thread; there is no thread or queue per reader. The same look reads
  each reader's counters for the status API.

libsrt has threads of its own, among them one that sends for each UDP port. All readers are on
one port, so that thread limits [how many](../3-operations/1-reliability.md#how-many-readers)
Goryu can serve.

## Modules

| File | Role |
|---|---|
| `goryu.c` | Entry point: the listener, the accept loop, shutdown order |
| `relay_options.c` | The command line (a config file or two URIs) and the status port variable, turned into one options struct, with each side's SRT options as checked values. Pure |
| `session.c` | One session thread: the order a session lives in (open the input, ask the publish hook, claim the stream, one receive loop that passes the stream on to the output or the readers, release) |
| `input.c`, `srt_input.c` | A session's connection to the publisher: its streamid (the connection's, else the downstream URI's), bonded or plain, the receive and what it comes to (data, idle, closed, failed), and where a failure is told. `input.c` runs without libsrt through a small transport; `srt_input.c` is the libsrt one, where libsrt's error codes are sorted ([ADR 0017](../adr/0017-the-input-owns-the-publisher-connection.md)) |
| `output.c`, `srt_output.c` | A session's connection to the downstream: connect, [retry](../3-operations/1-reliability.md#downstream-retry) after every failed connect or send, the healthy period, and keeping the tracker and the stream's telemetry in step. `output.c` runs without libsrt through a small transport; `srt_output.c` is the libsrt one ([ADR 0016](../adr/0016-the-output-owns-the-downstream-connection.md)) |
| `publish_hook.c` | Asks the operator's [publish hook](../2-usage/1-configuration.md#publish-hook) over HTTP whether a new publisher may go on, and whether a running session may reconnect, under one deadline for connect, send and reply, and logs a refusal or a failure. Runs without libsrt ([ADR 0020](../adr/0020-ask-a-publish-hook-before-a-new-publisher-claims-its-stream.md)) |
| `readers.c` | Serve mode's [readers](../3-operations/1-reliability.md#readers): the reader table, who is fed by which session, the waiting and slow limits, the log lines. Runs without libsrt through a small transport ([ADR 0021](../adr/0021-serve-readers-as-an-alternative-to-forwarding.md)) |
| `reader_server.c` | The libsrt side of it: the loopback listener, the reader thread and the transport |
| `tracker.c` | A session's place in the relay: its slot, its sockets (so one thread can close another's and the sampler never reads a closed socket), the streamid it holds, the duplicate-publisher wait and takeover, and the one release every session ends with |
| `stream_state.c` | The shared, mutex-protected telemetry per stream, at the session's slot (begun and ended by the tracker); the process-level `lastError` |
| `stats.c` | The libsrt side of telemetry: reads a session's counters into a plain sample and applies no rule |
| `telemetry.c` | The rules that turn a sample into what the status API reports: which values are valid, totals only moving forward, a bonded group's latency, legs joining and leaving. Pure |
| `status_json.c`, `json_out.c` | The status JSON written from a snapshot it is handed (pure), and the JSON writers |
| `status_api.c` | The loopback HTTP thread around them |
| `relay_config.c` | `goryu.json`: a strict scanner for a flat object ([ADR 0012](../adr/0012-goryu-json-is-read-by-a-strict-scanner.md)), and the publish hook's URL. Pure |
| `srt_uri.c` | The SRT URIs of the two-URI command line: reads one into a host, a port and checked options, or refuses it without showing it; redacts one for the log and scrubs one on the command line, malformed or not. Pure |
| `srt_settings.c`, `parse_number.c` | What both forms of the command line share: the SRT options of one side and the passphrase rules; reading a number from text |
| `srt_log.c` | What libsrt logs, on its way to Goryu's log: errors only, capped for the whole process ([ADR 0007](../adr/0007-cap-libsrt-log-output-process-wide.md)), and a line with the caller's address for a handshake that is rejected: a listen callback records the address and streamid, the log handler matches the error ([ADR 0018](../adr/0018-log-libsrts-rejected-handshakes-with-their-peer.md)) |
| `srt_opts.c` | Sets the SRT options that were given on a socket and reports a refused one |
| `timed_send.c` | Sends a buffer on a socket with one total deadline; the status thread uses it so a client that stops reading cannot hold it, and the publish hook's request goes through it |
| `log_limit.c` | A kind of log line that is written at most so often, with the line that counts the rest: the limit, the lock and the summary for all of them (libsrt's own log cap, rejected handshakes, refused publishers, readers, status clients). The accept loop ticks it and shutdown flushes it |
| `ratelimit.c` | The fixed window under it that lets a few events through and counts the rest; the telemetry rules use it directly for the leg join/leave lines |
| `net.c`, `log.c`, `runtime.c`, `backoff.c` | Address handling; timestamped logging; the run flag, signals and the two clocks (monotonic for every decision, wall only for status timestamps); the retry delays and one session's retry state |

A session has one slot, and it indexes both tables: the tracker's (its sockets) and
the stream state's (its telemetry). A stream is only ever stored in its own session's
slot, and a session with an empty streamid holds no stream, so the stream-state calls
ignore it. The tracker alone decides who holds a streamid, and begins and ends the
stream in the stream state ([ADR 0015](../adr/0015-the-tracker-decides-who-holds-a-streamid.md));
`tracker_release` ends the stream before it frees the slot, so a session cannot end
without doing both. The two tables are guarded by their own mutex. The tracker takes the
stream state's while holding its own and never the other way round. The stats sampler
holds a per-slot sampling gate while it calls libsrt, after checking the sockets under
the tracker lock; socket takers acquire the gate before the tracker lock.

The reader table (512 slots) is separate from both. A session feeds readers only while it holds
the streamid in the tracker, so no reader is fed by two sessions, and it takes no other module's
lock while holding one of these: a gate per slot, held for one non-blocking send, and the table
lock, which is never held across a libsrt call. The order is gate, then table. The reader thread
takes a reader out of its slot with both held and closes the socket after releasing them, so a
send never meets a closed socket and never waits for a close. When a send fails, the session
only marks the reader. The status thread copies the table under the table lock alone.
`readers.h` has the details.

## Listener

A single SRT socket is bound with `SRTO_GROUPCONNECT=1` (`mode=listener`,
`transtype=live`, `latency=240` ms). That lets an encoder connect several
redundant legs as one socket group. libsrt merges and deduplicates packets
across legs before Goryu sees them, so Goryu reads one MPEG-TS stream per
group, not per leg. A caller with one ordinary SRT socket is accepted by the
same listener and handled by the same session code, without legs.

## Streamid routing and dedup

The caller's `streamid` is read off the accepted socket. With a
[publish hook](../2-usage/1-configuration.md#publish-hook) the session thread asks it about
that streamid first and ends if the answer is not `200`, or if the publisher left or
shutdown began meanwhile: after accept, so libsrt's receiving thread never waits for it, and
before the claim. The streamid is then used as the key of a
shared per-stream state slot. In forward mode it is also copied onto the outgoing connection,
so one listener multiplexes many streams to distinct downstream streamids. A
second publisher on an already-active streamid is either rejected or takes over
a stale session; see
[duplicate publishers](../3-operations/1-reliability.md#duplicate-publishers).

A session that serves has no output: it sends each packet to the readers whose streamid is its
own, and ends without the retry and reconnect rules below.

## Forwarding and retry

In forward mode each session reads from the group socket and writes to its own downstream
connection. If the downstream is unreachable or rejects the publish, the session
retries with backoff in the background without dropping the encoder's input
connection; see [Reliability](../3-operations/1-reliability.md#downstream-retry).

With a publish hook, `output_service` asks before every attempt but the first, through an
`output_permission_t` that hides the hook from it. It asks on one turn of the session's loop
and connects on the next, so the session receives, and notices that it was closed, between
the two blocking calls.

## Stats collection

```text
status HTTP thread
        |
        v
copies in-memory session state
        |
        +--> never calls libsrt directly
        |
        v
JSON response

session threads
        |
        +--> sample srt_bstats() / srt_group_data() at most once per second
        |
        v
shared session state
```

A per-session sampler (`update_stream_srt_counters`, rate-limited to once per
second per session) reads libsrt's counters under its slot's sampling gate into a plain sample.
`telemetry_apply` then turns the sample into the stream's state under the stream
state's lock, and the status thread copies that state and writes the JSON from the
copy; in serve mode it copies the readers too, as the reader thread last sampled them. The sampler runs on the session thread itself, so the status thread
never touches libsrt, and the rules in the middle need no libsrt to be tested. Group-level `srt_bstats` leaves several fields empty for a
bonded group, which is why the status API reports some values per leg only and
derives the input latency from the legs; see the
[field notes](1-status-api.md).

## Logging

libsrt's log level is set to errors only, and a process-wide handler caps what
is left at 20 lines per second. See
[Reliability](../3-operations/1-reliability.md#log-volume) for why. A bonded leg
joining or leaving is logged by the stats sampler (see the
[status API](1-status-api.md)), at most 12 lines per stream per 30 s; a leg that
flaps faster than that is summarised once the window ends
(`Bonded leg events suppressed streamid=... count=N in the last 30 s`), so a bad link
cannot flood the journal the way the libsrt messages once did. A caller libsrt
rejects in the handshake is logged by `srt_log.c`: a listen callback
records the caller's address and streamid, and the libsrt log handler turns
libsrt's rejection error into one line, with a 10 lines per second window of
its own ([ADR 0018](../adr/0018-log-libsrts-rejected-handshakes-with-their-peer.md)). The
publish hook's host and port are logged, never its path or query. The
passphrase is never logged: the startup line shows the output URI with
`passphrase=<redacted>`, and a bad config reports the offending key and the
passphrase's length, not its value.

Every line is written in one write, so lines from two threads do not interleave,
and every control character in it but the final newline is written as `?`. A
streamid is chosen by whoever connects, and libsrt passes a newline or an escape
sequence in it through unchanged, so without this a caller could end a line and
write one that looks like the relay's own (found by a security scan, 2026-11-30).
