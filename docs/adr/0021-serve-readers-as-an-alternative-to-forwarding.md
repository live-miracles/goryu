# Serve readers from Goryu itself, as an alternative to forwarding

Where the programs that need a stream run on Goryu's own host, forwarding to an SRT server they then read from adds a second SRT hop: about 200 ms, more CPU, and failures of its own, such as a downstream that refuses a stream Goryu holds, or accepts one and serves it to nobody. So Goryu can hand its streams to readers itself. One process does one or the other: `reader_port` selects serving, `output_host` and `output_port` select forwarding, and a config with both or neither is refused at startup.

A reader is an SRT caller on a second listener, and its streamid is that of the publisher it wants. The publisher's session thread sends every packet to each of its readers with a non-blocking send, so libsrt's send buffer is that reader's queue and there is no thread or queue per reader. One reader thread, for the whole process, accepts readers, applies the limits and closes them. Readers outlive their publisher by up to 10 s, so an encoder that reconnects, or takes over a stale stream, is served to the readers already there.

The reader port is always bound to `127.0.0.1`, and that is the only access control: no passphrase and no publish hook, as for the status API ([ADR 0013](0013-status-api-is-loopback-only-and-unauthenticated.md)). A process on the host can already read the streamids from the status API and the log. A passphrase would have to be shared with every program that reads on the host and would encrypt loopback traffic once per reader. Reading from another host is out of scope, not left open.

## When a reader is too slow

A reader is closed after 10 s of being too slow, SRS's limit. The plan was to call it too slow while its send buffer is full. With libsrt's too-late drop on, which is the default, that state almost never occurs: what has waited for over a second is dropped, and the buffer holds 8192 packets, more than a second of anything up to about 80 Mbit/s. A reader that stopped reading would have stayed forever.

So a reader is too slow while it keeps losing packets: each reading of its counters, once a second, found new drops, or sends refused because the buffer was full (which happens to a reader that turned the dropping off). One reading without a loss starts the 10 s again.

## Considered options

- **Both modes in one process**, or a mode per stream. A stream would have two kinds of output with different retry, status and shutdown rules, and nobody needs it: whoever reads from Goryu does not need the downstream.
- **A thread and a queue per reader.** It is the usual design, but it doubles the buffering libsrt does anyway, and 512 readers would need 512 threads and a rule for a full queue. A non-blocking send already cannot hold up the publisher or another reader.
- **Closing a failed reader in the session thread that noticed.** `srt_close` can take long, and two threads would then close readers. The session only marks the reader, and the reader thread closes it.
- **Readers on the publisher port**, told apart by a mode in the streamid, as SRS does. Goryu would have to parse streamids, which it does nowhere, and readers would share the port that is open to the internet, its passphrase and its 256 places. A separate port also lets the loopback address do the access control.
- **Starting a reader at the last keyframe.** Goryu would have to parse MPEG-TS and keep a group of pictures per stream. A reader starts at the live point, as with SRS's SRT.
- **Closing slow readers one at a time**, so that an overload costs some readers and not all of them. When the sending thread is overloaded every reader loses packets, so all of them reach the 10 s together and are closed together. Closing a few at a time would help only if they stayed away: one that reconnects brings its load back with a new 10 s, while the others go on losing packets. Goryu also cannot tell which reader is slow itself and which suffers from the overload, so it could close a good one and keep a frozen one. This was reasoned, not tried.
- **A configurable limit on readers.** The right number depends on the bitrate, the packet size and the CPU, so it is easily set wrong, and a hot CPU changes it.

## Consequences

- libsrt sends everything that leaves one UDP port from one thread, and all readers are on one port. That thread is the ceiling of serve mode, for all streams of the process together, and past it every reader loses packets, not only the last one to join. Goryu does not limit readers by load; [Reliability](../3-operations/1-reliability.md#how-many-readers) has what was measured. More than that needs a second process, or more than one reader port.
- Each reader's buffer is libsrt's and grows with what waits in it, so memory follows the number of readers and how far they fall behind, up to 8192 packets each.
- Any local process can read any stream. Do not run Goryu in this mode on a host with users who should not see the streams.
