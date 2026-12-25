# Introduction

Goryu is a tiny standalone SRT server that supports bonding. It listens on one SRT port,
accepts the encoder's connection, and passes the MPEG-TS payload on in one of two ways:

- **Serve mode:** to [readers](../2-usage/1-configuration.md#serving-readers), SRT callers on the
  same host that ask for a stream by its `streamid`. It saves the second SRT hop when the
  programs that use the stream run next to Goryu.
- **Forward mode** (relay): to a downstream SRT server, copying the caller's `streamid` onto the
  outgoing connection.

It exists because SRT _bonding_ (one stream sent over several links at once)
is implemented in libsrt as a socket group, and most SRT servers cannot accept a
group. Goryu terminates the group, so whatever is behind it only ever sees an
ordinary single SRT connection.

## Bonded and plain input

The listener is bound with `SRTO_GROUPCONNECT=1`, so it accepts both kinds of
caller:

- **Bonded.** The encoder connects two or more redundant legs (for example two
  NICs or uplinks) as one socket group, either a broadcast group (every leg carries
  the whole stream) or a main/backup group (one leg carries it, the others stand
  by); the encoder chooses. libsrt merges and deduplicates the legs
  before Goryu reads anything, so Goryu always reads one clean stream per group.
  A group with a single leg connected is still bonded.
- **Plain.** A caller using one ordinary SRT socket is accepted by the same
  listener and handled by the same session code, just without legs.

The [status API](../4-reference/1-status-api.md) reports which one a stream is
(`input.bonded`) and, for a plain input, the encoder's address (`input.peer`).

## Data path

```text
        encoder / publisher

   leg A: SRT caller + streamid
   leg B: SRT caller + same streamid
              |
              v
   +-----------------------------+
   | goryu listener              |
   | SRTO_GROUPCONNECT=1         |
   +-----------------------------+
              |
              | SRT group socket
              | libsrt merges and deduplicates legs
              v
   +-----------------------------+
   | session thread per streamid |
   | reads one MPEG-TS payload   |
   +-----------------------------+
              |
              +----> forward mode: srt:// output, same streamid
              |
              +----> serve mode: every reader of that streamid
```

## With Bunryu

[Bunryu](https://github.com/live-miracles/bunryu) runs Goryu as a shared relay
in front of SRS: encoders publish bonded SRT to Goryu's port (`10081`), and
Goryu forwards each stream to SRS's SRT port (`10080`). Bunryu generates
`goryu.json` and polls the status API for per-leg telemetry. Bunryu does not use
the optional [`output_passphrase`](../2-usage/1-configuration.md#destination-passphrase):
the SRS it forwards to shares the one passphrase, and Bunryu's installer rewrites
`goryu.json` from its own copy on every update, so a key added by hand would be lost.

## Limits

| Limit | Value |
|---|---:|
| Session table entries | 256 |
| Listen backlog | 64 |
| [Readers](../3-operations/1-reliability.md#readers), over all streams (serve mode; [100 on one stream](../3-operations/1-reliability.md#how-many-readers) is what is tested) | 512 |
| Time a reader may wait for a publisher, and time it may be too slow | 10 s each |
| Time a connected publisher may send nothing before it is closed | 10 s |
| Time a status API client gets to send its request, and again to take the reply | 2 s each |
| Time the [publish hook](../2-usage/1-configuration.md#publish-hook) gets to answer about a new publisher, connection included | 2 s |
| Time it gets before a downstream [reconnect](../3-operations/1-reliability.md#before-a-reconnect) of a running stream | 1 s |
| Input listener address family | IPv4 |

Goryu does not decode, transcode, or buffer beyond SRT's own buffers, so CPU use is low
and scales with the total bitrate, in serve mode with that of all readers together.
