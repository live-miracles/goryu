# Reliability

Goryu sits in front of a live ingest path, so it is built to keep running
through bad networks, a downstream that is down, and misbehaving encoders. Every
mechanism below is bounded.

## Downstream retry

If the downstream SRT server is unreachable, or rejects the publish, the session
retries in the background with backoff: 1, 2, 4, 8, then 16 seconds, staying at
16 s thereafter. The encoder's input connection is kept open while it retries, unless the
[publish hook](#before-a-reconnect) answers `403` when Goryu asks again before a reconnect.
The connect attempt itself times out after 3 s.

The same backoff applies when the connection succeeds but the first send fails.
That is what a downstream looks like when it accepts the SRT handshake and then
rejects the stream afterwards, for example the downstream's publish hook refusing an
unauthorized stream key. Without backoff that case reconnected every 10 to 40 ms
indefinitely in production.

The retry count is cleared only after the downstream connection has stayed up for
10 s. Neither a successful connect nor packets sent show the downstream is healthy:
libsrt takes packets into its send buffer before the downstream's rejection
arrives, so clearing the count on either made that case retry after 1 s, forever,
instead of backing off. It also means `retryFailures` can stay above 0 for up to
10 s after a downstream recovers.

When libsrt reports a reject reason, it is included in that stream's
`lastError`, and the retry count is `retryFailures` in the
[status API](../4-reference/1-status-api.md).

## Duplicate publishers

A second connection with a streamid that is already active waits up to 6 s:

- if the existing session's input has been silent for 5 s, it is treated as
  stale, force-closed (only that session), and the new publisher takes over
  (`Duplicate publisher takeover for stale streamid=...`);
- otherwise the new connection is rejected
  (`Duplicate publisher rejected for active streamid=...`).

This lets an encoder that crashed and reconnected recover quickly, without
letting a second encoder hijack a stream that is still flowing. The wait is a second longer
than the stale limit, so an encoder that reconnects right after a crash outlasts its own old
session.

## Publish hook

With [`publish_hook`](../2-usage/1-configuration.md#publish-hook) set, every new publisher
waits for the hook's answer before it claims its streamid, so a refused one never waits as
a duplicate and never takes over a stale stream.

The question has 2 s in total for the connection, the request and the reply, and is asked
once. The session holds one of the 256 table entries while it waits, and shutdown waits
for the session, so the limit is short; an encoder reconnects by itself anyway. Each
session asks from its own thread, so a slow hook delays no other stream.

A publisher that was allowed but disconnected while the question was pending ends there,
without claiming the stream or connecting downstream, and so does one whose answer comes
after shutdown began:

```
Publisher dropped after the publish hook answered peer=10.0.1.20:51234 reason=input_disconnected streamid=camera1/main
```

`reason` is `input_disconnected` or `shutdown`. Only a disconnect the relay has noticed
counts: a link that just went dead is noticed after SRT's idle timeout of 5 s.

**When the hook is down or does not answer, new publishers are refused** and running
streams go on, also through a [downstream reconnect](#before-a-reconnect). An encoder that drops while the hook is down cannot come back
until the hook does, so run it as carefully as Goryu itself.

At startup the log says `Publish hook on: asking <host>:<port> about each new publisher`,
or `Publish hook off`. A refusal is one line:

```
Publisher refused peer=10.0.1.20:51234 reason=hook_refused status=403 streamid=camera1/main
Publisher refused peer=10.0.1.20:51234 reason=hook_failed error="connect: Connection refused" streamid=camera1/main
```

- `reason=hook_refused`: the hook answered, with `status`.
- `reason=hook_failed`: there was no answer to go by, and `error` says why
  (`timed out waiting for the reply`, `the reply is not HTTP/1.x`, ...).
- At most 12 such lines per 30 s for the whole process, since a refused encoder may
  reconnect in a loop, then `Publisher refused: N more suppressed in the last 30 s (rate
  limit)` when the window ends.

A refused publisher does not appear in the status API: it never had a stream. The hook's
path and query are never logged.

### Before a reconnect

A running session asks the hook again before each attempt to reconnect its downstream (not
before its first connect, which the check above covers). Without this, a key revoked while
its stream was up left the encoder looking healthy, while Goryu retried a downstream that
refused it every 16 s for as long as the encoder sent.

- `403` ends the session and disconnects the publisher:
  `Connection closed ... reason=hook_refused`.
- Anything else reconnects as usual. A broken or restarting hook must not end a live
  stream, so here the rule is the opposite of the one for a new publisher. Unless the answer
  was `200` it is logged:

```
Publish hook failed, reconnecting anyway peer=10.0.1.20:51234 error="connect: Connection refused" streamid=camera1/main
Publish hook failed, reconnecting anyway peer=10.0.1.20:51234 status=500 streamid=camera1/main
```

At most 12 such lines per 30 s for the whole process, then `Publish hook failed: N more
suppressed in the last 30 s (rate limit)`.

The [retry backoff](#downstream-retry) paces the questions, one per attempt, and nothing is
asked while the downstream is connected. **Revoking a key therefore does not end a healthy
stream**: the downstream has to drop it first.

This question has 1 s, not 2 s. The session does not read its input while it asks, nor while
it connects (up to 3 s), and a [duplicate publisher](#duplicate-publishers) may take over a
stream whose input has been silent for 5 s. With 2 s the two add up to that limit; with a
2.5 s question directly followed by the connect, a test duplicate did take over a flowing
stream. The session also reads its input between the question and the connect, which starts
the 5 s again and lets a session that was closed meanwhile end without connecting.

## Readers

With a [`reader_port`](../2-usage/1-configuration.md#serving-readers) the publisher's session
sends each packet to all readers of its stream, without waiting for any of them. Each reader has
libsrt's send buffer as its queue, so a slow one loses its own packets and nobody else's.

- **Waiting.** A reader stays up to 10 s without a publisher, both when it connects first and
  when its publisher goes away. The next publisher of the stream, whether it reconnected or
  [took over](#duplicate-publishers) a stale one, is served to the readers already there. The
  10 s start when the publisher's session ends, not when it falls [silent](#silent-publishers).
- **Too slow.** libsrt drops what has waited in a reader's send buffer for over a second (or
  the reader's latency, if longer). A reader that loses packets that way without a pause for
  10 s is closed. The buffer holds 8192 packets, more than a second of anything up to about
  80 Mbit/s in packets of 1316 bytes, so it runs out of room only for a reader that turned the dropping off
  (`tlpktdrop=0`); that counts as losing packets too.
- **Frozen.** A reader process that is stopped answers nothing, and libsrt drops the connection
  after 5 s (`reason=disconnected`). One that runs but no longer reads first fills its own
  receive buffer (8192 packets by default, about 9 s at 10 Mbit/s) and only then becomes too slow,
  so at that rate it is closed after about 20 s. One that starts to read again sooner has a gap, and
  if the gap is longer than its receive buffer its own libsrt drops the connection: it has to
  reconnect.
- **Limit.** 512 readers in total, in a table of their own, so they never take a publisher's
  place. One more is accepted and closed at once.

```
Reader joined peer=127.0.0.1:40112 publisher=yes streamid=camera1/main
Reader closed peer=127.0.0.1:40112 reason=too_slow duration_ms=13040 packets_queued=7805 packets_dropped=7060 streamid=camera1/main
Reader refused peer=127.0.0.1:40113 reason=limit streamid=camera1/main
```

- `publisher=no`: the reader is waiting.
- `reason` of a closed reader: `disconnected` (it left, or was not heard from for 5 s),
  `no_publisher` (the 10 s are over), `too_slow`, `send_failed` (with libsrt's `error`) or
  `shutdown`. `packets_queued` were handed to libsrt; `packets_dropped` were lost to this reader,
  read once a second, so the last second may be missing.
- `reason` of a refused one: `limit` or `no_streamid`. A caller turned away in the handshake,
  such as one that connects as a socket group, is logged as a
  [rejected handshake](#rejected-handshakes) instead.
- At most 100 lines of each of the three kinds per 10 s, then
  `Reader closed: N more suppressed in the last 10 s (rate limit)`: enough for the 100 readers
  of one stream to be named when they lose it together.

The limits are checked twice a second, so a reader is closed up to a second or two after them.
While a reader is attached, the [status API](../4-reference/1-status-api.md#serve-mode) shows
what it was sent and what it lost.

### How many readers

**100 readers on one stream is what is tested.** The
[load test](../4-reference/3-development.md#tests) serves a 10 Mbit/s stream to 99 healthy
readers and a frozen one, while 2000 more come and go and the publisher
reconnects or is taken over nine times. On a laptop (Intel i5-10210U, 8 threads), with bonded and
with plain input:

| | |
|---|---|
| Lost by the healthy readers | nothing while the CPU kept its speed, see below |
| CPU of Goryu | 1.4 cores on average, 1.55 in the busiest second |
| Memory | about 100 MB, and 255 MB at most after a takeover; it then stays level |
| Threads | 10 to 14, whatever the number of readers |

- **The limit is the total rate, not the 512 places.** libsrt sends to all readers, of all
  streams, from one thread. On that laptop it was busy at about 1.2 Gbit/s in total (120 readers
  at 10 Mbit/s); at 1.6 Gbit/s every reader of every stream lost packets. Smaller packets
  than the usual 1316 bytes lower the limit, since the cost is per packet. Watch that thread
  (`SRT:SndQ` in `top -H`) before you go beyond what is tested.
- **A faster core raises it.** On a server CPU, 200 readers at 10 Mbit/s lost nothing and 225 all lost
  packets; see [Benchmarks](../4-reference/4-benchmarks.md).
- **Past the limit all readers go, not only the last to join.** They share that thread, so all of
  them lose packets, and after 10 s all are closed as too slow. Closing only some would not help
  while closed readers reconnect
  ([ADR 0021](../adr/0021-serve-readers-as-an-alternative-to-forwarding.md#considered-options)).
  Stay below the limit, and watch `packetsDropped` in the status API.
- **A hot CPU lowers the limit.** The same test on that laptop, when heat had cut its clock
  from 3.4 to about 2.5 GHz, kept that thread at 90 to 100 % of a core. In one run every reader lost
  1.5 % of the packets, in others all of them fell behind and were closed as too slow. v4.0.0 did the
  same. So 1 Gbit/s has no margin on such a CPU: stay well below it on a machine that may
  throttle, or on a slower one.
- **Keep some CPU free.** When other programs take all of it, that thread is late and libsrt
  drops packets of every reader, far below the limit above. With 8 busy loops on 8 threads a
  stream to 51 readers at 10 Mbit/s lost hundreds of packets per reader when the loops ran in Goryu's
  own container, and none when they ran in another one. So run transcoders in a service or
  container of their own, not in Goryu's.
- **A takeover comes as a burst.** What the new publisher sent while it waited for the
  stream, up to 6 s, goes to the readers all at once. With about 100 readers at 10 Mbit/s,
  a burst of up to 2 s arrived whole or nearly so (at most 126 packets missing); of 4.5 s about 2 s was
  lost. The readers of another stream lost nothing. The burst also sets the memory: a
  reader's buffer keeps the size it reached, up to about 6 MB each in that case.

## Silent publishers

A publisher whose connection stays up but sends no packet for 10 s is closed
(`Connection closed ... reason=input_silent`), which frees its session and its
downstream connection. Before this, a caller that connected and sent nothing kept its
session for as long as libsrt's keepalives kept the connection up, so 256 of them
filled the session table and shut every encoder out (found by a security scan,
2026-11-30; a passphrase already keeps out callers without it), and a wedged
encoder held its stream until another publisher took it over.

10 s is SRS's default `peer_idle_timeout`: an SRS downstream drops a publisher that
sends nothing for that long anyway, so Goryu is never stricter than the server behind
it. It is also twice the 5 s stale test above, so a reconnecting encoder still takes
over a stale session first. A network outage is not affected: when nothing arrives
at all, libsrt itself drops the connection after 5 s, and the encoder reconnects as
before. The count starts at the session's first receive, so the wait to claim a
streamid is not counted.

## Clock steps

The waits and timers above (the retry backoff, the 10 s healthy period, the 5 s stale
test, the 10 s silence limit, the once-a-second sampling, the publish hook's 2 s and 1 s and the log windows) run on the monotonic clock, so
setting the system clock (an NTP step at boot, a VM resuming) does not delay a retry
by the length of the step or make a flowing stream look stale. The timestamps in the
[status API](../4-reference/1-status-api.md) (`startedAtMs`, `updatedAtMs`,
`lastPacketAt` and the like) are wall clock, so they do step with it.

Each session wakes from waiting for its input every 100 ms even
when the encoder sends nothing, then re-checks whether it was closed. Up to v3.2.1
it blocked until data arrived, and that made takeover impossible for a **bonded**
encoder: libsrt defers `srt_close()` on a group while another thread is receiving
on it, so the takeover was logged and the stale group was "closed", yet its session
kept running and the new publisher was rejected 5 s later, for as long as the stale
legs stayed connected (reproduced on v3.2.1 with a bonded caller that stays
connected and sends nothing). A plain socket was not affected. The wake-up also
refreshes the stream's counters, so a silent stream still shows legs joining and
leaving in the status API.

That limit also bounds a stall on a **bonded** input. libsrt 1.5.6 can miss that a
group's next packet is due, and then says so only when another packet arrives or
the receive is called again. While an encoder sends, that takes milliseconds. When it
pauses or stops, up to its latency's worth of packets can wait for it, about
100 ms. With the 1000 ms of v3.8.0 and earlier they came a second late, or were lost if
the encoder disconnected first. A plain input is not affected.

When a leg of a bonded input **closes**, Goryu still reads what that leg had brought, so a
main/backup group loses nothing when its main leg closes. Those packets come in steps of up to
100 ms, as above. Up to v4.0.0 they were lost, up to a second of them at 1000 ms of latency, and
the session used a whole core until libsrt had removed the leg: about 2 s, or a minute if the
encoder fell silent at that moment. The cause is libsrt's blocking receive, which skips a closed
leg yet is woken by it over and over. So Goryu receives from a group without blocking and waits
on an epoll of its own.

## Log volume

libsrt's own log level is set to errors only at startup, so its per-packet
diagnostics (for example receive-queue pressure warnings under sustained loss)
are never formatted. As a backstop, a custom handler caps libsrt's log output
at 20 lines per second for the whole process, regardless of level, and prints
one `srt: N more suppressed in the last 1 s (rate limit)` summary when it trims. The one exception is
the error that says libsrt rejected a handshake: the handler turns it into a
[rejected handshake](#rejected-handshakes) line before the cap, with its own limit.

This exists because a receive-queue backlog once produced about 35 log lines
per second for 16 minutes, which loaded a small host enough to starve
`systemd-journald` and take down its SSH and networking. The cap makes that
failure impossible for libsrt's lines, whatever triggers the next burst. Goryu's
own lines are not capped: they come once per connection or per downstream retry.
Callers that fail the handshake ([below](#rejected-handshakes)), publishers refused by
the [publish hook](#publish-hook), a hook that fails before a reconnect, errors on the publisher,
reader and status ports (3 lines a minute each), publishers that left before they were accepted
(3 a minute) and [readers](#readers) are the exceptions,
and have their own limits. Every limit counts what it left out in a line of that form, within
about a second of the window's end, and at shutdown.

## Refused SRT options

Every SRT option Goryu applies is checked, and a refusal stops the relay at
startup. An earlier version ignored libsrt's refusal of a too-short passphrase, so
a configured but invalid passphrase left the whole relay, input and output,
running without encryption and accepting callers that sent none.

The downstream connection's options are applied again on every connect, so a refusal
there cannot stop the relay: that connect fails with `output socket: libsrt rejected
option <name>` (the name, never the value), the stream's `lastError` says the same,
and the connect is retried with the usual [backoff](#downstream-retry). This includes
the streamid.

## Status endpoint

The status HTTP server runs on its own thread and binds to `127.0.0.1` only.
It never calls libsrt: it copies state that the session threads already
collected, so polling it adds no work to the forwarding path. Do not expose the
port; it reports encoder addresses, and it has no authentication: loopback is the
only access control ([why](../adr/0013-status-api-is-loopback-only-and-unauthenticated.md)).
Loopback does not stop a web page in a browser on the host, or one tunnelled to the
port, from reading it through DNS rebinding, so don't browse from the relay host and
close a tunnel to the status port when you are done
([the accepted risk](../adr/0013-status-api-is-loopback-only-and-unauthenticated.md#consequences)).

One thread serves it, one client at a time, and a client gets 2 s to send its
request and to take the reply. A client that connects and says nothing is dropped
with `Status client sent no request within 2 s, dropped` (at most 3 such lines per
minute, then a count). Before that limit a single idle local connection stopped the
endpoint, and `SIGTERM` did not stop the relay within 13 s, because shutdown joins
the status thread.

If the port is taken at startup, Goryu says `status bind :<port> failed: ...` and runs without
the status API: the streams matter more.

When the host leaves the relay no file descriptor for a client, the log and `lastError`
say `status accept(): Too many open files`. The endpoint tries again every 100 ms and
answers once one is free.

## Rejected handshakes

A caller with a wrong or missing passphrase is turned away inside libsrt's
handshake, before Goryu is handed a connection. Goryu still writes one line for it,
so you can block the address:

```
Rejected handshake peer=10.0.1.20:51234 reason=passphrase streamid=camera1/main
```

- `peer` is the caller's address and port, `streamid` what it asked for (empty if
  none, and cleaned like every log line: a control character or a byte that is not UTF-8 is
  written as `?`).
- `reason=passphrase`: the key exchange failed (a wrong passphrase).
  `reason=encryption`: one side encrypts and the other does not (a caller with no
  passphrase; also a caller that sends one to a Goryu whose `passphrase` is empty).
  `reason=group`: a caller connected to the [reader port](#readers) as a socket group.
  `reason=other`: libsrt rejected it for another reason, best effort: only
  rejections whose libsrt message says "rejecting" are logged, so some (for example
  an oversized streamid) leave only libsrt's own `srt[...]` error line. libsrt reports a wrong
  and an unexpected-missing key the same way, so they cannot be told apart.
- One connection attempt can log more than one line: libsrt handles each repeated
  handshake packet that arrives before the caller sees the rejection, so set
  fail2ban's `maxretry` with that in mind.
- Ban on `reason=passphrase` and `reason=encryption`, not `group` or `other`. The format is
  the interface; it will not change without a release note.
- At most 10 such lines per second for the whole process, then
  `Rejected handshake: N more suppressed in the last 1 s (rate limit)` when the
  window ends. A flood from many addresses can therefore leave some addresses
  unlogged; the lines that are written still name distinct callers one at a time,
  and a rule that bans on the first line is not affected. Restrict who can reach
  the UDP port at the edge when guessing is a real concern.
- If libsrt cannot install the listen callback at startup, Goryu logs
  `srt_listen_callback: ...` and exits.

A fail2ban filter for a systemd journal (`/etc/fail2ban/filter.d/goryu.conf`):

```
[Definition]
failregex = ^\s*\S+ goryu\[\d+\]: \[\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}\] Rejected handshake peer=<HOST>:\d+ reason=(?:passphrase|encryption) streamid=
journalmatch = _SYSTEMD_UNIT=goryu.service
```

Use `backend = systemd` in the jail. This assumes the service is named
`goryu.service` and its journal entries have the syslog identifier `goryu`;
adjust those names if your service uses different ones. For a plain log file
containing Goryu's timestamped output, use a file backend and this filter instead:

```
[Definition]
failregex = ^\W*Rejected handshake peer=<HOST>:\d+ reason=(passphrase|encryption) streamid=
```

Fail2ban's journal backend supplies the host and identifier before Goryu's own
timestamp; the file backend removes the timestamp before applying the expression.
Keep the `^` in either filter. The streamid is written by whoever connects and can contain text that
looks like a whole line; a caller libsrt rejects for another reason (`reason=other`)
needs no passphrase and could otherwise get any address banned. Only the start of the
line is Goryu's own.

Why the lines are matched in libsrt's error log and not logged from a callback:
[ADR 0018](../adr/0018-log-libsrts-rejected-handshakes-with-their-peer.md).
