# Ask a publish hook before a new publisher claims its stream

Goryu accepted any streamid from a caller that passed the passphrase. When the downstream refused that stream, the publisher still looked connected while Goryu retried the output, and it held a session. The optional `publish_hook` in `goryu.json` names an HTTP endpoint of the operator's. Each new session sends it the streamid and the publisher's address, and goes on only if the reply's status is `200`.

The session thread asks, after accept and before the claim, with one attempt and 2 s in total for connect, send and reply. A publisher is refused on any other outcome, including a hook that is down. The hook's host is resolved once at startup, like `output_host`, because a DNS lookup per connection has no bounded time.

A running session asks again before each downstream reconnect, with 1 s in total, and there only a `403` refuses: it ends the session. Every other outcome, a hook that is down included, reconnects as if there were no hook. Without this a key revoked while its stream was up left the encoder connected, looking healthy, while Goryu retried a downstream that refused it for as long as the encoder sent.

The two failure rules differ because the two sides have different things to lose. A new publisher has no stream yet and its encoder retries by itself, so a hook that cannot be asked refuses it. A running stream is on air, and the hook and the downstream are often the same server restarting, so a hook that cannot be asked must not end it; only an explicit refusal does.

## Considered options

- **A file of allowed streamids.** Goryu would have to define a matching rule for every streamid form (`#!::r=...`, `publish:...`, `app/stream`, a bare key), and keys that change while it runs need a reload. A hook leaves the meaning of a streamid with the operator, who already has the keys.
- **Asking in libsrt's listen callback**, which can reject inside the handshake. It runs on libsrt's receiving thread, so one slow reply would stall every stream on the port, and it runs before the passphrase is checked, so strangers could trigger requests.
- **Asking after the claim.** A publisher the hook would refuse could then wait as a duplicate, or close a stale session and take its place, before it was refused.
- **Letting the publisher in when the hook cannot be asked.** The check would stop working exactly when nobody is watching it, and a caller who can overload the hook could switch it off. A new publisher has no stream to lose, and an encoder reconnects by itself.
- **Polling the hook while the output is connected**, so that revoking a key ends a healthy stream. It needs a timer and one request per stream per interval forever, and whoever revokes a key can also drop the stream at the downstream.
- **The same 2 s before a reconnect.** The session does not read its input while it asks, nor during the connect, which takes up to 3 s, and a duplicate may take over a stream after 5 s without input (ADR 0005). 2 s would reach that limit.
- **Connecting right after the answer.** libsrt checks its 3 s connect timeout only once a second, so a downstream that answers half a handshake can take nearly 4 s, and a session closed during the question would still open a socket that nothing closes. So the output asks on one turn of the session's loop and connects on the next, after a receive.
- **Reading the body**, as SRS does with `{"code": 0}`. It would need a JSON reader for text from outside and a rule for one server's convention; the status is enough.
- **TLS, redirects and credentials in the URL.** Each adds code and states to bound, and the hook is meant for the same host or a private network.

## Consequences

The hook becomes a dependency of every new publish: while it is down, an encoder that reconnects is refused, though running streams go on. A `200` with a refusal in its body is an acceptance, which the configuration page warns about. The URL may hold a token, so only its host and port are ever logged. Nothing is asked while the downstream is connected, so a key revoked later ends a running stream only once the downstream has dropped it. If the hook's address changes, Goryu needs a restart.
