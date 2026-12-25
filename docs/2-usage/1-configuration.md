# Configuration

## Command line

```text
goryu <config.json>
goryu --version
```

Everything is set in the config file. Any other number of arguments prints the usage text and
exits with status 1.

## goryu.json

```json
{
  "input_host": "0.0.0.0",
  "input_port": 10081,
  "output_host": "127.0.0.1",
  "output_port": 10080,
  "status_port": 8081,
  "passphrase": "secret-value"
}
```

| Field | Meaning |
|---|---|
| `input_host` | Interface the SRT listener binds to (an IPv4 address; `0.0.0.0` for all) |
| `input_port` | UDP port encoders connect to, bonded or plain |
| `output_host` | Downstream SRT server host |
| `output_port` | Downstream SRT server port |
| `status_port` | TCP port of the [status API](../4-reference/1-status-api.md), bound to `127.0.0.1` only |
| `passphrase` | SRT passphrase for the input, and for the output unless `output_passphrase` is set; 10 to 79 characters; `""` disables encryption |
| `output_passphrase` | Optional. The passphrase for the downstream connection only: `""` for a downstream without encryption, or a different passphrase. Left out, the output uses `passphrase` |
| `publish_hook` | Optional. An `http://` URL that Goryu asks about every new publisher, and again before a downstream reconnect; see [Publish hook](#publish-hook). `""` or left out: no check |
| `reader_port` | Optional. Serve the streams to SRT readers on this UDP port of `127.0.0.1` instead of forwarding them; see [Serving readers](#serving-readers) |

With `0.0.0.0` on a host that has several addresses, encoders must use the one the host
answers from (the source address of its route to the encoder). libsrt replies from that address
whichever one was called, and the caller ignores the reply, so the connection times out. Legs of
one bond aimed at different addresses of the server have the same problem.

The first six fields are required, except that `reader_port` replaces `output_host` and
`output_port`. The ports
must be whole numbers from 1 to 65535, each passphrase must be empty or 10 to 79
characters and `publish_hook` must be empty or an `http://` URL.
Anything else makes
Goryu exit at startup with `Bad config file <path>: <reason>` and a non-zero
status, where the reason names the key or the byte where the file stopped making
sense (never a value). The file is a flat JSON object read by a small scanner
([why](../adr/0012-goryu-json-is-read-by-a-strict-scanner.md)), so keep it to these
keys and no comments:

A host name that does not resolve stops Goryu too, with `getaddrinfo failed for output
<host>:<port>: <reason>` (or `publish_hook`, or `input`).

- A duplicate key, a nested object or array, a missing or trailing comma, or text
  after the closing brace is refused.
- A key Goryu does not know is ignored, with a log line naming the first one
  (`Config file <path>: ignoring 1 unknown key(s), the first is "outpt_passphrase";
  check the spelling`). It is not refused so that a config with an extra key still
  starts, but a misspelled `output_passphrase` would otherwise change what the relay
  does without a word.
- In a string only the escapes `\"`, `\\` and `\/` are understood; any other is refused.

The input listener runs `transtype=live` with `latency=240` ms and
group connections enabled, and the downstream connection is a caller with
`transtype=live` and `latency=200` ms. The negotiated values are reported in the
status API.

A publisher's packets are passed on as they are, up to libsrt's live-mode limit of 1456 bytes.

## Serving readers

One Goryu process either forwards every stream to a downstream or serves it to local
readers. To serve, set `reader_port` and leave the output keys out:

```json
{
  "input_host": "0.0.0.0",
  "input_port": 10081,
  "reader_port": 10008,
  "status_port": 8081,
  "passphrase": "secret-value"
}
```

A reader is an SRT caller on this host whose streamid is that of the publisher it wants:

```bash
ffmpeg -i "srt://127.0.0.1:10008?mode=caller&transtype=live&streamid=camera1/main" ...
```

- It gets the stream from the moment it connects, and can connect before the publisher does.
  How long it may wait, and what happens to a slow one, is in
  [Reliability](../3-operations/1-reliability.md#readers).
- The port is always bound to `127.0.0.1`, which is the only access control: readers use no
  passphrase (one that sends a passphrase is refused), and the publish hook is not asked about
  them. The publisher port takes no readers and the reader port no publishers.
- A streamid is required on both sides. A reader without one is refused, and so is a publisher
  (`Publisher refused ... reason=no_streamid`): no reader could ask for its stream.
- `reader_port` together with `output_host`, `output_port` or `output_passphrase`, neither of
  the two modes, or a `reader_port` equal to `input_port` stops Goryu at startup with an error
  that names the keys.
- [100 readers on one stream](../3-operations/1-reliability.md#how-many-readers) is what is
  tested.
- The streamids are compared byte for byte. A reader of `#!::r=live/cam,m=publish` sends exactly
  that: with `m=request` it waits for a publisher that never comes.
- The latency between Goryu and a reader is what the reader asks for (`SRTO_LATENCY`), and 120 ms,
  libsrt's default, if it asks for nothing.
- The status API [lists the readers](../4-reference/1-status-api.md#serve-mode).

[ADR 0021](../adr/0021-serve-readers-as-an-alternative-to-forwarding.md) has the reasons.

## Streamid routing

Goryu does not interpret the `streamid`. It keys that stream's state on it and copies
it verbatim onto the downstream connection, or matches it with that of the readers. One listener can therefore serve many
logical streams, each landing on whatever the downstream does with that streamid (for
example, the downstream's publish hook checking it as a stream key) or going to its readers.

Without a [publish hook](#publish-hook) Goryu accepts any streamid from a caller that
passes the passphrase. If the downstream then refuses it, the encoder still looks
connected while Goryu retries the output.

Only one publisher per streamid is active at a time; see
[duplicate publishers](../3-operations/1-reliability.md#duplicate-publishers).

## Publish hook

To refuse a publisher by its streamid, with keys that can change while Goryu runs, give
Goryu an HTTP endpoint of yours to ask:

```json
"publish_hook": "http://127.0.0.1:9000/goryu/publish"
```

Before a new publisher gets its stream, Goryu sends one request and waits for the answer:

```http
POST /goryu/publish HTTP/1.1
Content-Type: application/json

{"streamid":"camera1/main","ip":"10.0.1.20"}
```

- `streamid` is what the publisher sent, in whatever form your encoders use
  (`#!::r=...`, `publish:...`, `app/stream`, a bare key). Goryu does not parse it. A
  streamid that is not valid UTF-8 is sent with its bytes unchanged, so a strict JSON parser
  may reject the request. It is `""` when the publisher set none.
- `ip` is the publisher's address; for a bonded publisher, that of the leg that
  connected first.

Goryu asks again, with the same request, before each time it **reconnects** a running stream
to the downstream:

| Reply | New publisher | Running stream, before a reconnect |
|---|---|---|
| `200` | allowed | reconnects |
| `403` | refused: disconnected, with a [log line](../3-operations/1-reliability.md#publish-hook) | ends: the publisher is disconnected |
| any other status, a reply that is not HTTP, no connection, or no reply in time (2 s for a new publisher, 1 s before a reconnect) | refused in the same way | reconnects, with a [log line](../3-operations/1-reliability.md#before-a-reconnect) |

- **Only the status counts.** The body is ignored, so a hook in the style of SRS that
  replies `200` with `{"code": 403}` **allows** the publisher. Reply `403` to refuse.
- **Revoking a key does not end a healthy stream.** Nothing is asked while the downstream is
  connected. Once the downstream drops the stream, a `403` ends it instead of Goryu retrying.
- Use `403` for a refusal and nothing else: any other status refuses a new publisher too, but
  lets a running stream go on.
- The hook must be running for anyone to start publishing. See
  [Reliability](../3-operations/1-reliability.md#publish-hook) for what happens when it is not.
- The URL is `http://host[:port][/path][?query]`; the port defaults to 80. There is no
  TLS, no redirect is followed, and `user:password@` is refused. The host may be a name or
  an IPv4 address and is looked up once, at startup, so restart Goryu if its address
  changes. A path or query may carry a token: Goryu logs only the host and port.
- Streamids travel to the hook unencrypted, so keep it on the same host or a private
  network.

A streamid is not a second password: SRT sends it unencrypted in the handshake. The hook
limits what a caller who has the [passphrase](#passphrase) can publish.
[ADR 0020](../adr/0020-ask-a-publish-hook-before-a-new-publisher-claims-its-stream.md)
has the reasons.

## Passphrase

When `passphrase` is set, Goryu sets `SRTO_PASSPHRASE` on the input listener and
leaves validation to libsrt's normal encrypted handshake. Encoders must use the same
passphrase. By default the output connection uses it too, so the downstream server
needs the same one. To run unencrypted end to end, use `""`.

The passphrase is also the only thing that keeps strangers out: a caller without it
is refused in the handshake and never gets a session. With `""`, anyone who can reach
the input port can publish and hold sessions until the table's 256 are full, so leave
it empty only where a firewall or a private network limits who can reach the port.

### Destination passphrase

The downstream server does not have to share the encoder's passphrase. Add
`output_passphrase` to give the output connection its own:

| `passphrase` | `output_passphrase` | Encoders to Goryu | Goryu to the downstream |
|---|---|---|---|
| `"A..."` | left out | encrypted with A | encrypted with A |
| `"A..."` | `""` | encrypted with A | **not encrypted** |
| `"A..."` | `"B..."` | encrypted with A | encrypted with B |
| `""` | `"B..."` | not encrypted | encrypted with B |

The usual case is a downstream on the same host or a trusted network that does not
use a passphrase, while the encoders cross the internet. Leaving the key out keeps
the earlier behavior, so existing configs are unchanged. An empty `output_passphrase`
is deliberate and does not fall back to `passphrase`: if the downstream still requires
one, the connection is refused and retried like any rejecting downstream (see
[Reliability](../3-operations/1-reliability.md#downstream-retry)).

libsrt accepts only 10 to 79 bytes. Goryu checks the length at startup and
refuses to run otherwise, and every other SRT option it applies is checked the same
way, so a refused option stops the relay instead of being ignored (the
[reason](../3-operations/1-reliability.md#refused-srt-options)). The passphrase is
not written to the log; see [Architecture](../4-reference/2-architecture.md#logging).

A caller with a wrong or missing passphrase is rejected by libsrt during the
handshake, before Goryu is handed a connection. Goryu logs one line with the
caller's address for each, which a tool such as fail2ban can act on. See
[rejected handshakes](../3-operations/1-reliability.md#rejected-handshakes).
