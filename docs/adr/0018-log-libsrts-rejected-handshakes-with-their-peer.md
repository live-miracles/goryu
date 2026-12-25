# Log libsrt's rejected handshakes with their peer

A caller with a wrong or missing passphrase is rejected inside libsrt, and Goryu logged nothing with its address, so an operator could not ban it. Goryu now writes `Rejected handshake peer=<ip>:<port> reason=<passphrase|encryption|other> streamid=<id>` for each one that libsrt reports with the word "rejecting"; `other` is best effort. The line is the interface (for fail2ban and the like); there is no status API field.

libsrt 1.5.6 calls the listen callback before it checks the key, so the callback has the peer and streamid but cannot know the outcome. The outcome is only a libsrt error log line (cn area, tagged `@<socketid>:`) written on the same thread. The callback records the peer per thread and socket id, and the libsrt log handler matches the error line for that socket, writes one Goryu line and clears the record.

## Considered options

- **Raise libsrt's log level or enable an area at warning.** The "connection rejected" warning needs it, but `srt_resetlogfa` silences other areas' errors and warning level brings back the incident class of [ADR 0007](0007-cap-libsrt-log-output-process-wide.md). Rejected: the error line is already emitted at the current level.
- **Track handshakes through `srt_accept`.** A rejected caller never reaches it, and bonded groups complicate it.
- **A per-address table or a counter in the status API.** More state to bound and a Bunryu-visible change; the log line is enough for a ban tool.
- **Split `BADSECRET` from `UNSECURE`.** libsrt prints the same `KMREQ result abnornal` for both, so the reason classes are `passphrase`, `encryption` and `other`.

## Consequences

The match depends on libsrt's message text. The libsrt commit is pinned and the e2e passphrase scenarios fail if the text changes (the unit tests use fixed strings and cannot notice); update the patterns when libsrt is bumped. The lines have their own window of 10 per second with a suppression summary, so a flood from many addresses can leave some unlogged. If installing the callback fails, the relay says so and does not start: libsrt refuses it only for a socket that is gone or already listening, and the reader port needs it to refuse groups.

The [reader port](0021-serve-readers-as-an-alternative-to-forwarding.md) adds `reason=group`. libsrt turns a group away from a listener that takes none without calling the callback or writing an error line, so that listener accepts groups and its callback refuses them, writing the line itself.
