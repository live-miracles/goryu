/* The readers of serve mode (src/readers.c): who is sent what, how long a reader may wait
 * for a publisher or be too slow, the limit, and that each socket is closed once. The
 * transport is scripted and the clock is fake; the calls of the reader thread and of the
 * session threads are played by hand, in the order each test is about. */

#include "../../src/log_limit.h"
#include "../../src/readers.h"
#include "test.h"

#include <stdarg.h>

/* ---- stubs for what readers.c takes from libsrt, log.c and runtime.c ---- */

static long long g_now, g_start;
long long now_ms(void) {
    return g_now;
}
/* Another clock, so a test sees which one a time came from. */
#define WALL_OFFSET 5000000
long long wall_ms(void) {
    return g_now + WALL_OFFSET;
}

#define SOCKS 2000
static int g_closed[SOCKS];
int srt_close(SRTSOCKET u) {
    ++g_closed[u];
    return 0;
}

static char g_log[4000][256];
static int g_log_count;
void relay_logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (g_log_count < 4000) vsnprintf(g_log[g_log_count++], sizeof g_log[0], fmt, ap);
    va_end(ap);
}
static int logged(const char *text) {
    int n = 0;
    for (int i = 0; i < g_log_count; ++i)
        if (strstr(g_log[i], text)) ++n;
    return n;
}

/* ---- the scripted transport ---- */

static char g_got[SOCKS][256]; /* what each socket was sent, packets separated by '|' */
static reader_send_result_t g_send_result[SOCKS];
static int g_lost[SOCKS];
static long long g_dropped[SOCKS];
static long long g_bytes_sent[SOCKS];
static int g_sends_after_close;

static reader_send_result_t fake_send(SRTSOCKET sock, const char *buf, int len, char *reason,
                                      size_t reason_sz) {
    if (g_closed[sock]) ++g_sends_after_close;
    if (g_send_result[sock] == READER_FAILED) snprintf(reason, reason_sz, "fake reason");
    if (g_send_result[sock] != READER_SENT) return g_send_result[sock];
    size_t used = strlen(g_got[sock]);
    snprintf(g_got[sock] + used, sizeof g_got[sock] - used, "%.*s|", len, buf);
    return READER_SENT;
}
static int fake_connected(SRTSOCKET sock) {
    return !g_lost[sock];
}
static int g_unreadable[SOCKS];
static int fake_counters(SRTSOCKET sock, long long *dropped, long long *bytes_sent) {
    if (g_unreadable[sock]) return 0;
    *dropped = g_dropped[sock];
    *bytes_sent = g_bytes_sent[sock];
    return 1;
}
static const reader_transport_t g_transport = {fake_send, fake_connected, fake_counters};

static void reset(void) {
    log_limit_flush();
    g_start = g_now += 1000000; /* the log windows of the last test have ended */
    g_log_count = 0;
    g_sends_after_close = 0;
    memset(g_closed, 0, sizeof g_closed);
    memset(g_got, 0, sizeof g_got);
    memset(g_send_result, 0, sizeof g_send_result);
    memset(g_lost, 0, sizeof g_lost);
    memset(g_dropped, 0, sizeof g_dropped);
    memset(g_bytes_sent, 0, sizeof g_bytes_sent);
    memset(g_unreadable, 0, sizeof g_unreadable);
    readers_init(&g_transport);
}

static void add(SRTSOCKET sock, const char *streamid) {
    readers_add(sock, streamid, "127.0.0.1", 40000 + sock);
}
static void say(reader_feed_t *feed, const char *packet) {
    readers_feed_send(feed, packet, (int)strlen(packet));
}
/* The reader thread for `ms`, a turn every half second. */
static void run(int ms) {
    for (int t = 0; t < ms; t += 500) {
        g_now += 500;
        readers_tick();
        log_limit_tick();
    }
}

static reader_feed_t g_a, g_b;

static void test_every_reader_of_the_stream_gets_every_packet_from_when_it_joins(void) {
    reset();
    add(1, "cam/one"); /* before the publisher */
    readers_feed_begin(&g_a, 0, "cam/one");
    readers_feed_begin(&g_b, 1, "cam/two");
    say(&g_a, "p1");
    add(2, "cam/one"); /* and after */
    add(3, "cam/two");
    add(4, "cam/on"); /* no publisher has this one */
    say(&g_a, "p2");
    say(&g_b, "q1");
    CHECK_STR(g_got[1], "p1|p2|");
    CHECK_STR(g_got[2], "p2|");
    CHECK_STR(g_got[3], "q1|");
    CHECK_STR(g_got[4], "");
    CHECK(logged("Reader joined peer=127.0.0.1:40001 publisher=no streamid=cam/one"));
    CHECK(logged("Reader joined peer=127.0.0.1:40002 publisher=yes streamid=cam/one"));
}

static void test_a_reader_without_a_publisher_is_closed_after_10_s(void) {
    reset();
    add(1, "cam");
    run(9500);
    CHECK(!g_closed[1]);
    run(500);
    CHECK(g_closed[1] == 1);
    CHECK(logged("Reader closed peer=127.0.0.1:40001 reason=no_publisher"));
    run(20000);
    CHECK(g_closed[1] == 1);
}

static void test_a_publisher_within_10_s_is_served_and_ends_the_wait(void) {
    reset();
    add(1, "cam");
    run(9500);
    readers_feed_begin(&g_a, 0, "cam");
    run(60000); /* silent is not gone: the session decides when it is */
    CHECK(!g_closed[1]);
    say(&g_a, "p1");
    CHECK_STR(g_got[1], "p1|");
}

static void test_the_wait_starts_when_the_publisher_goes_and_the_next_one_goes_on(void) {
    reset();
    add(1, "cam");
    run(9000);
    readers_feed_begin(&g_a, 0, "cam");
    say(&g_a, "p1");
    run(60000);
    readers_feed_end(&g_a);
    run(9500); /* its first wait does not count */
    CHECK(!g_closed[1]);
    add(2, "cam"); /* joins between the two publishers */
    readers_feed_begin(&g_b, 7, "cam");
    say(&g_b, "p2");
    run(30000);
    CHECK(!g_closed[1] && !g_closed[2]);
    CHECK_STR(g_got[1], "p1|p2|");
    CHECK_STR(g_got[2], "p2|");
    readers_feed_end(&g_b);
    run(10000);
    CHECK(g_closed[1] == 1 && g_closed[2] == 1);
}

static void test_a_failed_send_ends_that_reader_only(void) {
    reset();
    for (int i = 1; i <= 4; ++i)
        add(i, "cam");
    readers_feed_begin(&g_a, 0, "cam");
    g_send_result[1] = READER_GONE;
    g_send_result[3] = READER_FAILED;
    say(&g_a, "p1");
    CHECK(!g_closed[1] && !g_closed[3]); /* the session thread closes nothing */
    g_send_result[1] = READER_SENT;
    say(&g_a, "p2"); /* and does not try them again */
    CHECK_STR(g_got[1], "");
    run(500);
    CHECK(g_closed[1] == 1 && g_closed[3] == 1);
    CHECK(logged("Reader closed peer=127.0.0.1:40001 reason=disconnected"));
    CHECK(logged("Reader closed peer=127.0.0.1:40003 reason=send_failed error=\"fake reason\""));
    say(&g_a, "p3");
    CHECK_STR(g_got[2], "p1|p2|p3|");
    CHECK_STR(g_got[4], "p1|p2|p3|");
    CHECK(g_sends_after_close == 0);
}

static void test_a_reader_that_leaves_is_noticed_with_and_without_a_publisher(void) {
    reset();
    add(1, "cam");
    add(2, "quiet"); /* its publisher is there and sends nothing */
    readers_feed_begin(&g_a, 0, "quiet");
    g_lost[1] = g_lost[2] = 1;
    run(500);
    CHECK(g_closed[1] == 1 && g_closed[2] == 1);
    CHECK(logged("reason=disconnected") == 2);
}

/* Drops at every reading for 10 s: libsrt's limit holds the buffer full all that time. */
static void test_a_reader_that_keeps_dropping_is_closed_after_10_s(void) {
    reset();
    add(1, "cam");
    add(2, "cam");
    readers_feed_begin(&g_a, 0, "cam");
    int closed_after = 0;
    for (int s = 1; s <= 20 && !closed_after; ++s) {
        g_dropped[1] += 50;
        run(1000);
        if (g_closed[1]) closed_after = s;
    }
    CHECK(closed_after >= 10 && closed_after <= 12);
    CHECK(logged("Reader closed peer=127.0.0.1:40001 reason=too_slow"));
    CHECK(!g_closed[2]);
}

static void test_a_reader_that_recovers_starts_over(void) {
    reset();
    add(1, "cam");
    readers_feed_begin(&g_a, 0, "cam");
    for (int round = 0; round < 5; ++round) {
        for (int s = 0; s < 8; ++s) {
            g_dropped[1] += 50;
            run(1000);
        }
        run(2000); /* keeps up again */
    }
    CHECK(!g_closed[1]);
}

/* A reader that turned libsrt's dropping off fills its whole buffer, and sends are refused. */
static void test_a_reader_whose_buffer_refuses_sends_for_10_s_is_closed(void) {
    reset();
    add(1, "cam");
    add(2, "cam");
    readers_feed_begin(&g_a, 0, "cam");
    g_send_result[1] = READER_FULL;
    int closed_after = 0;
    for (int s = 1; s <= 20 && !closed_after; ++s) {
        say(&g_a, "p");
        run(1000);
        if (g_closed[1]) closed_after = s;
    }
    CHECK(closed_after >= 10 && closed_after <= 12);
    CHECK(logged("reason=too_slow"));
    char dropped[64];
    snprintf(dropped, sizeof dropped, "packets_dropped=%d ", closed_after);
    CHECK(logged(dropped));
    CHECK(!g_closed[2]);
}

static void test_the_limit_refuses_the_next_reader_and_frees_with_one_that_leaves(void) {
    reset();
    for (int i = 1; i <= MAX_READERS; ++i)
        add(i, "cam");
    CHECK(!g_closed[1] && !g_closed[MAX_READERS]);
    add(MAX_READERS + 1, "cam");
    CHECK(g_closed[MAX_READERS + 1] == 1);
    CHECK(logged("Reader refused peer=127.0.0.1:40513 reason=limit streamid=cam"));
    readers_feed_begin(&g_a, 0, "cam");
    say(&g_a, "p1");
    CHECK_STR(g_got[1], "p1|");
    CHECK_STR(g_got[MAX_READERS], "p1|");
    CHECK_STR(g_got[MAX_READERS + 1], "");

    g_lost[5] = 1;
    run(500);
    add(MAX_READERS + 2, "cam"); /* the slot serves its new reader, not the old one */
    say(&g_a, "p2");
    CHECK(!g_closed[MAX_READERS + 2]);
    CHECK_STR(g_got[MAX_READERS + 2], "p2|");
    CHECK_STR(g_got[5], "p1|");
}

static void test_a_reader_without_a_streamid_is_refused(void) {
    reset();
    add(1, "");
    CHECK(g_closed[1] == 1);
    CHECK(logged("Reader refused peer=127.0.0.1:40001 reason=no_streamid streamid=(empty)"));
}

static void test_shutdown_closes_every_reader_once_and_stops_the_sends(void) {
    reset();
    add(1, "cam");
    add(2, "waiting");
    readers_feed_begin(&g_a, 0, "cam");
    say(&g_a, "p1");
    readers_close_all();
    CHECK(g_closed[1] == 1 && g_closed[2] == 1);
    CHECK(logged("reason=shutdown") == 2);
    say(&g_a, "p2"); /* its session is still running */
    readers_feed_end(&g_a);
    CHECK_STR(g_got[1], "p1|");
    CHECK(g_sends_after_close == 0);
}

static void test_reader_lines_are_limited_and_counted(void) {
    reset();
    for (int i = 0; i < 150; ++i)
        add(i, "");
    CHECK(logged("Reader refused peer=") == READER_LOG_MAX_PER_WINDOW);
    add(500, "cam"); /* a flood of one kind hides no other */
    CHECK(logged("Reader joined") == 1);
    run(READER_LOG_WINDOW_MS);
    CHECK(logged("Reader refused: 50 more suppressed in the last 10 s (rate limit)") == 1);
}

static reader_status_t g_status[MAX_READERS];

/* The reader on `port` in a snapshot of `count`, or NULL. */
static const reader_status_t *listed(int count, int port) {
    for (int i = 0; i < count; ++i)
        if (g_status[i].port == port) return &g_status[i];
    return NULL;
}

static void test_the_snapshot_lists_every_reader_fed_or_waiting(void) {
    reset();
    CHECK(readers_snapshot(g_status) == 0);
    add(1, "cam/one");
    g_now += 250;
    add(2, "nobody");
    readers_feed_begin(&g_a, 0, "cam/one");
    int n = readers_snapshot(g_status);
    CHECK(n == 2);
    const reader_status_t *one = listed(n, 40001), *two = listed(n, 40002);
    CHECK(one && two);
    if (!one || !two) return;
    CHECK_STR(one->streamid, "cam/one");
    CHECK_STR(two->streamid, "nobody");
    CHECK(one->connected_at_ms == g_start + WALL_OFFSET);
    CHECK(two->connected_at_ms == g_start + 250 + WALL_OFFSET);
    CHECK(one->bytes_sent == 0 && one->packets_dropped == 0);
}

/* What libsrt has sent, and what it dropped plus what it had no room for, as of the last
 * sample. */
static void test_the_snapshot_has_the_counters_of_the_last_sample(void) {
    reset();
    add(1, "cam");
    readers_feed_begin(&g_a, 0, "cam");
    g_bytes_sent[1] = 1316;
    g_dropped[1] = 3;
    g_send_result[1] = READER_FULL;
    say(&g_a, "p1");
    say(&g_a, "p2");
    run(1000);
    CHECK(readers_snapshot(g_status) == 1);
    CHECK(g_status[0].bytes_sent == 1316);
    CHECK(g_status[0].packets_dropped == 5);
    g_bytes_sent[1] = 2632;
    run(1000);
    CHECK(readers_snapshot(g_status) == 1);
    CHECK(g_status[0].bytes_sent == 2632);
    CHECK(g_status[0].packets_dropped == 5);
    g_unreadable[1] = 1; /* a reading that fails leaves the last one */
    g_bytes_sent[1] = 9999;
    run(2000);
    CHECK(readers_snapshot(g_status) == 1);
    CHECK(g_status[0].bytes_sent == 2632);
}

static void test_a_reader_that_left_is_not_in_the_snapshot(void) {
    reset();
    add(1, "cam");
    add(2, "cam");
    add(3, "cam");
    readers_feed_begin(&g_a, 0, "cam");
    g_lost[2] = 1;
    run(500);
    int n = readers_snapshot(g_status);
    CHECK(n == 2 && listed(n, 40001) && !listed(n, 40002) && listed(n, 40003));
    readers_close_all();
    CHECK(readers_snapshot(g_status) == 0);
}

int main(void) {
    test_every_reader_of_the_stream_gets_every_packet_from_when_it_joins();
    test_a_reader_without_a_publisher_is_closed_after_10_s();
    test_a_publisher_within_10_s_is_served_and_ends_the_wait();
    test_the_wait_starts_when_the_publisher_goes_and_the_next_one_goes_on();
    test_a_failed_send_ends_that_reader_only();
    test_a_reader_that_leaves_is_noticed_with_and_without_a_publisher();
    test_a_reader_that_keeps_dropping_is_closed_after_10_s();
    test_a_reader_that_recovers_starts_over();
    test_a_reader_whose_buffer_refuses_sends_for_10_s_is_closed();
    test_the_limit_refuses_the_next_reader_and_frees_with_one_that_leaves();
    test_a_reader_without_a_streamid_is_refused();
    test_shutdown_closes_every_reader_once_and_stops_the_sends();
    test_reader_lines_are_limited_and_counted();
    test_the_snapshot_lists_every_reader_fed_or_waiting();
    test_the_snapshot_has_the_counters_of_the_last_sample();
    test_a_reader_that_left_is_not_in_the_snapshot();
    TEST_SUMMARY("readers");
}
