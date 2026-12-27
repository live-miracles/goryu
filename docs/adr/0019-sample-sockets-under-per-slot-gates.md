# Sample sockets under per-slot gates

The sampler held the session-table lock across libsrt statistics calls. In a loopback test on a loaded host with 100 bonded streams, a sample held that lock for up to 112 ms and registration waited up to 67 ms. Slow libsrt calls could therefore hold up unrelated sessions.

In a repeat on the same host after this change, registration waited at most 0.000544 ms, while a sample took up to 144 ms. All 100 original streams continued forwarding, but the test ran under load and two connection probes logged libsrt errors, so these are diagnostic observations, not capacity limits. Parallel sampling can still contend inside libsrt.

Each slot now has a sampling gate. A sampler takes it, reads which sockets the slot tracks under the table lock, releases the table lock and reads libsrt before releasing the gate. A taker takes the same gate before the table lock. Takeover rechecks the holder and its age after waiting for the gate. Shutdown untracks the sockets one slot at a time, holding only that slot's gate and the table lock, and closes them all after the last slot; the listener is already closed, so no session can register behind it. This preserves the single-closer rule in [ADR 0011](0011-a-socket-is-untracked-before-it-is-closed.md) without holding the table lock across libsrt calls.

## Alternatives and consequences

- Keeping the table lock is simpler, but one slow sample delays every session's tracker operations.
- Deferring socket closure until outstanding samples finish would avoid waiting on the slot's gate, but adds pending-close ownership and slot-reuse rules to the shutdown and takeover paths.

A slow sample can still delay closing its own sockets and shutdown. Gates use the same blocking mutex semantics as the previous table lock; they do not add a timeout around libsrt. The lock order is gate, table, then stream state; code holding the table lock must not wait for a gate.
