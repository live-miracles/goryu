#include "srt_output.h"

#include <stdio.h>
#include <string.h>

#include "log.h"
#include "net.h"
#include "relay_common.h"
#include "srt_opts.h"
#include "stream_state.h"

/* libsrt's side of an output: the socket, its options and the connect. Every failure is
 * logged and set as the process lastError here, where libsrt's error code and reject
 * reason are at hand. */

/* Records a failed connect in the process error, the log and err. The reject reason,
 * when libsrt gives one, is part of all three. lastError holds LAST_ERROR_MAX bytes, about one
 * streamid of the longest kind, so there the streamid comes last or, for the stream's own, not
 * at all: it used to push the reason out. */
static void report_connect_failure(SRTSOCKET sock, const output_target_t *target,
                                   const char *streamid, char *err, size_t err_sz) {
    char out_ip[INET6_ADDRSTRLEN] = "?";
    int out_port = 0;
    format_leg_addr(&target->out_addr, out_ip, sizeof out_ip, &out_port);
    int error_code = srt_getlasterror(NULL);
    char error_text[256];
    snprintf(error_text, sizeof error_text, "%s", srt_getlasterror_str());
    int reject_reason = error_code == SRT_ECONNREJ ? srt_getrejectreason(sock) : SRT_REJ_UNKNOWN;
    const char *reason_text =
        reject_reason != SRT_REJ_UNKNOWN ? srt_rejectreason_str(reject_reason) : NULL;

    char detail[128] = "";
    char log_suffix[128] = "";
    if (reject_reason != SRT_REJ_UNKNOWN) {
        const char *reason = reason_text ? reason_text : "unknown";
        snprintf(detail, sizeof detail, " (reject=%s/%d)", reason, reject_reason);
        snprintf(log_suffix, sizeof log_suffix, " reject=%s/%d", reason, reject_reason);
    }

    if (err && err_sz > 0) {
        snprintf(err, err_sz, "srt_connect target=%s:%d: %s%s", out_ip, out_port, error_text,
                 detail);
    }
    set_last_errorf("srt_connect target=%s:%d: %s%s streamid=%s", out_ip, out_port, error_text,
                    detail, streamid_or_empty(streamid));
    relay_logf("srt_connect failed target=%s:%d streamid=%s error=\"%s\"%s\n", out_ip, out_port,
               streamid_or_empty(streamid), error_text, log_suffix);
}

static SRTSOCKET transport_open(char *err, size_t err_sz) {
    SRTSOCKET sock = srt_create_socket();
    if (sock == SRT_INVALID_SOCK) {
        snprintf(err, err_sz, "srt_create_socket(out): %s", srt_getlasterror_str());
        set_last_errorf("srt_create_socket(out): %s", srt_getlasterror_str());
        relay_logf("srt_create_socket(out): %s\n", srt_getlasterror_str());
    }
    return sock;
}

/* A refused option fails the connect: the socket must not go downstream with an option
 * that libsrt did not take (a streamid it refused would publish to no stream at all). */
static int refuse_option(const char *opt_error, char *err, size_t err_sz) {
    snprintf(err, err_sz, "output socket: %s", opt_error);
    set_last_errorf("output socket: %s", opt_error);
    relay_logf("output socket: %s\n", opt_error);
    return -1;
}

static int transport_connect(SRTSOCKET sock, const output_target_t *target, const char *streamid,
                             char *err, size_t err_sz) {
    char opt_error[256];
    if (apply_srt_opts(sock, &target->srt, opt_error, sizeof opt_error) != 0) {
        return refuse_option(opt_error, err, err_sz);
    }

    /* A publisher may send packets of up to 1456 bytes. libsrt's default of 1316 refuses to send
     * a longer one, so such a stream failed at its first packet, on every reconnect. */
    int payload = SRT_LIVE_MAX_PLSIZE;
    if (set_srt_flag(sock, SRTO_PAYLOADSIZE, "payloadsize", &payload, sizeof payload, opt_error,
                     sizeof opt_error) != 0) {
        return refuse_option(opt_error, err, err_sz);
    }

    if (streamid[0] && set_srt_flag(sock, SRTO_STREAMID, "streamid", streamid,
                                    (int)strlen(streamid), opt_error, sizeof opt_error) != 0) {
        return refuse_option(opt_error, err, err_sz);
    }

    int cto = 3000;
    if (set_srt_flag(sock, SRTO_CONNTIMEO, "conntimeo", &cto, sizeof cto, opt_error,
                     sizeof opt_error) != 0) {
        return refuse_option(opt_error, err, err_sz);
    }

    if (srt_connect(sock, (struct sockaddr *)&target->out_addr, (int)target->out_addrlen) ==
        SRT_ERROR) {
        report_connect_failure(sock, target, streamid, err, err_sz);
        return -1;
    }
    return 0;
}

static int transport_send(SRTSOCKET sock, const char *buf, int len, char *reason,
                          size_t reason_sz) {
    if (srt_sendmsg2(sock, buf, len, NULL) != SRT_ERROR) return 0;
    /* libsrt has already dropped a socket whose peer closed it, and calls that a bad ID. */
    if (srt_getlasterror(NULL) == SRT_EINVSOCK)
        snprintf(reason, reason_sz, "the downstream connection was closed");
    else
        snprintf(reason, reason_sz, "%s", srt_getlasterror_str());
    return -1;
}

const output_transport_t srt_output_transport = {
    .send_op = "srt_sendmsg2",
    .open = transport_open,
    .connect = transport_connect,
    .send = transport_send,
};
