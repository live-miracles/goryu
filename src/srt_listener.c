#include "srt_listener.h"

#include "log.h"
#include "runtime.h"
#include "srt_opts.h"
#include "stream_state.h"

/* An error that stays, such as no file descriptors left, would otherwise be retried and logged
 * as fast as the loop turns: 1.8 million lines in a few seconds when every srt_accept was made
 * to fail. */
#define ERROR_PAUSE_MS 100

/* Nobody can read lastError yet: the relay does not start without its ports. */
static int open_failed(srt_listener_t *l, const char *op) {
    relay_logf("%s%s: %s\n", l->error_prefix, op, srt_getlasterror_str());
    srt_listener_close(l);
    return -1;
}

static int set_options(SRTSOCKET sock, const srt_listener_spec_t *spec, char *err, size_t err_sz) {
    /* A caller that leaves while it is queued is taken off libsrt's queue, but the listener
     * still counts as ready. A blocking srt_accept then held its thread, shutdown included,
     * until the next caller. */
    const int off = 0;
    if (set_srt_flag(sock, SRTO_RCVSYN, "rcvsyn", &off, sizeof off, err, err_sz) != 0) return -1;
    return spec->set_options(sock, spec->ctx, err, err_sz);
}

int srt_listener_open(srt_listener_t *l, const srt_listener_spec_t *spec) {
    l->epoll = -1;
    l->error_prefix = spec->error_prefix;
    l->error_log = spec->error_log;
    l->sock = srt_create_socket();
    if (l->sock == SRT_INVALID_SOCK) return open_failed(l, "srt_create_socket");

    char err[256];
    if (set_options(l->sock, spec, err, sizeof err) != 0) {
        relay_logf("%s%s\n", spec->option_prefix, err);
        srt_listener_close(l);
        return -1;
    }
    if (srt_bind(l->sock, (const struct sockaddr *)&spec->addr, sizeof spec->addr) == SRT_ERROR)
        return open_failed(l, spec->bind_op);
    if (srt_listen_callback(l->sock, spec->handshake_hook, NULL) == SRT_ERROR)
        return open_failed(l, "srt_listen_callback");
    if (srt_listen(l->sock, spec->backlog) == SRT_ERROR) return open_failed(l, "srt_listen");

    l->epoll = srt_epoll_create();
    if (l->epoll < 0) return open_failed(l, "srt_epoll_create");
    const int events = SRT_EPOLL_IN | SRT_EPOLL_ERR;
    if (srt_epoll_add_usock(l->epoll, l->sock, &events) == SRT_ERROR)
        return open_failed(l, "srt_epoll_add_usock");
    return 0;
}

static SRTSOCKET accept_failed(const srt_listener_t *l, const char *op) {
    const char *reason = srt_getlasterror_str();
    set_last_errorf("%s%s: %s", l->error_prefix, op, reason);
    if (log_limit_allow(l->error_log)) relay_logf("%s%s: %s\n", l->error_prefix, op, reason);
    sleep_ms(ERROR_PAUSE_MS);
    return SRT_INVALID_SOCK;
}

SRTSOCKET srt_listener_accept(srt_listener_t *l, int64_t timeout_ms,
                              struct sockaddr_storage *peer) {
    SRT_EPOLL_EVENT event;
    int ready = srt_epoll_uwait(l->epoll, &event, 1, timeout_ms);
    if (ready < 0) return accept_failed(l, "srt_epoll_uwait");
    if (ready == 0 || !relay_running()) return SRT_INVALID_SOCK;

    int peer_len = (int)sizeof *peer;
    SRTSOCKET conn = srt_accept(l->sock, (struct sockaddr *)peer, &peer_len);
    /* SRT_EASYNCRCV: the caller left while it was queued, with nothing unread. */
    if (conn == SRT_INVALID_SOCK && srt_getlasterror(NULL) != SRT_EASYNCRCV)
        return accept_failed(l, "srt_accept");
    return conn;
}

void srt_listener_close(srt_listener_t *l) {
    if (l->epoll >= 0) srt_epoll_release(l->epoll);
    if (l->sock != SRT_INVALID_SOCK) srt_close(l->sock);
    l->epoll = -1;
    l->sock = SRT_INVALID_SOCK;
}
