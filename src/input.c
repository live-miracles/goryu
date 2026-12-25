#include "input.h"

#include <stdio.h>
#include <string.h>

#include "log.h"
#include "relay_common.h"
#include "runtime.h"
#include "stream_state.h"

void input_open(input_t *in, const input_transport_t *transport, SRTSOCKET conn, int slot,
                const char *peer_ip, int peer_port) {
    memset(in, 0, sizeof *in);
    in->transport = transport;
    in->conn = conn;
    in->slot = slot;
    snprintf(in->peer_ip, sizeof in->peer_ip, "%s", peer_ip && peer_ip[0] ? peer_ip : "?");
    in->peer_port = peer_port;

    input_info_t info;
    memset(&info, 0, sizeof info);
    info.epoll = -1;
    transport->open(conn, INPUT_RECV_TIMEOUT_MS, &info);
    in->bonded = info.bonded;
    in->epoll = info.epoll;
    snprintf(in->streamid, sizeof in->streamid, "%s", info.streamid);

    if (info.timeout_error[0]) {
        relay_logf("SRTO_RCVTIMEO rejected for peer=%s:%d: %s\n", in->peer_ip, in->peer_port,
                   info.timeout_error);
    }
    if (info.epoll_error[0]) {
        relay_logf("No epoll for bonded peer=%s:%d, its receive will block: %s\n", in->peer_ip,
                   in->peer_port, info.epoll_error);
    }
    relay_logf("Accepted %s SRT source peer=%s:%d streamid=%s\n", in->bonded ? "bonded" : "plain",
               in->peer_ip, in->peer_port, streamid_or_empty(in->streamid));
}

int input_connected(const input_t *in) {
    return in->transport->connected(in->conn);
}

input_result_t input_recv(input_t *in, char *buf, int cap, int *len) {
    if (!in->receiving) {
        in->receiving = 1;
        in->last_data_ms = now_ms();
    }
    char reason[256];
    reason[0] = '\0';
    input_result_t result =
        in->transport->recv(in->conn, in->epoll, buf, cap, len, reason, sizeof reason);
    if (result == INPUT_FAILED) {
        const char *op = in->transport->recv_op;
        set_last_errorf("%s: %s", op, reason);
        set_stream_errorf(in->slot, "Input error from peer %s:%d: %s", in->peer_ip, in->peer_port,
                          reason);
        relay_logf("%s failed peer=%s:%d streamid=%s error=\"%s\"\n", op, in->peer_ip,
                   in->peer_port, streamid_or_empty(in->streamid), reason);
    }
    if (result == INPUT_DATA) {
        in->last_data_ms = now_ms();
    } else if (result == INPUT_IDLE && now_ms() - in->last_data_ms >= INPUT_SILENCE_TIMEOUT_MS) {
        return INPUT_SILENT;
    }
    return result;
}

void input_close(input_t *in) {
    in->transport->close(in->epoll);
    in->epoll = -1;
}
