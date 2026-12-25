# A duplicate publisher waits 6 s, then takes over a stale session or is rejected

A second connection on a streamid that is already active waits up to 6 s. If the existing session's input has been silent for 5 s it is stale, is force-closed, and the newcomer takes over; otherwise the newcomer is rejected. This lets an encoder that crashed and reconnected recover quickly without letting a second encoder hijack a stream that is still flowing.

## Consequences

The wait has to be longer than the stale limit. Up to v4.0.0 both were 5 s, and an encoder that crashed and reconnected at once was usually rejected (9 of 12 tries), because its old session went stale, or was dropped by libsrt's own 5 s idle timeout, just as the wait ended. The stale limit stays at 5 s: a shorter one could take over a flowing stream while its session asks the publish hook or connects downstream (ADR 0020).

Each session wakes from waiting for its input every 100 ms even when nothing arrives (`SRTO_RCVTIMEO` on a plain socket, the epoll wait on a group), and then checks whether it was closed. libsrt defers `srt_close()` on a group while another thread is receiving on it, so without the wake-up a stale bonded session was logged as closed but kept running, and the new publisher was rejected 5 s later. Up to v3.2.1 a bonded takeover could never succeed; a plain socket was not affected.
