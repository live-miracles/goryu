#ifndef STATUS_API_H
#define STATUS_API_H

/* Starts the status HTTP thread. It binds 127.0.0.1:port (loopback only, never
 * another interface) and answers every request with the JSON snapshot described
 * in docs/4-reference/1-status-api.md. The thread reads only the stream-state
 * snapshot and, when `serving`, a copy of the readers; it never calls libsrt. It exits when
 * relay_running() turns false.
 * A thread that cannot be created and a port that cannot be bound are logged and recorded as
 * lastError, and the relay keeps forwarding. */
void status_server_start(int port, long long started_at_ms, int serving);

/* Joins the thread, if it was started. relay_request_stop() must have been called. */
void status_server_join(void);

#endif
