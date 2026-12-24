#include "readers.h"

#include <arpa/inet.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "log.h"
#include "ratelimit.h"
#include "runtime.h"

#define NO_FEED (-1)

typedef struct reader {
    /* Written by the reader thread with the gate and the table lock held, so holding either
     * is enough to read them, and the reader thread needs neither. id is 0 in a free slot
     * and never reused. */
    unsigned long long id;
    SRTSOCKET sock;
    char streamid[STREAMID_MAX + 1];
    char ip[INET6_ADDRSTRLEN];
    int port;
    long long joined_ms;
    long long joined_wall_ms; /* for the status API only */

    /* Under the table lock. */
    int feed;                /* the session slot that feeds it, or NO_FEED: it is waiting */
    long long waiting_since; /* while it waits */
    /* The last sample. The reader thread alone writes them, so it reads them without. */
    long long bytes_sent;
    long long lost_packets; /* dropped and refused */

    /* Under the gate. */
    long long packets_queued;        /* taken by libsrt, which may still drop them */
    long long packets_refused;       /* there was no room for them */
    reader_send_result_t send_state; /* READER_GONE or READER_FAILED: no more sends */
    char send_error[128];

    /* The reader thread's own. */
    long long sampled_ms;
    int slow; /* lost_packets grew at every sample since slow_since */
    long long slow_since;
} reader_t;

/* What the readers of one session are, so a session copies its list only when it changed. */
typedef struct feed_entry {
    int active;
    char streamid[STREAMID_MAX + 1];
    unsigned version;
} feed_entry_t;

static const reader_transport_t *g_transport;
static pthread_mutex_t g_gate[MAX_READERS] = {[0 ... MAX_READERS - 1] = PTHREAD_MUTEX_INITIALIZER};
static pthread_mutex_t g_table_mu = PTHREAD_MUTEX_INITIALIZER;
static reader_t g_readers[MAX_READERS];
static feed_entry_t g_feeds[MAX_ACTIVE_SESSIONS]; /* under the table lock */

/* The reader thread's own. */
static unsigned long long g_last_id;
static rate_window_t g_joined_log, g_closed_log, g_refused_log;

void readers_init(const reader_transport_t *transport) {
    g_transport = transport;
    memset(g_readers, 0, sizeof g_readers);
    memset(g_feeds, 0, sizeof g_feeds);
    memset(&g_joined_log, 0, sizeof g_joined_log);
    memset(&g_closed_log, 0, sizeof g_closed_log);
    memset(&g_refused_log, 0, sizeof g_refused_log);
}

static int may_log(rate_window_t *window) {
    return rate_window_allow(window, now_ms(), READER_LOG_MAX_PER_WINDOW, READER_LOG_WINDOW_MS);
}

static void log_suppressed(rate_window_t *window, const char *what) {
    long long n = rate_window_take_suppressed(window, now_ms(), READER_LOG_WINDOW_MS);
    if (n > 0) {
        relay_logf("%s: %lld more suppressed in the last %d s (rate limit)\n", what, n,
                   READER_LOG_WINDOW_MS / 1000);
    }
}

/* ---- the reader thread ---- */

static void refuse(SRTSOCKET sock, const char *reason, const char *streamid, const char *ip,
                   int port) {
    srt_close(sock);
    if (may_log(&g_refused_log)) {
        relay_logf("Reader refused peer=%s:%d reason=%s streamid=%s\n", ip, port, reason,
                   streamid_or_empty(streamid));
    }
}

/* The session feeding `streamid`, or NO_FEED. Must hold the table lock. */
static int feed_of(const char *streamid) {
    for (int i = 0; i < MAX_ACTIVE_SESSIONS; ++i) {
        if (g_feeds[i].active && strcmp(g_feeds[i].streamid, streamid) == 0) return i;
    }
    return NO_FEED;
}

void readers_add(SRTSOCKET sock, const char *streamid, const char *ip, int port) {
    if (!streamid[0]) {
        refuse(sock, "no_streamid", streamid, ip, port);
        return;
    }
    int i = 0;
    while (i < MAX_READERS && g_readers[i].id)
        ++i;
    if (i == MAX_READERS) {
        refuse(sock, "limit", streamid, ip, port);
        return;
    }

    reader_t *r = &g_readers[i];
    pthread_mutex_lock(&g_gate[i]);
    pthread_mutex_lock(&g_table_mu);
    memset(r, 0, sizeof *r);
    r->id = ++g_last_id;
    r->sock = sock;
    snprintf(r->streamid, sizeof r->streamid, "%s", streamid);
    snprintf(r->ip, sizeof r->ip, "%s", ip);
    r->port = port;
    r->joined_ms = r->waiting_since = r->sampled_ms = now_ms();
    r->joined_wall_ms = wall_ms();
    int feed = r->feed = feed_of(r->streamid);
    if (feed != NO_FEED) ++g_feeds[feed].version;
    pthread_mutex_unlock(&g_table_mu);
    pthread_mutex_unlock(&g_gate[i]);

    if (may_log(&g_joined_log)) {
        relay_logf("Reader joined peer=%s:%d publisher=%s streamid=%s\n", ip, port,
                   feed == NO_FEED ? "no" : "yes", streamid);
    }
}

/* Must hold the table lock. */
static int wait_is_over(const reader_t *r, long long now) {
    return r->feed == NO_FEED && now - r->waiting_since >= READER_WAIT_LIMIT_MS;
}

/* Takes the reader out of its slot, then closes and logs it. With `only_if_waiting` the wait
 * is checked again in the same step, because a publisher may have come since. */
static void close_reader(int i, const char *reason, const char *error, int only_if_waiting) {
    reader_t *r = &g_readers[i];
    pthread_mutex_lock(&g_gate[i]);
    pthread_mutex_lock(&g_table_mu);
    if (only_if_waiting && !wait_is_over(r, now_ms())) {
        pthread_mutex_unlock(&g_table_mu);
        pthread_mutex_unlock(&g_gate[i]);
        return;
    }
    reader_t gone = *r;
    memset(r, 0, sizeof *r);
    if (gone.feed != NO_FEED) ++g_feeds[gone.feed].version;
    pthread_mutex_unlock(&g_table_mu);
    pthread_mutex_unlock(&g_gate[i]);

    srt_close(gone.sock);
    if (may_log(&g_closed_log)) {
        relay_logf("Reader closed peer=%s:%d reason=%s%s%s%s duration_ms=%lld packets_queued=%lld "
                   "packets_dropped=%lld streamid=%s\n",
                   gone.ip, gone.port, reason, error[0] ? " error=\"" : "", error,
                   error[0] ? "\"" : "", now_ms() - gone.joined_ms, gone.packets_queued,
                   gone.lost_packets, gone.streamid);
    }
}

/* Once per READER_SAMPLE_INTERVAL_MS: reads the reader's counters for the status API, and
 * says whether it lost packets since the last time, and so whether it has been too slow for
 * too long. */
static int sample_too_slow(reader_t *r, long long refused, long long now) {
    if (now - r->sampled_ms < READER_SAMPLE_INTERVAL_MS) return 0;
    long long dropped = 0, bytes_sent = 0;
    if (!g_transport->counters(r->sock, &dropped, &bytes_sent)) return 0;
    r->sampled_ms = now;
    int losing = dropped + refused > r->lost_packets;
    pthread_mutex_lock(&g_table_mu);
    r->lost_packets = dropped + refused;
    r->bytes_sent = bytes_sent;
    pthread_mutex_unlock(&g_table_mu);
    if (losing && !r->slow) r->slow_since = now;
    r->slow = losing;
    return r->slow && now - r->slow_since >= READER_SLOW_LIMIT_MS;
}

static void check_reader(int i, long long now) {
    reader_t *r = &g_readers[i];
    char error[sizeof r->send_error];
    pthread_mutex_lock(&g_gate[i]);
    reader_send_result_t send_state = r->send_state;
    long long refused = r->packets_refused;
    snprintf(error, sizeof error, "%s", r->send_error);
    pthread_mutex_unlock(&g_gate[i]);

    if (send_state == READER_FAILED) {
        close_reader(i, "send_failed", error, 0);
    } else if (send_state == READER_GONE || !g_transport->connected(r->sock)) {
        close_reader(i, "disconnected", "", 0);
    } else if (sample_too_slow(r, refused, now)) {
        close_reader(i, "too_slow", "", 0);
    } else {
        pthread_mutex_lock(&g_table_mu);
        int waited = wait_is_over(r, now);
        pthread_mutex_unlock(&g_table_mu);
        if (waited) close_reader(i, "no_publisher", "", 1);
    }
}

void readers_tick(void) {
    long long now = now_ms();
    for (int i = 0; i < MAX_READERS; ++i) {
        if (g_readers[i].id) check_reader(i, now);
    }
    log_suppressed(&g_joined_log, "Reader joined");
    log_suppressed(&g_closed_log, "Reader closed");
    log_suppressed(&g_refused_log, "Reader refused");
}

void readers_close_all(void) {
    for (int i = 0; i < MAX_READERS; ++i) {
        if (g_readers[i].id) close_reader(i, "shutdown", "", 0);
    }
}

/* ---- the status thread ---- */

int readers_snapshot(reader_status_t *out) {
    int n = 0;
    pthread_mutex_lock(&g_table_mu);
    for (int i = 0; i < MAX_READERS; ++i) {
        const reader_t *r = &g_readers[i];
        if (!r->id) continue;
        reader_status_t *s = &out[n++];
        memcpy(s->streamid, r->streamid, sizeof s->streamid);
        s->port = r->port;
        s->connected_at_ms = r->joined_wall_ms;
        s->bytes_sent = r->bytes_sent;
        s->packets_dropped = r->lost_packets;
    }
    pthread_mutex_unlock(&g_table_mu);
    return n;
}

/* ---- the session threads ---- */

/* Must hold the table lock. */
static void copy_readers(reader_feed_t *feed) {
    feed->count = 0;
    for (int i = 0; i < MAX_READERS; ++i) {
        if (!g_readers[i].id || g_readers[i].feed != feed->slot) continue;
        feed->readers[feed->count].index = i;
        feed->readers[feed->count].id = g_readers[i].id;
        ++feed->count;
    }
    feed->version = g_feeds[feed->slot].version;
}

void readers_feed_begin(reader_feed_t *feed, int slot, const char *streamid) {
    feed->slot = slot;
    pthread_mutex_lock(&g_table_mu);
    feed_entry_t *entry = &g_feeds[slot];
    entry->active = 1;
    snprintf(entry->streamid, sizeof entry->streamid, "%s", streamid);
    for (int i = 0; i < MAX_READERS; ++i) {
        if (g_readers[i].id && strcmp(g_readers[i].streamid, entry->streamid) == 0)
            g_readers[i].feed = slot;
    }
    copy_readers(feed);
    pthread_mutex_unlock(&g_table_mu);
}

void readers_feed_end(reader_feed_t *feed) {
    pthread_mutex_lock(&g_table_mu);
    g_feeds[feed->slot].active = 0;
    long long now = now_ms();
    for (int i = 0; i < MAX_READERS; ++i) {
        if (!g_readers[i].id || g_readers[i].feed != feed->slot) continue;
        g_readers[i].feed = NO_FEED;
        g_readers[i].waiting_since = now;
    }
    pthread_mutex_unlock(&g_table_mu);
    feed->count = 0;
}

/* Must hold the reader's gate. */
static void send_one(reader_t *r, const char *buf, int len) {
    if (r->send_state == READER_GONE || r->send_state == READER_FAILED) return;
    switch (g_transport->send(r->sock, buf, len, r->send_error, sizeof r->send_error)) {
    case READER_SENT:
        ++r->packets_queued;
        break;
    case READER_FULL:
        ++r->packets_refused;
        break;
    case READER_GONE:
        r->send_state = READER_GONE;
        break;
    case READER_FAILED:
        r->send_state = READER_FAILED;
        break;
    }
}

void readers_feed_send(reader_feed_t *feed, const char *buf, int len) {
    pthread_mutex_lock(&g_table_mu);
    if (feed->version != g_feeds[feed->slot].version) copy_readers(feed);
    pthread_mutex_unlock(&g_table_mu);

    for (int k = 0; k < feed->count; ++k) {
        int i = feed->readers[k].index;
        pthread_mutex_lock(&g_gate[i]);
        /* Another id: the reader was closed since the list was copied. */
        if (g_readers[i].id == feed->readers[k].id) send_one(&g_readers[i], buf, len);
        pthread_mutex_unlock(&g_gate[i]);
    }
}
