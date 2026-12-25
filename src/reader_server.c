#include "reader_server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include <srt/srt.h>

#include "log.h"
#include "log_limit.h"
#include "net.h"
#include "readers.h"
#include "relay_common.h"
#include "runtime.h"
#include "srt_listener.h"
#include "srt_log.h"
#include "srt_opts.h"
#include "stream_state.h"

/* A crowd of readers may start at once, and libsrt refuses a caller that finds the queue
 * full. The table's size, so the queue never refuses one that the table has room for. */
#define READER_BACKLOG MAX_READERS
/* How often the readers are looked at. It is a wait on the listener, so an idle relay wakes
 * twice a second, and it bounds how late a limit is noticed and how long shutdown waits. */
#define READER_TICK_MS 500

static srt_listener_t g_port;
static pthread_t g_thread;
static log_limit_t g_error_log = LOG_LIMIT("Reader port error", 3, 60000);

/* ---- one reader's socket ---- */

static reader_send_result_t transport_send(SRTSOCKET sock, const char *buf, int len, char *reason,
                                           size_t reason_sz) {
    if (srt_sendmsg2(sock, buf, len, NULL) != SRT_ERROR) return READER_SENT;
    int err = srt_getlasterror(NULL);
    if (err == SRT_EASYNCSND) return READER_FULL;
    /* libsrt forgets a broken socket after a while: then its id is invalid. */
    if (err == SRT_ECONNLOST || err == SRT_ENOCONN || err == SRT_EINVSOCK) return READER_GONE;
    snprintf(reason, reason_sz, "%s", srt_getlasterror_str());
    return READER_FAILED;
}

static int transport_connected(SRTSOCKET sock) {
    return srt_getsockstate(sock) == SRTS_CONNECTED;
}

/* libsrt's byte counters include the headers, 16 bytes of SRT and 28 of IPv4 and UDP for
 * each packet (srtcore/core.cpp, bstats). The serve-mode tests compare what is left with what
 * the publisher sent, so another libsrt that counts differently fails them. */
#define SRT_STATS_HEADER_BYTES 44

static int transport_counters(SRTSOCKET sock, long long *dropped, long long *bytes_sent) {
    SRT_TRACEBSTATS stats;
    /* Tolerated without a line: libsrt fails this only for a socket that is broken, closing or
     * unknown (core.cpp, bstats), so the connection ended since connected() was asked and the
     * next tick closes the reader. No reader that stays is left unjudged. */
    if (srt_bstats(sock, &stats, 0) == SRT_ERROR) return 0;
    *dropped = stats.pktSndDropTotal;
    /* "Unique": each packet when it first leaves, so what waits in the send buffer, what
     * was dropped before it left and retransmissions are not in it. */
    *bytes_sent =
        (long long)stats.byteSentUniqueTotal - stats.pktSentUniqueTotal * SRT_STATS_HEADER_BYTES;
    return 1;
}

static const reader_transport_t srt_reader_transport = {
    .send = transport_send,
    .connected = transport_connected,
    .counters = transport_counters,
};

/* ---- the listener ---- */

/* Accepted sockets inherit these. */
static int set_reader_options(SRTSOCKET sock, const void *ctx, char *err, size_t err_sz) {
    (void)ctx;
    const SRT_TRANSTYPE live = SRTT_LIVE;
    const int on = 1;
    const int off = 0;
    /* A publisher may send packets of up to 1456 bytes, more than libsrt's default of 1316
     * lets through. */
    const int payload = SRT_LIVE_MAX_PLSIZE;
    /* Nothing is read from a reader, so it gets the smallest receive window: without this
     * each reader costs about half a megabyte of receive tables, and could send 12 MB that
     * nobody takes. */
    const int window_packets = 32;
    const int window_bytes = 32 * 1500;
    if (set_srt_flag(sock, SRTO_TRANSTYPE, "transtype", &live, sizeof live, err, err_sz) != 0 ||
        set_srt_flag(sock, SRTO_PAYLOADSIZE, "payloadsize", &payload, sizeof payload, err,
                     err_sz) != 0 ||
        set_srt_flag(sock, SRTO_FC, "fc", &window_packets, sizeof window_packets, err, err_sz) !=
            0 ||
        set_srt_flag(sock, SRTO_RCVBUF, "rcvbuf", &window_bytes, sizeof window_bytes, err,
                     err_sz) != 0 ||
        /* So that reader_listen_hook sees a group and refuses it. */
        set_srt_flag(sock, SRTO_GROUPCONNECT, "groupconnect", &on, sizeof on, err, err_sz) != 0 ||
        /* No send or close may block. */
        set_srt_flag(sock, SRTO_SNDSYN, "sndsyn", &off, sizeof off, err, err_sz) != 0) {
        return -1;
    }
    return 0;
}

/* A reader is one connection. Left to itself libsrt turns a group away with no line at our log
 * level (core.cpp, runAcceptHook), and without calling this hook. So the listener lets groups
 * as far as the hook, which refuses them and says so. */
static int reader_listen_hook(void *opaque, SRTSOCKET ns, int hsversion,
                              const struct sockaddr *peer, const char *streamid) {
    srt_log_handshake_hook(opaque, ns, hsversion, peer, streamid);
    /* libsrt sets this for the connection before it calls the hook. */
    int group = 0;
    int len = (int)sizeof group;
    if (srt_getsockflag(ns, SRTO_GROUPCONNECT, &group, &len) == SRT_ERROR || !group) return 0;
    srt_log_handshake_refused("group");
    return -1;
}

static int open_reader_port(int port) {
    const srt_listener_spec_t spec = {
        .error_prefix = "reader port: ",
        .option_prefix = "reader port: ",
        .bind_op = "srt_bind",
        /* Loopback is the only thing that keeps strangers from watching a stream. */
        .addr = {.sin_family = AF_INET,
                 .sin_port = htons((uint16_t)port),
                 .sin_addr.s_addr = htonl(INADDR_LOOPBACK)},
        .backlog = READER_BACKLOG,
        .set_options = set_reader_options,
        .handshake_hook = reader_listen_hook,
        .error_log = &g_error_log,
    };
    return srt_listener_open(&g_port, &spec);
}

/* ---- the thread ---- */

static void add_reader(SRTSOCKET sock, const struct sockaddr_storage *peer) {
    char streamid[STREAMID_MAX + 1];
    /* libsrt refuses a buffer without room for the terminator too. */
    int len = (int)sizeof streamid;
    if (srt_getsockflag(sock, SRTO_STREAMID, streamid, &len) == SRT_ERROR || len < 0) len = 0;
    streamid[len] = '\0';
    char ip[INET6_ADDRSTRLEN];
    int port;
    format_leg_addr(peer, ip, sizeof ip, &port);
    readers_add(sock, streamid, ip, port);
}

static void *reader_main(void *arg) {
    (void)arg;
    long long next_tick = now_ms() + READER_TICK_MS;
    while (relay_running()) {
        struct sockaddr_storage peer;
        long long left = next_tick - now_ms();
        SRTSOCKET sock = srt_listener_accept(&g_port, left > 0 ? left : 0, &peer);
        if (sock != SRT_INVALID_SOCK) add_reader(sock, &peer);
        if (now_ms() < next_tick) continue;
        readers_tick();
        next_tick = now_ms() + READER_TICK_MS;
    }
    srt_listener_close(&g_port);
    readers_close_all();
    return NULL;
}

int reader_server_start(int port) {
    readers_init(&srt_reader_transport);
    if (open_reader_port(port) != 0) return -1;
    if (pthread_create(&g_thread, NULL, reader_main, NULL) != 0) {
        set_last_errorf("pthread_create(readers) failed");
        relay_logf("pthread_create(readers) failed\n");
        srt_listener_close(&g_port);
        return -1;
    }
    return 0;
}

void reader_server_join(void) {
    pthread_join(g_thread, NULL);
}
