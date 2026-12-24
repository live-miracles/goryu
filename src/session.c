#include "session.h"

#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "input.h"
#include "log.h"
#include "net.h"
#include "output.h"
#include "publish_hook.h"
#include "readers.h"
#include "relay_common.h"
#include "relay_config.h"
#include "runtime.h"
#include "srt_input.h"
#include "srt_output.h"
#include "stats.h"
#include "stream_state.h"
#include "tracker.h"

#define CHUNK 1456
typedef struct session_args {
    SRTSOCKET conn;
    const output_target_t *target;
    const publish_hook_t *hook;
    int slot;
    char peer_ip[INET6_ADDRSTRLEN];
    int peer_port;
} session_args_t;

/* What one session thread knows about itself. Its helpers take this instead of the
 * same handful of values each time. */
typedef struct session {
    const output_target_t *target; /* NULL: serve the stream to readers, no output */
    /* This session's slot: its sockets and streamid are in the tracker's table and, once
     * it holds a stream, its telemetry is at the same index in the stream state's. */
    int slot;
    char peer_ip[INET6_ADDRSTRLEN];
    int peer_port;
    input_t input;   /* the connection to the publisher */
    output_t output; /* the connection to the downstream */
    /* What the session has passed on, for its close line. */
    long long bytes;
    long long packets;
} session_t;

/* The publish hook as an output's permission; ctx is the publish_hook_t. */
static int hook_may_reconnect(const void *ctx, const char *streamid, const char *ip, int port) {
    return publish_hook_allows_reconnect(ctx, streamid, ip, port);
}

/* Whether an admitted publisher's session has to end anyway, logged. The hook can take 2 s:
 * after shutdown began the session would still make its first downstream connect (up to
 * 3 s), and a publisher that left meanwhile would still claim its streamid, possibly taking
 * over a stale stream, and connect downstream. */
static int gone_while_asking(const session_t *s) {
    const char *reason = !relay_running()              ? "shutdown"
                         : !input_connected(&s->input) ? "input_disconnected"
                                                       : NULL;
    if (!reason) return 0;
    relay_logf("Publisher dropped after the publish hook answered peer=%s:%d reason=%s "
               "streamid=%s\n",
               s->peer_ip, s->peer_port, reason, streamid_or_empty(s->input.streamid));
    return 1;
}

/* The close reason for a receive that ended the session. */
static const char *input_end_reason(input_result_t got) {
    return got == INPUT_FAILED   ? "input_error"
           : got == INPUT_SILENT ? "input_silent"
                                 : "input_disconnected";
}

/* Passes the stream on to the downstream until the session has to end; returns why. */
static const char *forward_stream(session_t *s, const publish_hook_t *hook) {
    const char *close_reason = "input_disconnected";
    const output_permission_t permission = {.may_reconnect = hook_may_reconnect, .ctx = hook};
    output_init(&s->output, &srt_output_transport, s->target, hook->enabled ? &permission : NULL,
                s->slot, s->input.streamid, s->peer_ip, s->peer_port);
    output_service(&s->output);

    char buf[CHUNK];
    while (relay_running() && input_connected(&s->input)) {
        if (output_service(&s->output) == OUTPUT_REFUSED) {
            close_reason = "hook_refused";
            break;
        }

        int len = 0;
        input_result_t got = input_recv(&s->input, buf, CHUNK, &len);
        if (got == INPUT_IDLE) {
            /* Go round again so the loop conditions are re-checked. */
            update_stream_srt_counters(s->slot, s->input.conn, output_socket(&s->output), 0);
            continue;
        }
        if (got != INPUT_DATA) {
            close_reason = input_end_reason(got);
            break;
        }
        record_stream_input_progress(s->slot);
        update_stream_srt_counters(s->slot, s->input.conn, output_socket(&s->output), 0);

        if (output_send(&s->output, buf, len) == OUTPUT_SENT) {
            record_stream_forward_progress(s->slot, len);
            s->bytes += len;
            s->packets++;
        }
    }

    update_stream_srt_counters(s->slot, s->input.conn, output_socket(&s->output), 1);
    output_close(&s->output);
    return close_reason;
}

/* The same for the readers of the stream. The session holds the streamid from before the
 * first receive to after the last send, so its readers get every packet and no other
 * session's. */
static const char *serve_stream(session_t *s) {
    const char *close_reason = "input_disconnected";
    reader_feed_t feed;
    readers_feed_begin(&feed, s->slot, s->input.streamid);

    char buf[CHUNK];
    while (relay_running() && input_connected(&s->input)) {
        int len = 0;
        input_result_t got = input_recv(&s->input, buf, CHUNK, &len);
        if (got != INPUT_DATA && got != INPUT_IDLE) {
            close_reason = input_end_reason(got);
            break;
        }
        if (got == INPUT_DATA) {
            record_stream_input_progress(s->slot);
            readers_feed_send(&feed, buf, len);
            s->bytes += len;
            s->packets++;
        }
        update_stream_srt_counters(s->slot, s->input.conn, SRT_INVALID_SOCK, 0);
    }

    readers_feed_end(&feed);
    return close_reason;
}

/* ---- the session ---- */

static void *session_main(void *arg) {
    session_args_t *args = arg;
    SRTSOCKET conn = args->conn;
    session_t s;
    memset(&s, 0, sizeof s);
    s.target = args->target;
    const publish_hook_t *hook = args->hook;
    s.slot = args->slot;
    snprintf(s.peer_ip, sizeof s.peer_ip, "%s", args->peer_ip[0] ? args->peer_ip : "?");
    s.peer_port = args->peer_port;
    free(args);
    long long started_at_ms = now_ms();

    /* A publisher that sets no streamid gets the one in the downstream URI. */
    char default_streamid[1024] = "";
    if (s.target &&
        !get_param(s.target->out_query, "streamid", default_streamid, sizeof default_streamid)) {
        default_streamid[0] = '\0';
    }
    input_open(&s.input, &srt_input_transport, conn, s.slot, s.peer_ip, s.peer_port,
               default_streamid);

    /* With no downstream URI to name it, no reader could ask for this stream. */
    if (!s.target && !s.input.streamid[0]) {
        relay_logf("Publisher refused peer=%s:%d reason=no_streamid\n", s.peer_ip, s.peer_port);
        tracker_release(s.slot, conn);
        return NULL;
    }

    /* Before the claim, so a refused publisher neither waits as a duplicate nor takes over
     * a stale stream. */
    if (!publish_hook_admits(hook, s.input.streamid, s.peer_ip, s.peer_port) ||
        (hook->enabled && gone_while_asking(&s))) {
        tracker_release(s.slot, conn);
        return NULL;
    }

    if (tracker_acquire_stream(s.slot, s.input.streamid) != 0) {
        tracker_release(s.slot, conn);
        return NULL;
    }

    set_stream_input_info(s.slot, s.input.bonded, s.peer_ip, s.peer_port);
    const char *close_reason = s.target ? forward_stream(&s, hook) : serve_stream(&s);
    if (!relay_running()) close_reason = "shutdown";
    const char *did = s.target ? "forwarded" : "received";
    relay_logf("Connection closed peer=%s:%d streamid=%s reason=%s duration_ms=%lld "
               "bytes_%s=%lld packets_%s=%lld\n",
               s.peer_ip, s.peer_port, streamid_or_empty(s.input.streamid), close_reason,
               now_ms() - started_at_ms, did, s.bytes, did, s.packets);

    tracker_release(s.slot, conn);
    return NULL;
}

void session_spawn(SRTSOCKET conn, const output_target_t *target, const publish_hook_t *hook,
                   const struct sockaddr_storage *peer) {
    session_args_t *args = calloc(1, sizeof *args);
    if (!args) {
        set_last_errorf("calloc(session): %s", strerror(errno));
        relay_logf("calloc(session): %s\n", strerror(errno));
        srt_close(conn);
        return;
    }
    args->conn = conn;
    args->target = target;
    args->hook = hook;
    format_leg_addr(peer, args->peer_ip, sizeof args->peer_ip, &args->peer_port);
    args->slot = tracker_register(conn);
    if (args->slot < 0) {
        set_last_errorf("Too many active sessions; rejecting connection");
        relay_logf("Too many active sessions; rejecting connection\n");
        srt_close(conn);
        free(args);
        return;
    }

    pthread_t tid;
    if (pthread_create(&tid, NULL, session_main, args) != 0) {
        set_last_errorf("pthread_create(session) failed");
        relay_logf("pthread_create failed\n");
        tracker_release(args->slot, conn);
        free(args);
        return;
    }
    pthread_detach(tid);
}
