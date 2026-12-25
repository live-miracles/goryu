#ifndef NUMBERED_TS_H
#define NUMBERED_TS_H

/* The stream the serve-mode tests send: MPEG-TS packets whose payload says which publisher
 * run and which message they belong to, so a reader can tell a lost, repeated, reordered,
 * merged or cut message from a good one, and when the message was sent, so it can tell one
 * that was held up. bonded_caller.c writes it (--sequence) and
 * reader_client.c checks it. Message n holds n % 7 + 1 packets, or always 7 as a real encoder
 * sends (--full), and says how many, so a changed message boundary shows in the length. A
 * padded message (--large) is filled up to the longest one libsrt can send in live mode. */

#include <stdint.h>
#include <string.h>
#include <time.h>

#define TS_PACKET 188
#define TS_MAX_PACKETS 7
#define TS_LARGE_MESSAGE 1456 /* SRT_LIVE_MAX_PLSIZE */
#define TS_PID 0x100

static inline int numbered_ts_packets(uint64_t number, int full) {
    return full ? TS_MAX_PACKETS : (int)(number % 7 + 1);
}

/* The clock of the send times: both ends run on one machine. */
static inline double numbered_ts_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* `cc` is the TS continuity counter, kept by the caller. */
static inline int numbered_ts_write(unsigned char *buf, int packets, uint64_t publisher,
                                    uint64_t number, double sent_at, unsigned *cc) {
    int len = packets * TS_PACKET;
    for (int at = 0; at < len; at += TS_PACKET) {
        unsigned char *p = buf + at;
        memset(p, 0xff, TS_PACKET);
        p[0] = 0x47;
        p[1] = TS_PID >> 8;
        p[2] = TS_PID & 0xff;
        p[3] = (unsigned char)(0x10 | (*cc)++ % 16);
        memcpy(p + 4, &publisher, 8);
        memcpy(p + 12, &number, 8);
        p[20] = (unsigned char)(at / TS_PACKET);
        memcpy(p + 21, &sent_at, 8);
        p[29] = (unsigned char)packets;
    }
    return len;
}

/* Fills a message of `len` bytes up to TS_LARGE_MESSAGE, and says so in it. */
static inline int numbered_ts_pad(unsigned char *buf, int len) {
    for (int at = 0; at < len; at += TS_PACKET)
        buf[at + 30] = 1;
    memset(buf + len, 0xaa, (size_t)(TS_LARGE_MESSAGE - len));
    return TS_LARGE_MESSAGE;
}

/* 0, or -1 when this is not one whole message as it was written. */
static inline int numbered_ts_read(const unsigned char *buf, int len, uint64_t *publisher,
                                   uint64_t *number, double *sent_at) {
    if (len < TS_PACKET) return -1;
    memcpy(publisher, buf + 4, 8);
    memcpy(number, buf + 12, 8);
    memcpy(sent_at, buf + 21, 8);
    int packets_len = buf[29] * TS_PACKET;
    if (len != (buf[30] == 1 ? TS_LARGE_MESSAGE : packets_len) || packets_len > len) return -1;
    for (int at = packets_len; at < len; ++at)
        if (buf[at] != 0xaa) return -1;
    len = packets_len;
    for (int at = 0; at < len; at += TS_PACKET) {
        const unsigned char *p = buf + at;
        if (p[0] != 0x47 || memcmp(p + 4, buf + 4, 16) != 0 || p[20] != at / TS_PACKET ||
            memcmp(p + 21, buf + 21, 10) != 0)
            return -1;
    }
    return 0;
}

#endif
