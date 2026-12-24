/* What libsrt logs, as it reaches Goryu's log (src/srt_log.c): the cap for the whole process
 * (ADR 0007), and the line for a refused handshake (ADR 0018), whose address comes from the
 * listen callback and whose reason comes from libsrt's own error line. Messages go in where
 * libsrt hands them over: the handler that srt_log_install() gave it. */

#include "../../src/log_limit.h"
#include "../../src/srt_log.h"
#include "fake_clock.h"
#include "fake_log.h"
#include "test.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>

/* ---- stubs for libsrt ---- */

static int g_level = -1;
static SRT_LOG_HANDLER_FN *g_handler;

void srt_setloglevel(int ll) {
    g_level = ll;
}
void srt_setloghandler(void *opaque, SRT_LOG_HANDLER_FN *handler) {
    (void)opaque;
    g_handler = handler;
}

/* ---- helpers ---- */

/* An empty log and a new window for every limit. */
static void start(void) {
    g_now += 100000;
    log_limit_tick();
    g_log_count = 0;
}

/* As libsrt calls it: the message ends with a newline of its own. */
static void srt_logs_at(int level, const char *message) {
    char line[512];
    snprintf(line, sizeof line, "%s\n", message);
    g_handler(NULL, level, "core.cpp", 1, "SRT.cn", line);
}
static void srt_logs(const char *message) {
    srt_logs_at(LOG_ERR, message);
}

/* The log is this one line; then it is empty. */
static void check_only_line(const char *expected) {
    CHECK(g_log_count == 1);
    CHECK_STR(g_log_count ? g_log[0] : "", expected);
    g_log_count = 0;
}

static void hook(SRTSOCKET ns, const char *ip, int port, const char *streamid) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    inet_pton(AF_INET, ip, &sa.sin_addr);
    CHECK(srt_log_handshake_hook(NULL, ns, 5, (struct sockaddr *)&sa, streamid) == 0);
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

/* ---- libsrt's own lines ---- */

static void test_a_line_is_written_without_libsrts_newline(void) {
    start();
    srt_logs("No room to store incoming packet");
    check_only_line("srt[3] SRT.cn: No room to store incoming packet\n");
    srt_logs("two\nlines"); /* only the last one goes; relay_logf writes the other as '?' */
    check_only_line("srt[3] SRT.cn: two\nlines\n");
    g_handler(NULL, LOG_ERR, NULL, 0, NULL, NULL);
    check_only_line("srt[3] ?: \n");
}

/* The incident behind the cap: 35 lines a second for 16 minutes starved the host. */
static void test_the_lines_are_capped_for_the_whole_process(void) {
    CHECK(g_level == LOG_ERR);
    start();
    for (int i = 0; i < 35; ++i)
        srt_logs(i % 2 ? "No room to store incoming packet" : "RCV-DROPPED");
    CHECK(g_log_count == 20);

    g_log_count = 0;
    g_now += 1000;
    log_limit_tick();
    check_only_line("srt: 15 more suppressed in the last 1 s (rate limit)\n");
    srt_logs("RCV-DROPPED");
    CHECK(g_log_count == 1);
}

/* A flood of them would otherwise hide what else libsrt says, and the other way round. */
static void test_rejected_handshakes_and_the_cap_do_not_share_a_limit(void) {
    start();
    for (int i = 0; i < 50; ++i) {
        hook(1000 + i, "10.0.1.27", 1, "flood");
        srt_logs(kmreq(1000 + i));
    }
    CHECK(logged("Rejected handshake peer=") == 10 && g_log_count == 10);
    for (int i = 0; i < 25; ++i)
        srt_logs("RCV-DROPPED");
    CHECK(logged("RCV-DROPPED") == 20);

    start();
    for (int i = 0; i < 25; ++i)
        srt_logs("RCV-DROPPED");
    hook(1100, "10.0.1.28", 1, "a");
    srt_logs(kmreq(1100));
    CHECK(logged("Rejected handshake peer=10.0.1.28:1 ") == 1);
}

/* ---- rejected handshakes ---- */

/* The reason written for a message about the handshake the hook saw. */
static void check_reason(const char *text, const char *reason) {
    char message[256], expected[128];
    start();
    hook(1, "10.0.1.20", 40123, "camera1/main");
    snprintf(message, sizeof message, "13:57:13.849071/SRT:RcvQ:w1*E:SRT.cn: @1: %s", text);
    srt_logs(message);
    snprintf(expected, sizeof expected,
             "Rejected handshake peer=10.0.1.20:40123 reason=%s streamid=camera1/main\n", reason);
    check_only_line(expected);
}

static void test_the_reason_is_read_from_libsrts_message(void) {
    check_reason("interpretSrtHandshake: KMREQ result abnornal - rejecting per enforced encryption",
                 "passphrase");
    check_reason("KMRSP failed - rejecting connection as per enforced encryption.", "passphrase");
    check_reason("HS EXT: Agent declares encryption, but Peer does not - rejecting connection per "
                 "enforced encryption.",
                 "encryption");
    check_reason("HS KMREQ: Peer declares encryption, but agent does not - rejecting per enforced "
                 "encryption",
                 "encryption");
    check_reason("HS EXT: some other check failed - rejecting connection", "other");
}

static void test_an_empty_or_missing_streamid_is_logged_empty(void) {
    start();
    hook(102, "10.0.1.22", 1, NULL);
    srt_logs(kmreq(102));
    check_only_line("Rejected handshake peer=10.0.1.22:1 reason=passphrase streamid=\n");
}

/* libsrt can refuse a handshake without calling the hook. Its line must not borrow the
 * address of the last handshake the hook saw, which may be an accepted publisher. */
static void test_a_line_for_another_socket_never_names_this_peer(void) {
    start();
    hook(103, "10.0.1.23", 40125, "accepted/stream");
    srt_logs(kmreq(999));
    CHECK(logged("srt[3] ") == 1 && !logged("Rejected") && !logged("10.0.1.23"));
    /* and the pending handshake is still there for its own line */
    srt_logs(kmreq(103));
    CHECK(logged("Rejected handshake peer=10.0.1.23:40125") == 1);
}

static void test_a_socket_id_that_only_starts_the_same_does_not_match(void) {
    start();
    hook(5, "10.0.1.24", 1, "a");
    srt_logs(kmreq(56));
    CHECK(logged("srt[3] ") == 1 && !logged("Rejected"));
}

static void test_one_line_per_handshake(void) {
    start();
    hook(104, "10.0.1.25", 1, "a");
    srt_logs(kmreq(104));
    check_only_line("Rejected handshake peer=10.0.1.25:1 reason=passphrase streamid=a\n");
    srt_logs(kmreq(104)); /* a second line about it is one of libsrt's */
    CHECK(logged("srt[3] ") == 1 && !logged("Rejected"));
}

static void test_a_line_that_is_not_an_error_or_not_a_rejection_is_libsrts(void) {
    start();
    hook(105, "10.0.1.26", 1, "a");
    srt_logs_at(LOG_WARNING, kmreq(105));
    srt_logs("13:57:13/SRT:RcvQ:w1*E:SRT.cn: @105: some other error");
    g_handler(NULL, LOG_ERR, NULL, 0, NULL, NULL);
    CHECK(logged("srt[") == 3 && !logged("Rejected"));
}

static void test_a_flood_is_bounded_and_summarised(void) {
    start();
    for (int i = 0; i < 15; ++i) {
        hook(200 + i, "10.0.1.27", 1000 + i, "flood");
        srt_logs(kmreq(200 + i));
    }
    CHECK(g_log_count == 10);

    /* the window is still open: nothing is reported yet */
    g_log_count = 0;
    log_limit_tick();
    CHECK(g_log_count == 0);

    /* the window ends and the burst goes quiet: the tick alone reports what was dropped,
     * once */
    g_now += 1000;
    log_limit_tick();
    check_only_line("Rejected handshake: 5 more suppressed in the last 1 s (rate limit)\n");
    log_limit_tick();
    CHECK(g_log_count == 0);
}

static void test_a_peer_of_another_family_does_not_crash(void) {
    start();
    struct sockaddr sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_family = AF_UNSPEC;
    CHECK(srt_log_handshake_hook(NULL, 300, 5, &sa, "x") == 0);
    CHECK(srt_log_handshake_hook(NULL, 301, 5, NULL, "x") == 0);
    srt_logs(kmreq(301));
    check_only_line("Rejected handshake peer=:0 reason=passphrase streamid=x\n");
}

static void test_a_refusal_by_the_callback_is_logged_once_under_the_same_window(void) {
    start();
    hook(500, "127.0.0.1", 40200, "camera1/main");
    srt_log_handshake_refused("group");
    srt_log_handshake_refused("group");
    check_only_line("Rejected handshake peer=127.0.0.1:40200 reason=group streamid=camera1/main\n");

    for (int i = 0; i < 13; ++i) {
        hook(501 + i, "127.0.0.1", 1, "flood");
        srt_log_handshake_refused("group");
    }
    CHECK(g_log_count == 9);
    g_log_count = 0;
    g_now += 1000;
    log_limit_tick();
    check_only_line("Rejected handshake: 4 more suppressed in the last 1 s (rate limit)\n");
}

int main(void) {
    srt_log_install();
    if (!g_handler) return 2;
    test_a_line_is_written_without_libsrts_newline();
    test_the_lines_are_capped_for_the_whole_process();
    test_rejected_handshakes_and_the_cap_do_not_share_a_limit();
    test_the_reason_is_read_from_libsrts_message();
    test_an_empty_or_missing_streamid_is_logged_empty();
    test_a_line_for_another_socket_never_names_this_peer();
    test_a_socket_id_that_only_starts_the_same_does_not_match();
    test_one_line_per_handshake();
    test_a_line_that_is_not_an_error_or_not_a_rejection_is_libsrts();
    test_a_flood_is_bounded_and_summarised();
    test_a_peer_of_another_family_does_not_crash();
    test_a_refusal_by_the_callback_is_logged_once_under_the_same_window();
    TEST_SUMMARY("test_srt_log");
}
