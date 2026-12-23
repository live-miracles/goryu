#ifndef HANDSHAKE_LOG_H
#define HANDSHAKE_LOG_H

#include <sys/socket.h>

#include <srt/srt.h>

/* At most this many "Rejected handshake" lines per window; the rest are counted and
 * summarised. See docs/3-operations/1-reliability.md#rejected-handshakes. */
#define HANDSHAKE_LOG_MAX_PER_WINDOW 10
#define HANDSHAKE_LOG_WINDOW_MS 1000

/* The listener's srt_listen_callback (install it before srt_listen). libsrt calls it on
 * its receive thread for every new handshake, before it checks the passphrase and before
 * srt_accept can return the connection, so this is the only place Goryu learns the
 * address of a caller that is then refused. It remembers the socket, the peer and the
 * streamid on that thread, and always returns 0 (accept): connection handling is
 * unchanged. */
int handshake_log_hook(void *opaque, SRTSOCKET ns, int hsversion, const struct sockaddr *peer,
                       const char *streamid);

/* Offered every libsrt log line from libsrt's log handler. When the line is libsrt
 * refusing the handshake the hook last saw on this thread (an error line with that
 * socket's "@id:" that says "rejecting"), writes
 *   Rejected handshake peer=<ip>:<port> reason=<passphrase|encryption|other> streamid=<id>
 * through relay_logf, bounded by its own rate window, and returns 1: the line is consumed,
 * whether or not it was written. Returns 0 for any other line. Also writes the summary of
 * a window that suppressed lines. */
int handshake_log_filter(int level, const char *message);

/* For a listener callback that refuses the handshake itself (it returns -1), which libsrt
 * does not explain in any error line: writes the line above with `reason` for the handshake
 * handshake_log_hook last saw on this thread, under the same rate window. */
void handshake_log_refused(const char *reason);

/* Writes the summary of a window that suppressed lines, once the window has ended. The
 * accept loop calls it at least once a second, so the summary of a burst that then goes
 * quiet is still written (see rate_window_take_suppressed). */
void handshake_log_tick(void);

/* What the libsrt message says about a refused handshake: "passphrase" (the caller's key
 * did not match), "encryption" (one side encrypts and the other does not: a caller with no
 * passphrase), "other", or NULL when the message is not a rejection. */
const char *handshake_reject_reason(const char *message);

#endif
