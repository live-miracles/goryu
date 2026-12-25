#include "srt_input.h"

#include <stdio.h>
#include <string.h>

#include "runtime.h"

/* libsrt's side of an input: the receive timeout, the streamid, the group test and the
 * receive, with libsrt's error codes sorted into what input.h says a receive can come to.
 * It logs and records nothing; input.c does. */

/* The streamid the publisher set on the connection, or "". */
static void read_streamid(SRTSOCKET conn, char *sid, size_t sid_sz) {
    sid[0] = '\0';
    int sid_len = (int)sid_sz - 1;
    if (srt_getsockflag(conn, SRTO_STREAMID, sid, &sid_len) == SRT_ERROR) return;
    if (sid_len < 0) sid_len = 0;
    if ((size_t)sid_len >= sid_sz) sid_len = (int)sid_sz - 1;
    sid[sid_len] = '\0';
}

/* A group is received from without blocking, and waited on with an epoll of its own.
 *
 * In libsrt 1.5.6 the blocking receive of a group waits on its legs, and a leg that closed stays
 * ready with an error until libsrt has removed it (group.cpp, recv_WaitForReadReady). So the
 * receive spun, without ever coming to its timeout, whenever the other legs had nothing to
 * read: for about 2 s after any leg closed, and for a minute when packets were left in that leg.
 * Those were lost as well, because the blocking receive does not read a closed leg: a main/backup
 * group lost its latency's worth of packets when its main leg closed. The non-blocking receive
 * does not wait there, and reads them.
 *
 * The epoll watches for packets only, not for errors. libsrt marks a group that has no leg left
 * with an error, and never takes the mark back when another leg joins (group.cpp,
 * updateFailedLink), so waiting for it would return at once from then on. It sets the packet mark
 * too, which the next receive clears, so nothing is missed. */
static int open_epoll(SRTSOCKET group, char *err, size_t err_sz) {
    const int events = SRT_EPOLL_IN;
    const int off = 0;
    int epoll = srt_epoll_create();
    if (epoll >= 0 && srt_epoll_add_usock(epoll, group, &events) != SRT_ERROR &&
        srt_setsockflag(group, SRTO_RCVSYN, &off, sizeof off) != SRT_ERROR) {
        return epoll;
    }
    snprintf(err, err_sz, "%s", srt_getlasterror_str());
    if (epoll >= 0) srt_epoll_release(epoll);
    return -1;
}

static void transport_open(SRTSOCKET conn, int recv_timeout_ms, input_info_t *info) {
    info->bonded = (conn & SRTGROUP_MASK) != 0;
    read_streamid(conn, info->streamid, sizeof info->streamid);
    if (srt_setsockflag(conn, SRTO_RCVTIMEO, &recv_timeout_ms, sizeof recv_timeout_ms) ==
        SRT_ERROR) {
        snprintf(info->timeout_error, sizeof info->timeout_error, "%s", srt_getlasterror_str());
    }
    info->epoll = info->bonded ? open_epoll(conn, info->epoll_error, sizeof info->epoll_error) : -1;
}

static int transport_connected(SRTSOCKET conn) {
    SRT_SOCKSTATUS st = srt_getsockstate(conn);
    return st == SRTS_CONNECTED || st == SRTS_LISTENING || st == SRTS_CONNECTING;
}

/* Waits until the group has a packet, for at most INPUT_RECV_TIMEOUT_MS. An error, which is
 * only expected when the group was closed meanwhile, is as good as a timeout if it takes as long:
 * the session then sees what became of the connection. */
static void wait_for_packet(int epoll) {
    SRT_EPOLL_EVENT event;
    if (srt_epoll_uwait(epoll, &event, 1, INPUT_RECV_TIMEOUT_MS) == SRT_ERROR)
        sleep_ms(INPUT_RECV_TIMEOUT_MS);
}

static input_result_t transport_recv(SRTSOCKET conn, int epoll, char *buf, int cap, int *len,
                                     char *reason, size_t reason_sz) {
    SRT_MSGCTRL mc = srt_msgctrl_default;
    int r = srt_recvmsg2(conn, buf, cap, &mc);
    if (r == SRT_ERROR) {
        int err = srt_getlasterror(NULL);
        /* Nothing to read: for a plain input, within the receive timeout. */
        if (err == SRT_EASYNCRCV || err == SRT_ETIMEOUT) {
            if (epoll >= 0) wait_for_packet(epoll);
            return INPUT_IDLE;
        }
        if (err == SRT_ECONNLOST || err == SRT_ENOCONN) return INPUT_CLOSED;
        snprintf(reason, reason_sz, "%s", srt_getlasterror_str());
        return INPUT_FAILED;
    }
    if (r <= 0) return INPUT_IDLE;
    *len = r;
    return INPUT_DATA;
}

static void transport_close(int epoll) {
    if (epoll >= 0) srt_epoll_release(epoll);
}

const input_transport_t srt_input_transport = {
    .recv_op = "srt_recvmsg2",
    .open = transport_open,
    .connected = transport_connected,
    .recv = transport_recv,
    .close = transport_close,
};
