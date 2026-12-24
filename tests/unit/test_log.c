/* A log line (src/log.c): one timestamped line per call, written whole, with any
 * control character in it replaced, so text a caller chose (a streamid) cannot end the
 * line early and forge the next one or send escape sequences to a terminal. And the cap on
 * libsrt's own lines (ADR 0007). stderr is sent to a file and read back. */

#include "../../src/log.h"
#include "../../src/log_limit.h"
#include "test.h"

#include <stdlib.h>
#include <unistd.h>

#include <srt/srt.h>

/* ---- stubs for what log.c takes from libsrt and runtime.c ---- */

static long long g_now = 1000;
static int g_level = -1;
static SRT_LOG_HANDLER_FN *g_handler;

long long now_ms(void) {
    return g_now;
}
/* The real one is tested in test_handshake_log.c. */
int handshake_log_filter(int level, const char *message) {
    (void)level;
    return message && strstr(message, "rejecting") != NULL;
}
void srt_setloglevel(int ll) {
    g_level = ll;
}
void srt_setloghandler(void *opaque, SRT_LOG_HANDLER_FN *handler) {
    (void)opaque;
    g_handler = handler;
}

/* ---- the harness ---- */

static char g_path[64];
static char g_out[16384];
static size_t g_out_len;

/* Everything written to stderr since the last call. */
static const char *written(void) {
    fflush(stderr);
    FILE *f = fopen(g_path, "rb");
    g_out_len = fread(g_out, 1, sizeof g_out - 1, f);
    g_out[g_out_len] = '\0';
    fclose(f);
    if (!freopen(g_path, "w", stderr)) abort();
    return g_out;
}

static int count(const char *s, char c) {
    int n = 0;
    for (; *s; ++s)
        if (*s == c) ++n;
    return n;
}

/* ---- tests ---- */

static void test_a_line_is_timestamped(void) {
    relay_logf("Accepted plain SRT source peer=%s:%d streamid=%s\n", "10.0.1.20", 40000,
               "camera1/main");
    const char *out = written();
    /* "[YYYY-MM-DD HH:MM:SS.mmm] " */
    CHECK(out[0] == '[' && out[11] == ' ' && out[20] == '.' && out[24] == ']' && out[25] == ' ');
    CHECK_STR(out + 26, "Accepted plain SRT source peer=10.0.1.20:40000 streamid=camera1/main\n");
}

/* A newline in a streamid would start a line that looks like the relay's own. */
static void test_a_newline_in_a_value_cannot_start_a_line(void) {
    relay_logf("Connection closed streamid=%s reason=x\n",
               "a\n[2026-11-30 12:00:00.000] Duplicate publisher takeover for stale streamid=k");
    const char *out = written();
    CHECK(count(out, '\n') == 1 && out[g_out_len - 1] == '\n');
    CHECK(strstr(out, "streamid=a?[2026-11-30 12:00:00.000] Duplicate publisher takeover") != NULL);
}

/* Carriage return, escape, tab, DEL and the rest of the control characters. */
static void test_every_control_character_is_replaced(void) {
    relay_logf("streamid=%s\n", "r\r e\x1b[31m t\t d\x7f b\x01\x1f");
    CHECK_STR(written() + 26, "streamid=r? e?[31m t? d? b??\n");
}

/* Only control characters: a UTF-8 streamid is written as it is. */
static void test_utf8_is_kept(void) {
    relay_logf("streamid=%s\n", "caméra/日本");
    CHECK_STR(written() + 26, "streamid=caméra/日本\n");
}

/* A line longer than the buffer is cut and still ends the line. */
static void test_a_long_line_is_cut_and_still_ends(void) {
    char big[10000];
    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    relay_logf("streamid=%s\n", big);
    const char *out = written();
    CHECK(g_out_len > 1000 && g_out_len < sizeof big);
    CHECK(count(out, '\n') == 1 && out[g_out_len - 1] == '\n');
}

/* As libsrt calls it: the message ends with a newline of its own. */
static void srt_logs(const char *message) {
    g_handler(NULL, LOG_ERR, "core.cpp", 1, "SRT.cn", message);
}

static void test_a_libsrt_line_is_written_without_its_newline(void) {
    srt_logs("No room to store incoming packet\n");
    CHECK_STR(written() + 26, "srt[3] SRT.cn: No room to store incoming packet\n");
    srt_logs("two\nlines\n"); /* only the last one goes */
    CHECK_STR(written() + 26, "srt[3] SRT.cn: two?lines\n");
    g_handler(NULL, LOG_ERR, NULL, 0, NULL, NULL);
    CHECK_STR(written() + 26, "srt[3] ?: \n");
    g_now += 1000;
}

/* The incident behind the cap: 35 lines a second for 16 minutes starved the host. */
static void test_libsrt_lines_are_capped_for_the_whole_process(void) {
    CHECK(g_level == LOG_ERR);
    for (int i = 0; i < 35; ++i)
        srt_logs(i % 2 ? "No room to store incoming packet\n" : "RCV-DROPPED\n");
    CHECK(count(written(), '\n') == 20);

    g_now += 1000;
    log_limit_tick();
    CHECK_STR(written() + 26, "srt: 15 more suppressed in the last 1 s (rate limit)\n");
    srt_logs("RCV-DROPPED\n");
    CHECK(count(written(), '\n') == 1);
    g_now += 1000;
}

/* A flood of them would otherwise hide what else libsrt says. */
static void test_a_rejected_handshake_does_not_use_up_the_cap(void) {
    for (int i = 0; i < 50; ++i)
        srt_logs("@7: rejecting\n");
    CHECK_STR(written(), "");
    for (int i = 0; i < 20; ++i)
        srt_logs("RCV-DROPPED\n");
    CHECK(count(written(), '\n') == 20);
    g_now += 1000;
    log_limit_tick();
    CHECK_STR(written(), "");
}

int main(void) {
    snprintf(g_path, sizeof g_path, "/tmp/goryu-log-XXXXXX");
    int fd = mkstemp(g_path);
    close(fd);
    if (!freopen(g_path, "w", stderr)) return 2;
    test_a_line_is_timestamped();
    test_a_newline_in_a_value_cannot_start_a_line();
    test_every_control_character_is_replaced();
    test_utf8_is_kept();
    test_a_long_line_is_cut_and_still_ends();
    log_install_srt_cap();
    if (!g_handler) return 2;
    test_a_libsrt_line_is_written_without_its_newline();
    test_libsrt_lines_are_capped_for_the_whole_process();
    test_a_rejected_handshake_does_not_use_up_the_cap();
    remove(g_path);
    TEST_SUMMARY("test_log");
}
