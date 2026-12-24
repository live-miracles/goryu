/* The log line for a handshake libsrt refuses (src/handshake_log.c): the address comes
 * from the listen callback, the reason from libsrt's own error line, and the line is
 * written only when both belong to the same socket. relay_logf and the clock are
 * stubbed. */

#include "../../src/handshake_log.h"
#include "test.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ---- stubs ---- */

static long long g_now = 1000;
long long now_ms(void) {
    return g_now;
}

static char g_log[8192];
void relay_logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    size_t len = strlen(g_log);
    vsnprintf(g_log + len, sizeof g_log - len, fmt, ap);
    va_end(ap);
}

static const char *take_log(void) {
    static char out[8192];
    memcpy(out, g_log, sizeof out);
    g_log[0] = '\0';
    return out;
}

static int lines(const char *s) {
    int n = 0;
    for (; *s; ++s)
        if (*s == '\n') ++n;
    return n;
}

/* ---- helpers ---- */

static void hook(SRTSOCKET ns, const char *ip, int port, const char *streamid) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    inet_pton(AF_INET, ip, &sa.sin_addr);
    CHECK(handshake_log_hook(NULL, ns, 5, (struct sockaddr *)&sa, streamid) == 0);
}

/* libsrt's own wording, as printed by the 1.5.6 handler: a timestamp and thread name,
 * then "@<socket>:" and the message. */
static const char *kmreq(SRTSOCKET ns) {
    static char m[256];
    snprintf(m, sizeof m,
             "13:57:13.849071/SRT:RcvQ:w1*E:SRT.cn: @%d: interpretSrtHandshake: KMREQ result "
             "abnornal - rejecting per enforced encryption",
             ns);
    return m;
}

static const char *no_key(SRTSOCKET ns) {
    static char m[256];
    snprintf(m, sizeof m,
             "13:57:13.867943/SRT:RcvQ:w1*E:SRT.cn: @%d: HS EXT: Agent declares encryption, but "
             "Peer does not - rejecting connection per enforced encryption.",
             ns);
    return m;
}

/* ---- tests ---- */

static void test_the_reason_is_read_from_libsrts_message(void) {
    CHECK_STR(handshake_reject_reason(kmreq(1)), "passphrase");
    CHECK_STR(handshake_reject_reason("@1: KMRSP failed - rejecting connection as per enforced "
                                      "encryption."),
              "passphrase");
    CHECK_STR(handshake_reject_reason(no_key(1)), "encryption");
    CHECK_STR(handshake_reject_reason("@1: HS KMREQ: Peer declares encryption, but agent does "
                                      "not - rejecting per enforced encryption"),
              "encryption");
    CHECK_STR(handshake_reject_reason("@1: HS EXT: some other check failed - "
                                      "rejecting connection"),
              "other");
    CHECK(handshake_reject_reason("@1: some unrelated error") == NULL);
    CHECK(handshake_reject_reason(NULL) == NULL);
}

static void test_a_wrong_passphrase_is_logged_with_peer_and_streamid(void) {
    take_log();
    hook(100, "10.0.1.20", 40123, "camera1/main");
    CHECK(handshake_log_filter(LOG_ERR, kmreq(100)) == 1);
    CHECK_STR(take_log(),
              "Rejected handshake peer=10.0.1.20:40123 reason=passphrase streamid=camera1/main\n");
}

static void test_a_missing_passphrase_is_logged_as_encryption(void) {
    take_log();
    hook(101, "10.0.1.21", 40124, "camera2/main");
    CHECK(handshake_log_filter(LOG_ERR, no_key(101)) == 1);
    CHECK_STR(take_log(),
              "Rejected handshake peer=10.0.1.21:40124 reason=encryption streamid=camera2/main\n");
}

static void test_an_empty_or_missing_streamid_is_logged_empty(void) {
    take_log();
    hook(102, "10.0.1.22", 1, NULL);
    CHECK(handshake_log_filter(LOG_ERR, kmreq(102)) == 1);
    CHECK_STR(take_log(), "Rejected handshake peer=10.0.1.22:1 reason=passphrase streamid=\n");
}

static void test_a_line_for_another_socket_never_names_this_peer(void) {
    /* libsrt can refuse a handshake without calling the hook. Its line must not borrow the
     * address of the last handshake the hook saw, which may be an accepted publisher. */
    take_log();
    hook(103, "10.0.1.23", 40125, "accepted/stream");
    CHECK(handshake_log_filter(LOG_ERR, kmreq(999)) == 0);
    CHECK_STR(take_log(), "");
    /* and the pending handshake is still there for its own line */
    CHECK(handshake_log_filter(LOG_ERR, kmreq(103)) == 1);
    CHECK(strstr(take_log(), "peer=10.0.1.23:40125") != NULL);
}

static void test_a_socket_id_that_only_starts_the_same_does_not_match(void) {
    take_log();
    hook(5, "10.0.1.24", 1, "a");
    CHECK(handshake_log_filter(LOG_ERR, kmreq(56)) == 0);
    CHECK_STR(take_log(), "");
}

static void test_one_line_per_handshake(void) {
    take_log();
    hook(104, "10.0.1.25", 1, "a");
    CHECK(handshake_log_filter(LOG_ERR, kmreq(104)) == 1);
    CHECK(handshake_log_filter(LOG_ERR, kmreq(104)) == 0);
    CHECK_STR(take_log(), "Rejected handshake peer=10.0.1.25:1 reason=passphrase streamid=a\n");
}

static void test_a_line_that_is_not_an_error_or_not_a_rejection_is_left_alone(void) {
    take_log();
    hook(105, "10.0.1.26", 1, "a");
    CHECK(handshake_log_filter(LOG_WARNING, kmreq(105)) == 0);
    CHECK(handshake_log_filter(LOG_ERR, "13:57:13/SRT:RcvQ:w1*E:SRT.cn: @105: some other error") ==
          0);
    CHECK(handshake_log_filter(LOG_ERR, NULL) == 0);
    CHECK_STR(take_log(), "");
}

static void test_a_flood_is_bounded_and_summarised(void) {
    take_log();
    g_now = 100000; /* a new window, far from the earlier tests */
    for (int i = 0; i < HANDSHAKE_LOG_MAX_PER_WINDOW + 5; ++i) {
        hook(200 + i, "10.0.1.27", 1000 + i, "flood");
        CHECK(handshake_log_filter(LOG_ERR, kmreq(200 + i)) == 1);
    }
    const char *out = take_log();
    CHECK(lines(out) == HANDSHAKE_LOG_MAX_PER_WINDOW);

    /* the window is still open: nothing is reported yet */
    handshake_log_tick();
    CHECK_STR(take_log(), "");

    /* the window ends and the burst goes quiet: the tick alone reports what was dropped,
     * once */
    g_now += HANDSHAKE_LOG_WINDOW_MS + 1;
    handshake_log_tick();
    CHECK_STR(take_log(), "Rejected handshake: 5 more suppressed in the last 1 s (rate limit)\n");
    handshake_log_tick();
    CHECK_STR(take_log(), "");
}

static void test_a_libsrt_line_also_reports_a_finished_window(void) {
    take_log();
    g_now = 200000;
    for (int i = 0; i < HANDSHAKE_LOG_MAX_PER_WINDOW + 2; ++i) {
        hook(400 + i, "10.0.1.28", 1, "flood");
        handshake_log_filter(LOG_ERR, kmreq(400 + i));
    }
    take_log();
    g_now += HANDSHAKE_LOG_WINDOW_MS + 1;
    CHECK(handshake_log_filter(LOG_ERR, "13:57:13/SRT:RcvQ:w1*E:SRT.cn: @1: unrelated") == 0);
    CHECK_STR(take_log(), "Rejected handshake: 2 more suppressed in the last 1 s (rate limit)\n");
}

static void test_a_peer_of_another_family_does_not_crash(void) {
    take_log();
    struct sockaddr sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_family = AF_UNSPEC;
    CHECK(handshake_log_hook(NULL, 300, 5, &sa, "x") == 0);
    CHECK(handshake_log_hook(NULL, 301, 5, NULL, "x") == 0);
    CHECK(handshake_log_filter(LOG_ERR, kmreq(301)) == 1);
    CHECK_STR(take_log(), "Rejected handshake peer=:0 reason=passphrase streamid=x\n");
}

static void test_a_refusal_by_the_callback_is_logged_once_under_the_same_window(void) {
    take_log();
    g_now = 300000;
    hook(500, "127.0.0.1", 40200, "camera1/main");
    handshake_log_refused("group");
    handshake_log_refused("group");
    CHECK_STR(take_log(),
              "Rejected handshake peer=127.0.0.1:40200 reason=group streamid=camera1/main\n");

    for (int i = 0; i < HANDSHAKE_LOG_MAX_PER_WINDOW + 3; ++i) {
        hook(501 + i, "127.0.0.1", 1, "flood");
        handshake_log_refused("group");
    }
    CHECK(lines(take_log()) == HANDSHAKE_LOG_MAX_PER_WINDOW - 1);
    g_now += HANDSHAKE_LOG_WINDOW_MS + 1;
    handshake_log_tick();
    CHECK_STR(take_log(), "Rejected handshake: 4 more suppressed in the last 1 s (rate limit)\n");
}

int main(void) {
    test_the_reason_is_read_from_libsrts_message();
    test_a_wrong_passphrase_is_logged_with_peer_and_streamid();
    test_a_missing_passphrase_is_logged_as_encryption();
    test_an_empty_or_missing_streamid_is_logged_empty();
    test_a_line_for_another_socket_never_names_this_peer();
    test_a_socket_id_that_only_starts_the_same_does_not_match();
    test_one_line_per_handshake();
    test_a_line_that_is_not_an_error_or_not_a_rejection_is_left_alone();
    test_a_flood_is_bounded_and_summarised();
    test_a_libsrt_line_also_reports_a_finished_window();
    test_a_peer_of_another_family_does_not_crash();
    test_a_refusal_by_the_callback_is_logged_once_under_the_same_window();
    TEST_SUMMARY("test_handshake_log");
}
