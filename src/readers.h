#ifndef READERS_H
#define READERS_H

#include <stddef.h>

#include <srt/srt.h>

#include "relay_common.h"
#include "stream_state.h"

/* Serve mode: the readers attached to Goryu, and the packets sent to them. A reader names a
 * stream by its streamid and is sent every packet the publisher holding that streamid sends,
 * from the moment both are there. It outlives the publisher: it waits up to
 * READER_WAIT_LIMIT_MS for one, or for the next one.
 *
 * Threads. The reader thread (reader_server.c) alone adds readers, watches them and closes
 * them, so each socket has one closer and a slow close holds up no publisher. A publisher's
 * session thread sends to its readers through a reader_feed_t; when a send fails it only marks
 * the reader, and the reader thread closes it on its next turn. A session has a feed only
 * while it holds its streamid in the tracker, so no reader is ever fed by two sessions, and a
 * publisher that was refused or rejected feeds nobody.
 *
 * Locks. A slot of the reader table has a gate, held for one send; the table has one lock,
 * held for moments and never across a libsrt call. The order is gate, then table, and no
 * other module's lock is taken while holding either. A reader is taken out of its slot with
 * both held, and its socket is closed after both are released (ADR 0011, ADR 0019), so a
 * closed socket is never sent to and a send never waits for a close.
 *
 * The status thread reads the table too, with readers_snapshot, under the table lock alone. So
 * whatever that copies (the slot's id, streamid, port, wall-clock join time, and the counters
 * of its last sample: bytes sent and packets lost) is written only with the table lock held. */

/* How long a reader stays without a publisher, on arrival and after its publisher is gone
 * (its session ended, not merely silent). It covers an encoder that reconnects, and frees a
 * reader of a stream that is not coming. */
#define READER_WAIT_LIMIT_MS 10000

/* A reader that has been too slow for this long is closed. libsrt gives every reader a send
 * buffer and drops what has waited in it for over a second, so the buffer of a reader that
 * does not keep up is full from then on, and each new packet costs it an old one. "Too slow"
 * is therefore: each reading of its counters, once a second, found new drops or a send
 * refused for lack of room. 10 s matches SRS, and leaves a reader time to get over a stall. */
#define READER_SLOW_LIMIT_MS 10000
#define READER_SAMPLE_INTERVAL_MS 1000

/* Of each kind of reader line (joined, closed, refused) at most this many per window, then a
 * count. It lets through everything that happens when the 100 readers a stream is meant for
 * lose their publisher together, and bounds a reader that reconnects in a loop. */
#define READER_LOG_MAX_PER_WINDOW 100
#define READER_LOG_WINDOW_MS 10000

typedef enum reader_send_result {
    READER_SENT,
    READER_FULL,   /* no room in the send buffer: this packet is lost to this reader */
    READER_GONE,   /* the connection has ended, as connections do */
    READER_FAILED, /* any other error: libsrt's reason is in `reason` */
} reader_send_result_t;

/* The calls readers.c makes on a reader's socket besides srt_close, so its rules run without
 * libsrt. reader_server.c has the real ones; the unit tests script their own. */
typedef struct reader_transport {
    /* Sends one packet without blocking. */
    reader_send_result_t (*send)(SRTSOCKET sock, const char *buf, int len, char *reason,
                                 size_t reason_sz);
    int (*connected)(SRTSOCKET sock);
    /* Since the connection began: the packets libsrt has dropped from the send buffer, and
     * the payload bytes it has sent (without headers or retransmissions). Returns 0 when the
     * counters cannot be read. */
    int (*counters)(SRTSOCKET sock, long long *dropped, long long *bytes_sent);
} reader_transport_t;

void readers_init(const reader_transport_t *transport);

/* ---- for the reader thread only ---- */

/* Takes ownership of an accepted connection: it becomes a reader of `streamid`, or is closed
 * when the streamid is empty or all MAX_READERS slots are in use. Both are logged. */
void readers_add(SRTSOCKET sock, const char *streamid, const char *ip, int port);

/* Closes the readers that left, waited too long or were too slow, and writes the summaries of
 * the log windows. Call it about twice a second: the limits are kept to within that and
 * one sample. */
void readers_tick(void);

/* Shutdown: closes every reader. The reader thread's last act. */
void readers_close_all(void);

/* ---- for the status thread ---- */

/* Copies what the status API shows of every reader, fed or waiting, into `out`, which holds
 * MAX_READERS. Returns how many. */
int readers_snapshot(reader_status_t *out);

/* ---- for a publisher's session thread ---- */

/* One session's readers. The list is a copy, refreshed when readers come or go, so sending
 * holds no lock but the gate of the reader being sent to. */
typedef struct reader_feed {
    int slot; /* the session's, in the tracker */
    int count;
    unsigned version;
    struct {
        int index;
        unsigned long long id;
    } readers[MAX_READERS];
} reader_feed_t;

/* Call begin once the session holds `streamid`, and end before it releases it: end starts the
 * wait of the readers that are left, and whoever claims the streamid next feeds them. */
void readers_feed_begin(reader_feed_t *feed, int slot, const char *streamid);
void readers_feed_end(reader_feed_t *feed);

/* Sends one packet, whole, to every reader of the stream. Never blocks on a reader. */
void readers_feed_send(reader_feed_t *feed, const char *buf, int len);

#endif
