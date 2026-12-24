/*
 * goryu.c
 *
 * Long-running SRT bonding ingress relay.
 *
 * Listens on one encoder-facing SRT port with SRTO_GROUPCONNECT enabled,
 * accepts bonded/redundant SRT groups, and forwards the deduplicated MPEG-TS
 * payload into a downstream SRT output. The incoming caller streamid is
 * copied to the outgoing SRT connection, so a single listener can serve many
 * logical streams.
 *
 * Usage:
 *   goryu <config.json>
 *   goryu <srt-input-uri> <srt-output-uri>   (deprecated)
 *
 * With "reader_port" in place of the output keys it serves the payload to local SRT
 * readers instead of forwarding it.
 *
 * Example JSON:
 *   {
 *     "input_host": "0.0.0.0",
 *     "input_port": 10081,
 *     "output_host": "127.0.0.1",
 *     "output_port": 10080,
 *     "status_port": 8081,
 *     "passphrase": "secret-value"
 *   }
 *
 * This file is the entry point: argument and config handling, the listener and
 * the accept loop. The rest lives in the modules listed in
 * docs/4-reference/2-architecture.md.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include <srt/srt.h>

#include "log.h"
#include "log_limit.h"
#include "net.h"
#include "publish_hook.h"
#include "reader_server.h"
#include "relay_options.h"
#include "runtime.h"
#include "session.h"
#include "srt_log.h"
#include "srt_opts.h"
#include "srt_uri.h"
#include "status_api.h"
#include "stream_state.h"
#include "tracker.h"

#define LISTEN_BACKLOG 64
#define MAX_EVENTS 16

/* An error on the listener that stays, such as no file descriptors left, would otherwise be
 * retried and logged as fast as the loop turns: 1.8 million lines in a few seconds when every
 * srt_accept was made to fail. The pause is the reader port's. */
#define LISTENER_ERROR_PAUSE_MS 100
static log_limit_t g_listener_log = LOG_LIMIT("Listener error", 3, 60000);
static log_limit_t g_left_log = LOG_LIMIT("Publisher left early", 3, 60000);

#ifndef RELAY_VERSION
#define RELAY_VERSION "dev"
#endif

static const char *RELAY_VERSION_STRING = RELAY_VERSION;

/* Creates, configures, binds and starts listening on the encoder-facing socket.
 * Returns SRT_INVALID_SOCK after logging why. */
static SRTSOCKET open_listener(const char *host, int port, const srt_settings_t *settings) {
    SRTSOCKET srv = srt_create_socket();
    if (srv == SRT_INVALID_SOCK) {
        set_last_errorf("srt_create_socket: %s", srt_getlasterror_str());
        relay_logf("srt_create_socket: %s\n", srt_getlasterror_str());
        return SRT_INVALID_SOCK;
    }

    char opt_error[256];
    if (apply_srt_opts(srv, settings, opt_error, sizeof opt_error) != 0) {
        set_last_errorf("input socket: %s", opt_error);
        relay_logf("input socket: %s\n", opt_error);
        srt_close(srv);
        return SRT_INVALID_SOCK;
    }

    /* A caller that leaves while it is queued is taken off libsrt's queue, but the listener
     * still counts as ready. A blocking srt_accept then held the main thread, shutdown
     * included, until the next caller. */
    const int off = 0;
    if (set_srt_flag(srv, SRTO_RCVSYN, "rcvsyn", &off, sizeof off, opt_error, sizeof opt_error) !=
        0) {
        set_last_errorf("input socket: %s", opt_error);
        relay_logf("input socket: %s\n", opt_error);
        srt_close(srv);
        return SRT_INVALID_SOCK;
    }

    struct sockaddr_in sa;
    if (resolve_input_bind_addr(host, port, &sa) < 0) {
        srt_close(srv);
        return SRT_INVALID_SOCK;
    }

    if (srt_bind(srv, (struct sockaddr *)&sa, sizeof sa) == SRT_ERROR) {
        set_last_errorf("srt_bind %s:%d: %s", host, port, srt_getlasterror_str());
        relay_logf("srt_bind %s:%d: %s\n", host, port, srt_getlasterror_str());
        srt_close(srv);
        return SRT_INVALID_SOCK;
    }
    /* libsrt refuses a caller with a wrong or missing passphrase inside its handshake,
     * before srt_accept returns, so this callback is the only place its address is seen. A
     * failure here only costs those log lines, so the relay starts without them. */
    if (srt_listen_callback(srv, srt_log_handshake_hook, NULL) == SRT_ERROR) {
        set_last_errorf("srt_listen_callback: %s", srt_getlasterror_str());
        relay_logf("srt_listen_callback: %s (rejected handshakes will not be logged)\n",
                   srt_getlasterror_str());
    }
    if (srt_listen(srv, LISTEN_BACKLOG) == SRT_ERROR) {
        set_last_errorf("srt_listen: %s", srt_getlasterror_str());
        relay_logf("srt_listen: %s\n", srt_getlasterror_str());
        srt_close(srv);
        return SRT_INVALID_SOCK;
    }
    return srv;
}

static void listener_failed(const char *op) {
    const char *reason = srt_getlasterror_str();
    set_last_errorf("%s: %s", op, reason);
    if (log_limit_allow(&g_listener_log)) relay_logf("%s: %s\n", op, reason);
    sleep_ms(LISTENER_ERROR_PAUSE_MS);
}

/* Whether a session can take an accepted connection; if not, why is logged.
 *
 * libsrt still hands over a caller that left while it was queued, if something it sent is
 * unread. A session would claim the streamid for it, and could take over a stale stream. */
static int ready_for_session(SRTSOCKET conn, const struct sockaddr_storage *peer) {
    /* A connection (a socket or a group) inherits the listener's mode, and a session waits in
     * its receive: without this it would spin. So one that cannot be set is not served. */
    const int on = 1;
    char opt_error[256];
    int refused =
        set_srt_flag(conn, SRTO_RCVSYN, "rcvsyn", &on, sizeof on, opt_error, sizeof opt_error) != 0;
    /* Asked second: a socket that broke refuses every option, a group takes this one. */
    if (srt_getsockstate(conn) > SRTS_CONNECTED) {
        char ip[INET6_ADDRSTRLEN];
        int port;
        format_leg_addr(peer, ip, sizeof ip, &port);
        if (log_limit_allow(&g_left_log))
            relay_logf("Publisher left before it was accepted peer=%s:%d\n", ip, port);
        return 0;
    }
    if (!refused) return 1;
    set_last_errorf("accepted connection: %s", opt_error);
    if (log_limit_allow(&g_listener_log)) relay_logf("accepted connection: %s\n", opt_error);
    return 0;
}

/* Accepts connections until the process is asked to stop; each one becomes a
 * session thread. */
static void accept_loop(SRTSOCKET srv, int ep, const output_target_t *target,
                        const publish_hook_t *hook) {
    while (relay_running()) {
        SRT_EPOLL_EVENT ev[MAX_EVENTS];
        int n = srt_epoll_uwait(ep, ev, MAX_EVENTS, 1000);
        log_limit_tick();
        if (n < 0) listener_failed("srt_epoll_uwait");

        for (int i = 0; i < n && relay_running(); ++i) {
            if (ev[i].fd != srv) continue;

            struct sockaddr_storage peer;
            int plen = (int)sizeof peer;
            SRTSOCKET conn = srt_accept(srv, (struct sockaddr *)&peer, &plen);
            if (conn == SRT_INVALID_SOCK) {
                /* The caller left while it was queued, with nothing unread. */
                if (srt_getlasterror(NULL) != SRT_EASYNCRCV) listener_failed("srt_accept");
                continue;
            }
            if (!ready_for_session(conn, &peer)) {
                srt_close(conn);
                continue;
            }
            session_spawn(conn, target, hook, &peer);
        }
    }
}

/* Stops the relay, in the order that matters: ask everything to stop, close the
 * listener so no session starts, wait for the reader thread, which closes the readers
 * and their listener (sessions may still be sending), close every session's sockets and
 * wait for the session threads, then join the status thread, release libsrt and count the
 * log lines that were left out. ep is -1 when no epoll was created, and serving is 0 when
 * the reader thread did not start. Every way out of main after the listener is open goes
 * through here, so the order is written once. */
static void shutdown_relay(SRTSOCKET srv, int ep, int serving) {
    relay_request_stop();
    if (ep >= 0) srt_epoll_release(ep);
    srt_close(srv);
    if (serving) reader_server_join();
    tracker_close_all();
    tracker_wait_all();
    status_server_join();
    srt_cleanup();
    log_limit_flush();
}

int main(int argc, char *argv[]) {
    if (argc == 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0)) {
        puts(RELAY_VERSION_STRING);
        return 0;
    }

    if (argc != 2 && argc != 3) {
        fprintf(stderr,
                "Usage: %s [--version]\n"
                "   or: %s <config.json>\n"
                "   or: %s <srt-input-uri> <srt-output-uri>  (deprecated)\n",
                argv[0], argv[0], argv[0]);
        return 1;
    }

    relay_options_t opts;
    char err[512];
    int parsed =
        parse_relay_options(argc, argv, getenv("SRT_BONDING_STATUS_PORT"), &opts, err, sizeof err);
    /* The options hold copies now. Every local user can read a process's arguments (ps,
     * /proc/<pid>/cmdline), so the two-URI form's passphrase goes from them at once. */
    if (argc == 3) {
        scrub_uri_passphrase(argv[1]);
        scrub_uri_passphrase(argv[2]);
    }
    if (parsed < 0) {
        relay_logf("%s\n", err);
        return 1;
    }
    if (argc == 3) {
        relay_logf("The two-URI command line is deprecated and will be removed in the next major "
                   "version; use a config file\n");
    }
    /* Ignored, not refused, so a config with an extra key still starts and a status
     * port variable that is not a port does not stop the relay; but a misspelled
     * optional key changes what the relay does, so they are said. */
    if (opts.unknown_key_count > 0) {
        relay_logf("Config file %s: ignoring %d unknown key(s), the first is \"%s\"; "
                   "check the spelling\n",
                   argv[1], opts.unknown_key_count, opts.unknown_key);
    }
    if (opts.status_port_env_ignored) {
        relay_logf("SRT_BONDING_STATUS_PORT is not a port number (1 to 65535), ignored; "
                   "the status port is %d\n",
                   opts.status_port);
    }

    int serving = opts.reader_port != 0;
    output_target_t target;
    memset(&target, 0, sizeof target);
    target.srt = opts.out_srt;
    if (!serving && resolve_output_addr(opts.out_host, opts.out_port, &target.out_addr,
                                        &target.out_addrlen) < 0) {
        return 1;
    }

    /* Resolved once, like the output: a lookup per connection has no bounded time. */
    publish_hook_t hook;
    memset(&hook, 0, sizeof hook);
    if (opts.hook_host[0]) {
        hook.enabled = 1;
        hook.port = opts.hook_port;
        snprintf(hook.host, sizeof hook.host, "%s", opts.hook_host);
        snprintf(hook.path, sizeof hook.path, "%s", opts.hook_path);
        if (resolve_publish_hook_addr(hook.host, hook.port, &hook.addr, &hook.addrlen) < 0) {
            return 1;
        }
        relay_logf("Publish hook on: asking %s:%d about each new publisher\n", hook.host,
                   hook.port);
    } else {
        relay_logf("Publish hook off\n");
    }

    long long started_at_ms = wall_ms();

    if (relay_install_signal_handlers() != 0) {
        relay_logf("install signal handlers failed: %s\n", strerror(errno));
        return 1;
    }
    tracker_init();

    srt_startup();
    /* Cap libsrt's own log volume so a receive-queue backlog or other internal
     * condition can't flood the process's log output badly enough to starve the
     * host it runs on. */
    srt_log_install();

    SRTSOCKET srv = open_listener(opts.in_host, opts.in_port, &opts.in_srt);
    if (srv == SRT_INVALID_SOCK) {
        srt_cleanup();
        return 1;
    }

    if (serving) {
        if (reader_server_start(opts.reader_port) != 0) {
            shutdown_relay(srv, -1, 0); /* 0: there is no reader thread to wait for */
            return 1;
        }
        relay_logf("Listening on SRT (bonded and plain) %s:%d (backlog=%d), serving readers on "
                   "127.0.0.1:%d\n",
                   opts.in_host, opts.in_port, LISTEN_BACKLOG, opts.reader_port);
    } else {
        relay_logf("Listening on SRT (bonded and plain) %s:%d (backlog=%d) -> %s\n", opts.in_host,
                   opts.in_port, LISTEN_BACKLOG, opts.out_uri_redacted);
    }

    status_server_start(opts.status_port, started_at_ms, serving);

    int ep = srt_epoll_create();
    if (ep < 0) {
        set_last_errorf("srt_epoll_create: %s", srt_getlasterror_str());
        relay_logf("srt_epoll_create: %s\n", srt_getlasterror_str());
        shutdown_relay(srv, -1, serving);
        return 1;
    }
    int ep_events = SRT_EPOLL_IN | SRT_EPOLL_ERR;
    if (srt_epoll_add_usock(ep, srv, &ep_events) == SRT_ERROR) {
        set_last_errorf("srt_epoll_add_usock: %s", srt_getlasterror_str());
        relay_logf("srt_epoll_add_usock: %s\n", srt_getlasterror_str());
        shutdown_relay(srv, ep, serving);
        return 1;
    }

    accept_loop(srv, ep, serving ? NULL : &target, &hook);

    shutdown_relay(srv, ep, serving);
    return 0;
}
