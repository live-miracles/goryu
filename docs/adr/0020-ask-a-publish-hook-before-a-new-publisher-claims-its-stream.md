# Ask a publish hook before a new publisher claims its stream

Goryu accepted any streamid from a caller that passed the passphrase. When the downstream refused that stream, the publisher still looked connected while Goryu retried the output, and it held a session. The optional `publish_hook` in `goryu.json` names an HTTP endpoint of the operator's. Each new session sends it the streamid and the publisher's address, and goes on only if the reply's status is `200`.

The session thread asks, after accept and before the claim, with one attempt and 2 s in total for connect, send and reply. A publisher is refused on any other outcome, including a hook that is down. The hook's host is resolved once at startup, like `output_host`, because a DNS lookup per connection has no bounded time.

## Considered options

- **A file of allowed streamids.** Goryu would have to define a matching rule for every streamid form (`#!::r=...`, `publish:...`, `app/stream`, a bare key), and keys that change while it runs need a reload. A hook leaves the meaning of a streamid with the operator, who already has the keys.
- **Asking in libsrt's listen callback**, which can reject inside the handshake. It runs on libsrt's receiving thread, so one slow reply would stall every stream on the port, and it runs before the passphrase is checked, so strangers could trigger requests.
- **Asking after the claim.** A publisher the hook would refuse could then wait as a duplicate, or close a stale session and take its place, before it was refused.
- **Letting the publisher in when the hook cannot be asked.** The check would stop working exactly when nobody is watching it, and a caller who can overload the hook could switch it off. A new publisher has no stream to lose, and an encoder reconnects by itself.
- **Reading the body**, as SRS does with `{"code": 0}`. It would need a JSON reader for text from outside and a rule for one server's convention; the status is enough.
- **TLS, redirects and credentials in the URL.** Each adds code and states to bound, and the hook is meant for the same host or a private network.

## Consequences

The hook becomes a dependency of every new publish: while it is down, an encoder that reconnects is refused, though running streams go on. A `200` with a refusal in its body is an acceptance, which the configuration page warns about. The URL may hold a token, so only its host and port are ever logged. The check happens once per publisher, so a key revoked later does not end a running stream. If the hook's address changes, Goryu needs a restart.
