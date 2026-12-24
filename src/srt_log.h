#ifndef SRT_LOG_H
#define SRT_LOG_H

#include <sys/socket.h>

#include <srt/srt.h>

/* What libsrt logs, as it reaches Goryu's log: errors only, at most 20 lines per second for
 * the whole process, and a line of our own with the caller's address for each handshake that
 * is refused:
 *   Rejected handshake peer=<ip>:<port> reason=<passphrase|encryption|group|other> streamid=<id>
 * at most 10 per second, which do not count towards the 20. What a limit leaves out is counted
 * in a summary line. See docs/3-operations/1-reliability.md, "Log volume" and "Rejected
 * handshakes". */

/* Takes over libsrt's log. Call after srt_startup() and before a listener is opened. */
void srt_log_install(void);

/* The listener's srt_listen_callback (install it before srt_listen). libsrt calls it on its
 * receive thread for every new handshake, before it checks the passphrase and before
 * srt_accept can return the connection, so this is the only place Goryu learns the address of
 * a caller that is then refused. It remembers the socket, the peer and the streamid on that
 * thread, and always returns 0 (accept): connection handling is unchanged. */
int srt_log_handshake_hook(void *opaque, SRTSOCKET ns, int hsversion, const struct sockaddr *peer,
                           const char *streamid);

/* For a listener callback that refuses the handshake itself (it returns -1), which libsrt does
 * not explain in any error line: writes the line above with `reason` for the handshake
 * srt_log_handshake_hook last saw on this thread. */
void srt_log_handshake_refused(const char *reason);

#endif
