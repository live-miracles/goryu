/* A session's connection to the publisher (src/input.c): what it learns when it opens
 * the accepted connection (streamid, bonded or plain), the five things a receive can
 * come to, that a failure is told once in the log, the process lastError and the
 * stream's lastError, and that a publisher which sends nothing is closed. The transport is scripted
 * here; the tracker and the stream state are the real ones. */

#include "../../src/input.h"
#include "../../src/relay_common.h"
#include "../../src/stream_state.h"
#include "../../src/tracker.h"
#include "fake_clock.h"
#include "fake_log.h"
#include "fake_srt_close.h"
#include "test.h"

#include <stdlib.h>

/* ---- the scripted transport ---- */

#define EPOLL 7

static char g_conn_streamid[1024]; /* what the publisher set on the connection */
static int g_conn_bonded;
static char g_timeout_error[256];
static int g_timeout_asked_ms;
static int g_is_connected;
static char g_epoll_error[256];
static int g_open_epolls;
static input_result_t g_recv_result;
static int g_recv_len;
static char g_recv_reason[256];
static int g_recvs;

static void fake_open(SRTSOCKET conn, int recv_timeout_ms, input_info_t *info) {
    (void)conn;
    g_timeout_asked_ms = recv_timeout_ms;
    snprintf(info->streamid, sizeof info->streamid, "%s", g_conn_streamid);
    info->bonded = g_conn_bonded;
    snprintf(info->timeout_error, sizeof info->timeout_error, "%s", g_timeout_error);
    snprintf(info->epoll_error, sizeof info->epoll_error, "%s", g_epoll_error);
    if (info->bonded && !g_epoll_error[0]) {
        info->epoll = EPOLL;
        ++g_open_epolls;
    }
}

static void fake_close(int epoll) {
    if (epoll >= 0) --g_open_epolls;
}

static int fake_connected(SRTSOCKET conn) {
    (void)conn;
    return g_is_connected;
}

static input_result_t fake_recv(SRTSOCKET conn, int epoll, char *buf, int cap, int *len,
                                char *reason, size_t reason_sz) {
    (void)conn;
    CHECK(epoll == (g_conn_bonded && !g_epoll_error[0] ? EPOLL : -1));
    ++g_recvs;
    if (g_recv_result == INPUT_DATA) {
        memset(buf, 'x', (size_t)g_recv_len < (size_t)cap ? (size_t)g_recv_len : (size_t)cap);
        *len = g_recv_len;
    }
    if (g_recv_result == INPUT_FAILED) snprintf(reason, reason_sz, "%s", g_recv_reason);
    return g_recv_result;
}

static const input_transport_t g_fake = {
    .recv_op = "fake_recv",
    .open = fake_open,
    .connected = fake_connected,
    .recv = fake_recv,
    .close = fake_close,
};

/* ---- the harness ---- */

static relay_stream_state_t *g_snap;
static char g_snap_error[LAST_ERROR_MAX];
static const relay_stream_state_t *snapshot(int slot) {
    stream_state_snapshot(g_snap, g_snap_error, sizeof g_snap_error);
    return &g_snap[slot];
}

static input_t g_in;
static int g_slot;

/* An accepted connection whose publisher set `conn_streamid` (none when empty). The
 * session holds its stream, as session.c does. */
static void start(const char *conn_streamid, int bonded) {
    tracker_init();
    for (int i = 0; i < MAX_ACTIVE_SESSIONS; ++i)
        stream_state_end(i);
    g_now = 1000;
    g_log_count = 0;
    snprintf(g_conn_streamid, sizeof g_conn_streamid, "%s", conn_streamid);
    g_conn_bonded = bonded;
    g_timeout_error[0] = '\0';
    g_epoll_error[0] = '\0';
    g_open_epolls = 0;
    g_timeout_asked_ms = 0;
    g_is_connected = 1;
    g_recv_result = INPUT_IDLE;
    g_recv_len = 0;
    g_recv_reason[0] = '\0';
    g_recvs = 0;

    g_slot = tracker_register(10);
    CHECK(g_slot >= 0);
    input_open(&g_in, &g_fake, 10, g_slot, "10.0.1.20", 40000);
    CHECK(tracker_acquire_stream(g_slot, g_in.streamid) == 0);
}

static void finish(void) {
    input_close(&g_in);
    CHECK(g_open_epolls == 0);
    tracker_release(g_slot, 10);
}

/* ---- opening ---- */

static void test_open_takes_the_streamid_from_the_connection(void) {
    start("camera1/main", 0);
    CHECK_STR(g_in.streamid, "camera1/main");
    CHECK(!g_in.bonded);
    CHECK(g_timeout_asked_ms == INPUT_RECV_TIMEOUT_MS);
    CHECK(logged("Accepted plain SRT source peer=10.0.1.20:40000 streamid=camera1/main") == 1);
    finish();
}

static void test_open_reports_a_bonded_group(void) {
    start("camera1/main", 1);
    CHECK(g_in.bonded);
    CHECK(logged("Accepted bonded SRT source peer=10.0.1.20:40000 streamid=camera1/main") == 1);
    finish();
}

static void test_open_without_any_streamid_has_no_stream(void) {
    start("", 0);
    CHECK_STR(g_in.streamid, "");
    CHECK(logged("streamid=(empty)") == 1);
    CHECK(snapshot(g_slot)->streamid[0] == '\0');
    finish();
}

/* A refused receive timeout is logged and the input carries on: the session still
 * forwards, it only notices a closed connection later. */
static void test_a_refused_receive_timeout_is_logged_and_tolerated(void) {
    start("camera1/main", 0);
    finish();

    g_log_count = 0;
    snprintf(g_timeout_error, sizeof g_timeout_error, "fake timeout refused");
    g_slot = tracker_register(10);
    input_open(&g_in, &g_fake, 10, g_slot, "10.0.1.20", 40000);
    CHECK(logged("SRTO_RCVTIMEO rejected for peer=10.0.1.20:40000: fake timeout refused") == 1);
    CHECK(logged("Accepted plain SRT source") == 1);
    char buf[16];
    int len = 0;
    g_recv_result = INPUT_IDLE;
    CHECK(input_recv(&g_in, buf, sizeof buf, &len) == INPUT_IDLE);
    tracker_release(g_slot, 10);
}

/* Without its epoll a bonded input still receives, with a line that says so. */
static void test_a_missing_epoll_is_logged_and_tolerated(void) {
    start("camera1/main", 1);
    CHECK(g_open_epolls == 1);
    CHECK(!logged("No epoll"));
    finish();

    g_log_count = 0;
    snprintf(g_epoll_error, sizeof g_epoll_error, "fake epoll refused");
    g_slot = tracker_register(10);
    input_open(&g_in, &g_fake, 10, g_slot, "10.0.1.20", 40000);
    CHECK(logged("No epoll for bonded peer=10.0.1.20:40000, its receive will block: "
                 "fake epoll refused") == 1);
    char buf[16];
    int len = 0;
    g_recv_result = INPUT_DATA;
    g_recv_len = 7;
    CHECK(input_recv(&g_in, buf, sizeof buf, &len) == INPUT_DATA);
    finish();
}

/* ---- receiving ---- */

static void test_data_is_returned_with_its_length(void) {
    start("camera1/main", 0);
    char buf[32];
    int len = 0;
    g_recv_result = INPUT_DATA;
    g_recv_len = 7;
    CHECK(input_recv(&g_in, buf, sizeof buf, &len) == INPUT_DATA);
    CHECK(len == 7 && buf[0] == 'x' && buf[6] == 'x');
    CHECK(g_log_count == 1); /* the accept line only */
    finish();
}

/* Nothing arrived within the timeout, and a lost connection: neither is an error, so
 * neither is logged or recorded. */
static void test_idle_and_closed_are_not_errors(void) {
    start("camera1/main", 0);
    char buf[32];
    int len = 0;
    g_recv_result = INPUT_IDLE;
    CHECK(input_recv(&g_in, buf, sizeof buf, &len) == INPUT_IDLE);
    g_recv_result = INPUT_CLOSED;
    CHECK(input_recv(&g_in, buf, sizeof buf, &len) == INPUT_CLOSED);
    CHECK(g_log_count == 1);
    const relay_stream_state_t *st = snapshot(g_slot);
    CHECK(st->last_error[0] == '\0' && g_snap_error[0] == '\0');
    finish();
}

/* A failure is told in the log, the process lastError and the stream's lastError, with
 * the transport's name for the call and its reason. */
static void test_a_failed_receive_is_recorded_everywhere(void) {
    start("camera1/main", 0);
    char buf[32];
    int len = 0;
    g_recv_result = INPUT_FAILED;
    snprintf(g_recv_reason, sizeof g_recv_reason, "fake receive broke");
    CHECK(input_recv(&g_in, buf, sizeof buf, &len) == INPUT_FAILED);
    CHECK(logged("fake_recv failed peer=10.0.1.20:40000 streamid=camera1/main "
                 "error=\"fake receive broke\"") == 1);
    const relay_stream_state_t *st = snapshot(g_slot);
    CHECK_STR(g_snap_error, "fake_recv: fake receive broke");
    CHECK_STR(st->last_error, "Input error from peer 10.0.1.20:40000: fake receive broke");
    finish();
}

static void test_a_failure_without_a_stream_still_reaches_the_log_and_process_error(void) {
    start("", 0);
    char buf[32];
    int len = 0;
    g_recv_result = INPUT_FAILED;
    snprintf(g_recv_reason, sizeof g_recv_reason, "fake receive broke");
    CHECK(input_recv(&g_in, buf, sizeof buf, &len) == INPUT_FAILED);
    CHECK(logged("fake_recv failed peer=10.0.1.20:40000 streamid=(empty)") == 1);
    snapshot(g_slot);
    CHECK_STR(g_snap_error, "fake_recv: fake receive broke");
    finish();
}

static void test_connected_asks_the_transport(void) {
    start("camera1/main", 0);
    CHECK(input_connected(&g_in));
    g_is_connected = 0;
    CHECK(!input_connected(&g_in));
    CHECK(g_recvs == 0); /* asking never reads */
    finish();
}

/* ---- silence ---- */

/* Receives that time out for `ms` from now, each taking at most a second as the real one
 * does; at least one receive, so idle_for(0) is a receive that takes no time. Returns the
 * last result. */
static input_result_t idle_for(int ms) {
    char buf[32];
    int len = 0;
    input_result_t got;
    int waited = 0;
    g_recv_result = INPUT_IDLE;
    do {
        int step = ms - waited < INPUT_RECV_TIMEOUT_MS ? ms - waited : INPUT_RECV_TIMEOUT_MS;
        g_now += step;
        waited += step;
        got = input_recv(&g_in, buf, sizeof buf, &len);
    } while (waited < ms && got == INPUT_IDLE);
    return got;
}

static input_result_t one_packet(void) {
    char buf[32];
    int len = 0;
    g_recv_result = INPUT_DATA;
    g_recv_len = 7;
    return input_recv(&g_in, buf, sizeof buf, &len);
}

/* A caller that connects and sends nothing is closed at the limit, not before, and the
 * close is not an error: the session's close line says why. */
static void test_a_publisher_that_sends_nothing_is_closed_at_the_limit(void) {
    start("camera1/main", 0);
    CHECK(idle_for(0) == INPUT_IDLE); /* the first receive starts the count */
    CHECK(idle_for(INPUT_SILENCE_TIMEOUT_MS - 1) == INPUT_IDLE);
    CHECK(idle_for(1) == INPUT_SILENT);
    CHECK(g_log_count == 1); /* the accept line only */
    CHECK(snapshot(g_slot)->last_error[0] == '\0');
    finish();
}

/* Every packet starts the count again, so a stream that flows is never closed. */
static void test_each_packet_restarts_the_silence_count(void) {
    start("camera1/main", 0);
    CHECK(idle_for(0) == INPUT_IDLE);
    for (int i = 0; i < 5; ++i) {
        CHECK(idle_for(INPUT_SILENCE_TIMEOUT_MS - 1000) == INPUT_IDLE);
        CHECK(one_packet() == INPUT_DATA);
    }
    CHECK(idle_for(INPUT_SILENCE_TIMEOUT_MS - 1) == INPUT_IDLE);
    CHECK(idle_for(1) == INPUT_SILENT);
    finish();
}

/* The count starts at the first receive, so the time a session spends claiming its
 * streamid (up to 5 s behind a duplicate) or connecting the downstream is not counted. */
static void test_the_silence_count_starts_at_the_first_receive(void) {
    start("camera1/main", 0);
    g_now += 8000; /* the claim and the first connect */
    CHECK(idle_for(0) == INPUT_IDLE);
    CHECK(idle_for(INPUT_SILENCE_TIMEOUT_MS - 1) == INPUT_IDLE);
    CHECK(idle_for(1) == INPUT_SILENT);
    finish();
}

/* A lost connection or a failure is still reported as such after a long silence. */
static void test_closed_and_failed_are_not_turned_into_silence(void) {
    start("camera1/main", 0);
    char buf[32];
    int len = 0;
    CHECK(idle_for(0) == INPUT_IDLE);
    g_now += INPUT_SILENCE_TIMEOUT_MS * 2;
    g_recv_result = INPUT_CLOSED;
    CHECK(input_recv(&g_in, buf, sizeof buf, &len) == INPUT_CLOSED);
    g_recv_result = INPUT_FAILED;
    snprintf(g_recv_reason, sizeof g_recv_reason, "fake receive broke");
    CHECK(input_recv(&g_in, buf, sizeof buf, &len) == INPUT_FAILED);
    finish();
}

int main(void) {
    g_snap = calloc(MAX_ACTIVE_SESSIONS, sizeof *g_snap);
    test_open_takes_the_streamid_from_the_connection();
    test_open_reports_a_bonded_group();
    test_open_without_any_streamid_has_no_stream();
    test_a_refused_receive_timeout_is_logged_and_tolerated();
    test_a_missing_epoll_is_logged_and_tolerated();
    test_data_is_returned_with_its_length();
    test_idle_and_closed_are_not_errors();
    test_a_failed_receive_is_recorded_everywhere();
    test_a_failure_without_a_stream_still_reaches_the_log_and_process_error();
    test_connected_asks_the_transport();
    test_a_publisher_that_sends_nothing_is_closed_at_the_limit();
    test_each_packet_restarts_the_silence_count();
    test_the_silence_count_starts_at_the_first_receive();
    test_closed_and_failed_are_not_turned_into_silence();
    free(g_snap);
    TEST_SUMMARY("test_input");
}
