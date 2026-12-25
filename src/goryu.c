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
#include "relay_config.h"
#include "runtime.h"
#include "session.h"
#include "srt_listener.h"
#include "srt_log.h"
#include "srt_opts.h"
#include "status_api.h"
#include "stream_state.h"
#include "tracker.h"

#define LISTEN_BACKLOG 64

static log_limit_t g_listener_log = LOG_LIMIT("Listener error", 3, 60000);
static log_limit_t g_left_log = LOG_LIMIT("Publisher left early", 3, 60000);

#ifndef RELAY_VERSION
#define RELAY_VERSION "dev"
#endif

static const char *RELAY_VERSION_STRING = RELAY_VERSION;

static int set_input_options(SRTSOCKET sock, const void *settings, char *err, size_t err_sz) {
    return apply_srt_opts(sock, settings, err, err_sz);
}

/* Opens the publisher port. Returns 0, or -1 after logging why. */
static int open_publisher_port(srt_listener_t *port, const relay_config_t *cfg) {
    char bind_op[300];
    snprintf(bind_op, sizeof bind_op, "srt_bind %s:%d", cfg->in_host, cfg->in_port);
    srt_listener_spec_t spec = {
        .error_prefix = "",
        .option_prefix = "input socket: ",
        .bind_op = bind_op,
        .backlog = LISTEN_BACKLOG,
        .set_options = set_input_options,
        .ctx = &cfg->in_srt,
        .handshake_hook = srt_log_handshake_hook,
        .error_log = &g_listener_log,
    };
    if (resolve_input_bind_addr(cfg->in_host, cfg->in_port, &spec.addr) < 0) return -1;
    return srt_listener_open(port, &spec);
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
static void accept_loop(srt_listener_t *port, const output_target_t *target,
                        const publish_hook_t *hook) {
    while (relay_running()) {
        struct sockaddr_storage peer;
        SRTSOCKET conn = srt_listener_accept(port, 1000, &peer);
        log_limit_tick();
        if (conn == SRT_INVALID_SOCK) continue;
        if (!ready_for_session(conn, &peer)) {
            srt_close(conn);
            continue;
        }
        session_spawn(conn, target, hook, &peer);
    }
}

/* Stops the relay, in the order that matters: ask everything to stop, close the
 * listener so no session starts, wait for the reader thread, which closes the readers
 * and their listener (sessions may still be sending), close every session's sockets and
 * wait for the session threads, then join the status thread, release libsrt and count the
 * log lines that were left out. serving is 0 when the reader thread did not start. Every
 * way out of main after the listener is open goes through here, so the order is written
 * once. */
static void shutdown_relay(srt_listener_t *port, int serving) {
    relay_request_stop();
    srt_listener_close(port);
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

    if (argc != 2) {
        fprintf(stderr,
                "Usage: %s [--version]\n"
                "   or: %s <config.json>\n",
                argv[0], argv[0]);
        return 1;
    }

    relay_config_t cfg;
    char err[512];
    if (relay_config_load(argv[1], &cfg, err, sizeof err) < 0) {
        relay_logf("%s\n", err);
        return 1;
    }
    /* Ignored, not refused, so a config with an extra key still starts; but a misspelled
     * optional key changes what the relay does, so it is said. */
    if (cfg.unknown_key_count > 0) {
        relay_logf("Config file %s: ignoring %d unknown key(s), the first is \"%s\"; "
                   "check the spelling\n",
                   argv[1], cfg.unknown_key_count, cfg.unknown_key);
    }

    int serving = cfg.reader_port != 0;
    output_target_t target;
    memset(&target, 0, sizeof target);
    target.srt = cfg.out_srt;
    if (!serving && resolve_output_addr(cfg.out_host, cfg.out_port, &target.out_addr,
                                        &target.out_addrlen) < 0) {
        return 1;
    }

    publish_hook_t hook;
    if (publish_hook_init(&hook, cfg.hook_host, cfg.hook_port, cfg.hook_path) != 0) return 1;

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

    srt_listener_t port;
    if (open_publisher_port(&port, &cfg) != 0) {
        srt_cleanup();
        return 1;
    }

    if (serving) {
        if (reader_server_start(cfg.reader_port) != 0) {
            shutdown_relay(&port, 0); /* 0: there is no reader thread to wait for */
            return 1;
        }
        relay_logf("Listening on SRT (bonded and plain) %s:%d (backlog=%d), serving readers on "
                   "127.0.0.1:%d\n",
                   cfg.in_host, cfg.in_port, LISTEN_BACKLOG, cfg.reader_port);
    } else {
        relay_logf("Listening on SRT (bonded and plain) %s:%d (backlog=%d) -> %s\n", cfg.in_host,
                   cfg.in_port, LISTEN_BACKLOG, cfg.out_uri_redacted);
    }

    status_server_start(cfg.status_port, started_at_ms, serving);

    accept_loop(&port, serving ? NULL : &target, &hook);

    shutdown_relay(&port, serving);
    return 0;
}
