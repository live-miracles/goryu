#ifndef INPUT_H
#define INPUT_H

#include <arpa/inet.h>
#include <stddef.h>

#include <srt/srt.h>

/* How long a receive may wait without data. A session whose publisher goes silent
 * would otherwise sit in the call indefinitely, and srt_close() from another thread
 * (duplicate takeover) does not wake a blocked receive on a bonded group: libsrt defers
 * closing a group that is in use. Waking lets the session notice that it was closed.
 *
 * It is also how long a bonded input can stall. libsrt 1.5.6 can miss its own signal to look
 * for a group's next packet; then only the arrival of a new packet makes it look again, or the
 * next receive. So when a publisher pauses or stops, the packets still in the latency buffer
 * could wait out this timeout, and were lost when the connection closed first. With 1000 ms
 * that was one pause in 10 to 30, a second late. */
#define INPUT_RECV_TIMEOUT_MS 100

/* A publisher that sends no packet for this long is closed (INPUT_SILENT). Without it a
 * caller could connect, send nothing and keep its session for as long as libsrt's
 * keepalives kept the connection up, so 256 such callers shut every encoder out of the
 * relay. 10 s is SRS's default peer_idle_timeout, after which an SRS downstream drops a
 * silent publisher anyway, and it is twice DUPLICATE_TAKEOVER_STALE_MS, so a stale
 * session is still taken over by a reconnecting encoder rather than vanishing under it.
 * Counted from the first receive: the claim and the first connect do not count. */
#define INPUT_SILENCE_TIMEOUT_MS 10000

/* What a receive came to. */
typedef enum input_result {
    INPUT_DATA,   /* `len` bytes are in the buffer */
    INPUT_IDLE,   /* nothing arrived within INPUT_RECV_TIMEOUT_MS: ask again */
    INPUT_CLOSED, /* the connection ended, as connections do: not an error */
    INPUT_FAILED, /* the receive failed: logged and recorded already */
    INPUT_SILENT, /* nothing for INPUT_SILENCE_TIMEOUT_MS: end the session. Not an error,
                     so not logged here; the session's close line names it */
} input_result_t;

/* What the session learns about an accepted connection. */
typedef struct input_info {
    char streamid[1024]; /* the one the publisher set on the connection, "" if none */
    int bonded;          /* a group, not a plain connection */
    /* Why the receive timeout could not be applied, "" if it was. Not fatal: the
     * session still forwards, it only notices a closed connection later. */
    char timeout_error[256];
    /* What a bonded input waits on; -1 for a plain one, which waits in its receive. */
    int epoll;
    /* Why a bonded input has no epoll, "" if it has one. Not fatal either: it waits in its
     * receive too, with what srt_input.c says that costs. */
    char epoll_error[256];
} input_info_t;

/* The calls an input makes on the accepted connection, so the reporting rules in input.c
 * run without libsrt. srt_input.c is the real one; the unit tests script their own. */
typedef struct input_transport {
    /* Names the receive call in messages ("srt_recvmsg2"). */
    const char *recv_op;
    /* Sets up how the connection is waited on, and describes it. */
    void (*open)(SRTSOCKET conn, int recv_timeout_ms, input_info_t *info);
    /* Whether the connection is still up (or still coming up). */
    int (*connected)(SRTSOCKET conn);
    /* One receive of at most `cap` bytes, bounded by the receive timeout. Returns
     * INPUT_DATA with `*len` > 0; INPUT_IDLE for a timeout (or nothing read);
     * INPUT_CLOSED when the connection was lost; INPUT_FAILED with libsrt's reason in
     * `reason` for anything else. After waiting on `epoll` it may say INPUT_IDLE although a
     * packet has come: the next receive has it. It neither logs nor records. */
    input_result_t (*recv)(SRTSOCKET conn, int epoll, char *buf, int cap, int *len, char *reason,
                           size_t reason_sz);
    /* Releases what open made: the epoll, not the connection. */
    void (*close)(int epoll);
} input_transport_t;

/* One session's connection to its publisher, from accept to the end. Owned by the
 * session thread; not locked. The socket itself belongs to the tracker (the session ends
 * with tracker_release, ADR 0011), so an input never closes it. */
typedef struct input {
    const input_transport_t *transport;
    SRTSOCKET conn;
    int epoll; /* the transport's, from its open to its close */
    int slot;
    int bonded;
    char streamid[1024]; /* the one the publisher set, "" if none */
    char peer_ip[INET6_ADDRSTRLEN];
    int peer_port;
    int receiving;          /* the first receive has been made */
    long long last_data_ms; /* when the last packet came, else the first receive began */
} input_t;

/* Opens an accepted connection: applies the receive timeout, reads the streamid and logs
 * the accept. */
void input_open(input_t *in, const input_transport_t *transport, SRTSOCKET conn, int slot,
                const char *peer_ip, int peer_port);

/* The session's loop runs while this is true. */
int input_connected(const input_t *in);

/* One receive. A failure is told here, once: in the log, the process lastError and the
 * stream's lastError. Closing, idling and silence are not failures and say nothing. A
 * receive that times out after INPUT_SILENCE_TIMEOUT_MS without a packet is
 * INPUT_SILENT. */
input_result_t input_recv(input_t *in, char *buf, int cap, int *len);

/* Releases what input_open made, once, after the last receive. The socket stays the tracker's. */
void input_close(input_t *in);

#endif
