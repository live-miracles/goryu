#ifndef SRT_LISTENER_H
#define SRT_LISTENER_H

#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#include <srt/srt.h>

#include "log_limit.h"

/* A port that accepts SRT callers: the publisher port and the reader port. It never blocks
 * past the time it is given, and an error that stays neither spins nor floods the log. What a
 * port accepts, and what becomes of a connection, is its owner's. */

/* What differs between the ports. Read only while opening, but for the first and last. */
typedef struct srt_listener_spec {
    const char *error_prefix;  /* starts each error of the port; may be "" */
    const char *option_prefix; /* the same for an option libsrt refused */
    const char *bind_op;       /* names the bind in its error */
    struct sockaddr_in addr;
    int backlog;
    /* Sets the port's own options, which accepted connections inherit. Returns 0, or -1 with
     * the reason in err. */
    int (*set_options)(SRTSOCKET sock, const void *ctx, char *err, size_t err_sz);
    const void *ctx;
    srt_listen_callback_fn *handshake_hook; /* sees each caller before libsrt decides on it */
    log_limit_t *error_log;                 /* for the errors of a port that is open */
} srt_listener_spec_t;

typedef struct srt_listener {
    SRTSOCKET sock;
    int epoll;
    const char *error_prefix;
    log_limit_t *error_log;
} srt_listener_t;

/* Returns 0 with the port listening, or -1 after logging why, with nothing left open. */
int srt_listener_open(srt_listener_t *l, const srt_listener_spec_t *spec);

/* Waits up to timeout_ms for a caller. Returns its connection, which does not block (the
 * listener's own mode), with its address in peer; or SRT_INVALID_SOCK when there is none: the
 * time is up, the relay is stopping, the caller left while it was queued, or accepting failed.
 * A failure is logged within the limit, put in lastError and followed by a pause, so the
 * caller can simply ask again. */
SRTSOCKET srt_listener_accept(srt_listener_t *l, int64_t timeout_ms, struct sockaddr_storage *peer);

/* Closes what is open; a second call does nothing. Not while another thread accepts. */
void srt_listener_close(srt_listener_t *l);

#endif
