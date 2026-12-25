# Goryu

Goryu accepts a publisher's SRT connection, bonded or plain, on one listener and passes on one clean MPEG-TS stream: it either forwards it to a downstream SRT server under the same streamid, or serves it to readers on its own host. It exists because most SRT servers cannot accept a bonded group.

## Language

### Streams and sessions

**Publisher**:
The SRT caller that sends a stream to Goryu, over one plain connection or a bonded group. It is usually an encoder, and the docs use "encoder" for the same thing; "publisher" is the role, and the word in the log lines.
_Avoid_: sender, source

**Streamid**:
The label a publisher sets on its connection. Goryu uses it to identify the stream. In forward mode it copies it onto the output; in serve mode a reader sets the same one to ask for the stream.
_Avoid_: stream name, path

**Stream**:
One publication, identified by its streamid. At most one stream per streamid is active at a time, and each appears as one entry in the status API.
_Avoid_: channel, feed

**Publisher port**:
The SRT port that publishers connect to, bonded or plain. Every relay has one.
_Avoid_: the listener, input port

**Session**:
One accepted publisher connection in Goryu, from accept until it ends. A session with a streamid holds that stream; a session with an empty streamid has no stream (it is still forwarded, and in serve mode it is refused), and a refused publisher or a rejected duplicate never gets one.
_Avoid_: connection, client, worker

**Slot**:
A session's place in the session table, from accept until it releases it. The tracker keeps its sockets and the streamid it holds there, and the stream state keeps its telemetry at the same index. A slot holds at most one stream.

**Input**:
A session's side facing the publisher: one plain connection or one bonded group.

**Output**:
A session's connection to the downstream, made under the same streamid as the input. In serve mode a session has none.

**Downstream**:
The SRT server a session's output connects to. A reader is not one: it connects to Goryu.
_Avoid_: destination, upstream, sink

**Forward mode**:
Goryu sends every stream to a downstream. A process is in this mode or in serve mode, never both.

**Serve mode**:
Goryu hands its streams to readers instead of a downstream. Set with `reader_port`.

**Reader**:
A local SRT caller that pulls one stream from Goryu in serve mode, by its streamid. It is **waiting** while its stream has no publisher. A program that opens three connections is three readers.
_Avoid_: player, puller, client, subscriber

**Reader port**:
The SRT port that readers connect to in serve mode, on loopback only. It accepts no groups.
_Avoid_: the listener, output port

**Too slow**:
Describes a reader that keeps losing packets because it does not take them in time. After 10 s of it the reader is closed; see [ADR 0021](docs/adr/0021-serve-readers-as-an-alternative-to-forwarding.md).

### Bonding

**Bonded input**:
An input where the publisher connects two or more redundant legs as one group. A group with a single leg connected is still bonded.

**Plain input**:
An input where the publisher uses one ordinary SRT connection, without legs.
_Avoid_: single-link, non-bonded

**Group**:
The SRT socket group that carries a bonded input. Goryu reads one deduplicated MPEG-TS stream from it, not one per leg.
_Avoid_: bundle

**Leg**:
One link of a group.
_Avoid_: path, member

**Broadcast group**:
A group where every leg carries the whole stream.

**Main/backup group**:
A group where one leg carries the stream and the others stand by.
_Avoid_: failover group

### Duplicate publishers

**Duplicate publisher**:
A publisher that connects with a streamid that already has an active stream.

**Stale**:
Describes a stream whose input has been silent for 5 seconds.

**Takeover**:
A duplicate publisher replacing a stale stream's session. If the stream is not stale, the duplicate is rejected instead.
_Avoid_: hijack, failover

### Surroundings

**Rejected handshake**:
A caller libsrt turned away during the handshake, before Goryu is handed a connection (a wrong or missing passphrase), so it never becomes a session. Goryu writes one log line for it with the caller's address; see [ADR 0018](docs/adr/0018-log-libsrts-rejected-handshakes-with-their-peer.md). Not a rejected duplicate publisher, which completes the handshake and is closed afterwards.

**Publish hook**:
The operator's HTTP endpoint that Goryu asks whether a publisher may use a streamid, before the publisher claims it and again before a running session reconnects its downstream. Many downstream servers have one of their own (such as SRS's `on_publish`); that one is always "the downstream's publish hook".
_Avoid_: auth hook, webhook, callback

**Refused publisher**:
A new publisher the publish hook did not allow, or could not be asked about. Its session ends without a stream. A running session is not one: before a reconnect only a `403` ends it (`reason=hook_refused`), and a hook that cannot be asked lets it go on. Nor is a refused publisher a rejected duplicate, which loses to an active stream, or a rejected handshake, which never becomes a session.

**Status API**:
The loopback-only JSON endpoint that reports every active stream, its legs, and its output or its readers.

**Bunryu**:
The media server product that runs Goryu as its bonded-SRT ingress, generates `goryu.json` and polls the status API.
