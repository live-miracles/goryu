/* The order a session lives in (src/session.c): the publish hook before the claim, the claim
 * before the first connect or the readers, one receive loop for both modes, and the reason
 * and totals its close line gives. The input, the output, the readers, the tracker and the
 * stream state are the real ones; the transports, the hook, the sampler and the clock are
 * scripted here. session_spawn starts a real thread, and each test waits for its end. */

#include "../../src/readers.h"
#include "../../src/relay_common.h"
#include "../../src/runtime.h"
#include "../../src/session.h"
#include "../../src/srt_input.h"
#include "../../src/srt_output.h"
#include "../../src/stats.h"
#include "../../src/stream_state.h"
#include "../../src/tracker.h"
#include "fake_clock.h"
#include "fake_log.h"
#include "fake_srt_close.h"
#include "test.h"

#include <arpa/inet.h>
#include <stdlib.h>
#include <unistd.h>

#define CONN 10
#define READER 50

/* The test sets everything up before session_spawn and reads it after tracker_wait_all, so
 * only one thread at a time uses what is below. */

/* ---- what a test reacts to ---- */

static int g_connected;
static void (*g_on_input_close)(void);
static void input_closed(SRTSOCKET sock) {
    if (sock == CONN && g_on_input_close) g_on_input_close();
}

/* ---- the scripted publisher ---- */

typedef struct step {
    input_result_t result;
    const char *data;
    void (*before)(void);
} step_t;

static char g_conn_streamid[64];
static step_t g_steps[16];
static int g_step_count, g_next_step, g_input_closes;

static void then(input_result_t result, const char *data, void (*before)(void)) {
    g_steps[g_step_count++] = (step_t){result, data, before};
}

static void input_transport_open(SRTSOCKET conn, int recv_timeout_ms, input_info_t *info) {
    (void)conn;
    (void)recv_timeout_ms;
    snprintf(info->streamid, sizeof info->streamid, "%s", g_conn_streamid);
}
static int input_transport_connected(SRTSOCKET conn) {
    return g_connected && !g_closed[conn];
}
/* The steps in turn, then a publisher that has left. */
static void input_transport_close(int epoll) {
    (void)epoll;
    ++g_input_closes;
}
static input_result_t input_transport_recv(SRTSOCKET conn, int epoll, char *buf, int cap, int *len,
                                           char *reason, size_t reason_sz) {
    (void)conn;
    (void)epoll;
    if (g_next_step == g_step_count) return INPUT_CLOSED;
    const step_t *step = &g_steps[g_next_step++];
    if (step->before) step->before();
    if (step->result == INPUT_DATA) *len = snprintf(buf, (size_t)cap, "%s", step->data);
    if (step->result == INPUT_FAILED) snprintf(reason, reason_sz, "fake reason");
    return step->result;
}
const input_transport_t srt_input_transport = {
    .recv_op = "fake_recv",
    .open = input_transport_open,
    .connected = input_transport_connected,
    .recv = input_transport_recv,
    .close = input_transport_close,
};

/* ---- the scripted downstream ---- */

static int g_connects, g_connect_fails, g_send_fails;
static SRTSOCKET g_next_out;
static char g_sent[256];
static char g_out_streamid[64];

static SRTSOCKET output_transport_open(char *err, size_t err_sz) {
    (void)err;
    (void)err_sz;
    return g_next_out++;
}
static int output_transport_connect(SRTSOCKET sock, const output_target_t *target,
                                    const char *streamid, char *err, size_t err_sz) {
    (void)sock;
    (void)target;
    ++g_connects;
    snprintf(g_out_streamid, sizeof g_out_streamid, "%s", streamid);
    if (g_connect_fails) snprintf(err, err_sz, "fake refusal");
    return g_connect_fails ? -1 : 0;
}
static int output_transport_send(SRTSOCKET sock, const char *buf, int len, char *reason,
                                 size_t reason_sz) {
    CHECK(!g_closed[sock]);
    if (g_send_fails) {
        snprintf(reason, reason_sz, "fake send broken");
        return -1;
    }
    size_t used = strlen(g_sent);
    snprintf(g_sent + used, sizeof g_sent - used, "%.*s|", len, buf);
    return 0;
}
const output_transport_t srt_output_transport = {
    .send_op = "fake_send",
    .open = output_transport_open,
    .connect = output_transport_connect,
    .send = output_transport_send,
};

/* ---- the scripted reader ---- */

static char g_read[256];
static reader_send_result_t reader_send(SRTSOCKET sock, const char *buf, int len, char *reason,
                                        size_t reason_sz) {
    (void)reason;
    (void)reason_sz;
    if (sock != READER) return READER_SENT;
    size_t used = strlen(g_read);
    snprintf(g_read + used, sizeof g_read - used, "%.*s|", len, buf);
    return READER_SENT;
}
static int reader_connected(SRTSOCKET sock) {
    return !g_closed[sock];
}
static int reader_counters(SRTSOCKET sock, long long *dropped, long long *bytes_sent) {
    (void)sock;
    *dropped = *bytes_sent = 0;
    return 1;
}
static const reader_transport_t g_readers = {reader_send, reader_connected, reader_counters};

/* ---- the scripted publish hook and sampler ---- */

static int g_admits, g_admit_asks, g_allows, g_allow_asks;
static void (*g_while_asking)(void);
int publish_hook_admits(const publish_hook_t *hook, const char *streamid, const char *ip,
                        int port) {
    (void)streamid;
    (void)ip;
    (void)port;
    if (!hook->enabled) return 1;
    ++g_admit_asks;
    if (g_while_asking) g_while_asking();
    return g_admits;
}
int publish_hook_allows_reconnect(const publish_hook_t *hook, const char *streamid, const char *ip,
                                  int port) {
    (void)hook;
    (void)streamid;
    (void)ip;
    (void)port;
    ++g_allow_asks;
    return g_allows;
}

static int g_samples, g_final_samples;
static SRTSOCKET g_sampled_out;
static void record_sampled(SRTSOCKET input, SRTSOCKET output, void *ctx) {
    (void)ctx;
    CHECK(input == CONN || (input == SRT_INVALID_SOCK && g_closed[CONN]));
    CHECK(output == SRT_INVALID_SOCK || !g_closed[output]);
    g_sampled_out = output;
}
void update_stream_srt_counters(int slot, int force) {
    tracker_read_sockets(slot, record_sampled, NULL);
    ++g_samples;
    if (force) ++g_final_samples;
}

/* ---- the harness ---- */

static relay_stream_state_t *g_snap;
static output_target_t g_target;
static publish_hook_t g_hook;

static int active_streams(void) {
    char last_error[LAST_ERROR_MAX];
    int n = 0;
    stream_state_snapshot(g_snap, last_error, sizeof last_error);
    for (int i = 0; i < MAX_ACTIVE_SESSIONS; ++i)
        if (g_snap[i].streamid[0]) ++n;
    return n;
}

static void reset(const char *streamid) {
    tracker_init();
    for (int i = 0; i < MAX_ACTIVE_SESSIONS; ++i)
        stream_state_end(i);
    readers_init(&g_readers);
    g_now = 1000;
    g_running = g_connected = 1;
    g_log_count = 0;
    fake_close_reset();
    g_on_close = input_closed;
    g_on_input_close = NULL;
    snprintf(g_conn_streamid, sizeof g_conn_streamid, "%s", streamid);
    g_step_count = g_next_step = g_input_closes = 0;
    g_connects = g_connect_fails = g_send_fails = 0;
    g_next_out = 100;
    g_sent[0] = g_out_streamid[0] = g_read[0] = '\0';
    g_admits = g_allows = 1;
    g_admit_asks = g_allow_asks = 0;
    g_while_asking = NULL;
    g_samples = g_final_samples = 0;
    memset(&g_target, 0, sizeof g_target);
    memset(&g_hook, 0, sizeof g_hook);
}

/* One session from accept to its end; a NULL target serves readers. */
static void run(const output_target_t *target) {
    struct sockaddr_storage peer;
    memset(&peer, 0, sizeof peer);
    struct sockaddr_in *sin = (struct sockaddr_in *)&peer;
    sin->sin_family = AF_INET;
    sin->sin_port = htons(40000);
    inet_pton(AF_INET, "10.0.1.20", &sin->sin_addr);
    session_spawn(CONN, target, &g_hook, &peer);
    tracker_wait_all();
    CHECK(g_closed[CONN] == 1); /* however it ended */
    CHECK(g_input_closes == 1);
    for (SRTSOCKET s = 100; s < g_next_out; ++s)
        CHECK(g_closed[s] == 1);
}
static void forward(void) {
    run(&g_target);
}
static void serve(void) {
    run(NULL);
}

static void stop_relay(void) {
    g_running = 0;
}
static void publisher_leaves(void) {
    g_connected = 0;
}
static void a_minute_passes(void) {
    g_now += 60000;
}

/* ---- both modes ---- */

static void test_forwarding_passes_every_packet_on(void) {
    reset("cam");
    then(INPUT_DATA, "p1", NULL);
    then(INPUT_IDLE, NULL, NULL);
    then(INPUT_DATA, "p22", NULL);
    forward();
    CHECK_STR(g_sent, "p1|p22|");
    CHECK_STR(g_out_streamid, "cam");
    CHECK(g_connects == 1);
    CHECK(logged("Connection closed peer=10.0.1.20:40000 streamid=cam reason=input_disconnected "
                 "duration_ms=0 bytes_forwarded=5 packets_forwarded=2\n") == 1);
    CHECK(active_streams() == 0);
}

static void test_serving_passes_every_packet_on(void) {
    reset("cam");
    readers_add(READER, "cam", "127.0.0.1", 1);
    then(INPUT_DATA, "p1", NULL);
    then(INPUT_IDLE, NULL, NULL);
    then(INPUT_DATA, "p22", NULL);
    serve();
    CHECK_STR(g_read, "p1|p22|");
    CHECK(g_connects == 0);
    CHECK(logged("Connection closed peer=10.0.1.20:40000 streamid=cam reason=input_disconnected "
                 "duration_ms=0 bytes_received=5 packets_received=2\n") == 1);
    CHECK(active_streams() == 0);
}

/* Data and idle both sample, so a silent stream's legs are still followed, and the end does,
 * so a leg that left in the last second is still logged. */
static void test_the_counters_are_sampled_on_every_turn(void) {
    reset("cam");
    then(INPUT_DATA, "p1", NULL);
    then(INPUT_IDLE, NULL, NULL);
    forward();
    CHECK(g_samples - g_final_samples == 2 && g_final_samples == 1);
    CHECK(g_sampled_out == 100); /* the last one, while the output is still open */

    reset("cam");
    then(INPUT_DATA, "p1", NULL);
    then(INPUT_IDLE, NULL, NULL);
    serve();
    CHECK(g_samples - g_final_samples == 2 && g_final_samples == 1);
    CHECK(g_sampled_out == SRT_INVALID_SOCK);
}

static void ends_with(void (*mode)(void), input_result_t result, void (*before)(void),
                      const char *reason) {
    reset("cam");
    then(result, NULL, before);
    mode();
    CHECK(logged("Connection closed ") == 1);
    CHECK(logged(reason) == 1);
}

static void test_the_close_line_says_why(void) {
    void (*const modes[])(void) = {forward, serve};
    for (int i = 0; i < 2; ++i) {
        ends_with(modes[i], INPUT_CLOSED, NULL, "reason=input_disconnected ");
        ends_with(modes[i], INPUT_FAILED, NULL, "reason=input_error ");
        ends_with(modes[i], INPUT_IDLE, a_minute_passes, "reason=input_silent ");
        ends_with(modes[i], INPUT_IDLE, publisher_leaves, "reason=input_disconnected ");
        ends_with(modes[i], INPUT_IDLE, stop_relay, "reason=shutdown ");
    }
}

/* ---- before the stream ---- */

static void no_stream_yet(void) {
    CHECK(active_streams() == 0);
}

static void test_the_hook_is_asked_before_the_claim(void) {
    reset("cam");
    g_hook.enabled = 1;
    g_while_asking = no_stream_yet;
    then(INPUT_DATA, "p1", NULL);
    forward();
    CHECK(g_admit_asks == 1 && g_allow_asks == 0);
    CHECK_STR(g_sent, "p1|");
}

/* A refused publisher must not take over a stale stream. */
static void test_a_refused_publisher_leaves_a_stale_holder_alone(void) {
    reset("cam");
    int holder = tracker_register(11);
    CHECK(tracker_acquire_stream(holder, "cam") == 0);
    g_now += 2 * DUPLICATE_TAKEOVER_STALE_MS;
    g_hook.enabled = 1;
    g_admits = 0;
    struct sockaddr_storage peer;
    memset(&peer, 0, sizeof peer);
    session_spawn(CONN, &g_target, &g_hook, &peer);
    /* Not tracker_wait_all: the holder stays. */
    while (tracker_is_current(holder + 1, SRT_INVALID_SOCK, SRT_INVALID_SOCK))
        usleep(1000);
    CHECK(g_closed[CONN] == 1);
    CHECK(g_closed[11] == 0);
    CHECK(tracker_is_current(holder, 11, SRT_INVALID_SOCK));
    CHECK(g_connects == 0 && active_streams() == 1);
    CHECK(!logged("Connection closed"));
    tracker_release(holder, 11);
}

static int g_holder;
static void holder_keeps_sending(void) {
    record_stream_input_progress(g_holder);
}

/* In either mode: what it sends must not reach the holder's downstream or readers. */
static void a_duplicate_is_rejected(const output_target_t *target) {
    reset("cam");
    int holder = tracker_register(11);
    CHECK(tracker_acquire_stream(holder, "cam") == 0);
    g_holder = holder;
    g_on_sleep = holder_keeps_sending;
    then(INPUT_DATA, "p1", NULL);
    struct sockaddr_storage peer;
    memset(&peer, 0, sizeof peer);
    session_spawn(CONN, target, &g_hook, &peer);
    while (tracker_is_current(holder + 1, SRT_INVALID_SOCK, SRT_INVALID_SOCK))
        usleep(1000);
    CHECK(logged("Duplicate publisher rejected") == 1);
    CHECK(g_closed[CONN] == 1 && g_closed[11] == 0);
    CHECK(g_connects == 0 && g_next_step == 0);
    CHECK(!logged("Connection closed"));
    g_on_sleep = NULL;
    tracker_release(holder, 11);
}
static void test_a_rejected_duplicate_goes_no_further(void) {
    a_duplicate_is_rejected(&g_target);
    a_duplicate_is_rejected(NULL);
}

static void test_a_publisher_beyond_the_table_is_turned_away(void) {
    reset("cam");
    for (int i = 0; i < MAX_ACTIVE_SESSIONS; ++i)
        CHECK(tracker_register(1000 + i) >= 0);
    struct sockaddr_storage peer;
    memset(&peer, 0, sizeof peer);
    session_spawn(CONN, &g_target, &g_hook, &peer);
    CHECK(g_closed[CONN] == 1);
    CHECK(logged("Too many active sessions; rejecting connection") == 1);
    char last_error[LAST_ERROR_MAX];
    stream_state_snapshot(g_snap, last_error, sizeof last_error);
    CHECK_STR(last_error, "Too many active sessions; rejecting connection");
    for (int i = 0; i < MAX_ACTIVE_SESSIONS; ++i)
        tracker_release(i, 1000 + i);
}

static void test_a_session_that_ended_while_the_hook_was_asked_goes_no_further(void) {
    reset("cam");
    g_hook.enabled = 1;
    g_while_asking = publisher_leaves;
    forward();
    CHECK(g_connects == 0);
    CHECK(logged("Publisher dropped after the publish hook answered peer=10.0.1.20:40000 "
                 "reason=input_disconnected streamid=cam") == 1);

    reset("cam");
    g_hook.enabled = 1;
    g_while_asking = stop_relay;
    forward();
    CHECK(g_connects == 0);
    CHECK(logged("Publisher dropped after the publish hook answered peer=10.0.1.20:40000 "
                 "reason=shutdown streamid=cam") == 1);
}

static void test_a_publisher_without_a_streamid(void) {
    reset(""); /* is still forwarded */
    then(INPUT_DATA, "p1", NULL);
    forward();
    CHECK_STR(g_sent, "p1|");
    CHECK(logged("Connection closed peer=10.0.1.20:40000 streamid=(empty) ") == 1);

    reset(""); /* but no reader could ask for it */
    g_hook.enabled = 1;
    serve();
    CHECK(g_admit_asks == 0);
    CHECK(logged("Publisher refused peer=10.0.1.20:40000 reason=no_streamid") == 1);
    CHECK(!logged("Connection closed"));
}

/* ---- the downstream ---- */

static void test_a_downstream_that_is_down_does_not_end_the_session(void) {
    reset("cam");
    g_connect_fails = 1;
    then(INPUT_DATA, "p1", NULL);
    then(INPUT_DATA, "p2", a_minute_passes);
    then(INPUT_IDLE, NULL, NULL);
    forward();
    CHECK(g_connects == 2);
    CHECK(logged("reason=input_disconnected duration_ms=60000 bytes_forwarded=0 "
                 "packets_forwarded=0") == 1);
}

static void test_a_refused_reconnect_ends_the_session(void) {
    reset("cam");
    g_hook.enabled = 1;
    g_allows = 0;
    g_send_fails = 1;
    then(INPUT_DATA, "p1", NULL);
    then(INPUT_DATA, "p2", a_minute_passes);
    then(INPUT_DATA, "p3", NULL);
    forward();
    CHECK(g_connects == 1 && g_allow_asks == 1);
    CHECK(g_next_step == 2);
    CHECK(logged("reason=hook_refused ") == 1);
}

/* ---- the readers ---- */

static void a_reader_joins(void) {
    readers_add(READER + 1, "cam", "127.0.0.1", 2);
}

/* By the time the streamid is free for the next publisher, this session feeds nobody. */
static void test_the_readers_are_let_go_before_the_streamid(void) {
    reset("cam");
    then(INPUT_IDLE, NULL, a_reader_joins);
    serve();
    CHECK(logged("Reader joined peer=127.0.0.1:2 publisher=yes") == 1);

    reset("cam");
    g_on_input_close = a_reader_joins;
    serve();
    CHECK(logged("Reader joined peer=127.0.0.1:2 publisher=no") == 1);
}

int main(void) {
    g_snap = calloc(MAX_ACTIVE_SESSIONS, sizeof *g_snap);
    test_forwarding_passes_every_packet_on();
    test_serving_passes_every_packet_on();
    test_the_counters_are_sampled_on_every_turn();
    test_the_close_line_says_why();
    test_the_hook_is_asked_before_the_claim();
    test_a_refused_publisher_leaves_a_stale_holder_alone();
    test_a_rejected_duplicate_goes_no_further();
    test_a_publisher_beyond_the_table_is_turned_away();
    test_a_session_that_ended_while_the_hook_was_asked_goes_no_further();
    test_a_publisher_without_a_streamid();
    test_a_downstream_that_is_down_does_not_end_the_session();
    test_a_refused_reconnect_ends_the_session();
    test_the_readers_are_let_go_before_the_streamid();
    free(g_snap);
    TEST_SUMMARY("test_session");
}
