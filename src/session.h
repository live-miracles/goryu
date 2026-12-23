#ifndef SESSION_H
#define SESSION_H

#include <sys/socket.h>

#include <srt/srt.h>

#include "output.h"
#include "publish_hook.h"

/* Takes ownership of an accepted connection (bonded group or plain socket) and
 * starts a detached session thread for it. If the session table is full or the
 * thread cannot start, the connection is closed and the failure is logged and
 * recorded as lastError; the relay keeps accepting. `target` and `hook` are shared by
 * every session and must outlive them. A NULL target serves the stream to readers
 * (readers.h) instead of forwarding it. */
void session_spawn(SRTSOCKET conn, const output_target_t *target, const publish_hook_t *hook,
                   const struct sockaddr_storage *peer);

#endif
