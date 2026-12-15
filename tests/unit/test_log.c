/* A log line (src/log.c): one timestamped line per call, written whole, with any
 * control character in it replaced, so text a caller chose (a streamid) cannot end the
 * line early and forge the next one or send escape sequences to a terminal. stderr is
 * sent to a file and read back. */

#include "../../src/log.h"
#include "test.h"

#include <stdlib.h>
#include <unistd.h>

#include <srt/srt.h>

/* ---- stubs for what log.c takes from libsrt and runtime.c ---- */

long long now_ms(void) {
    return 1000;
}
int handshake_log_filter(int level, const char *message) {
    (void)level;
    (void)message;
    return 0;
}
void srt_setloglevel(int ll) {
    (void)ll;
}
void srt_setloghandler(void *opaque, SRT_LOG_HANDLER_FN *handler) {
    (void)opaque;
    (void)handler;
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
    remove(g_path);
    TEST_SUMMARY("test_log");
}
