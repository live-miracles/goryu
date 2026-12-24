/* The lines that are written at most so often (src/log_limit.c): how many get through, and
 * that what was left out is always counted in the log, also when the burst goes quiet or the
 * relay stops. relay_logf and the clock are stubbed. */

#include "../../src/log_limit.h"
#include "test.h"

#include <stdarg.h>

static long long g_now = 1000;
long long now_ms(void) {
    return g_now;
}

static char g_log[1024];
void relay_logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    size_t used = strlen(g_log);
    vsnprintf(g_log + used, sizeof g_log - used, fmt, ap);
    va_end(ap);
}
/* What was logged since the last call. */
static const char *take_log(void) {
    static char out[sizeof g_log];
    memcpy(out, g_log, sizeof out);
    g_log[0] = '\0';
    return out;
}

static log_limit_t g_a = LOG_LIMIT("Kind a", 3, 10000);
static log_limit_t g_b = LOG_LIMIT("Kind b", 1, 1000);

/* A burst of `n` lines; returns how many were allowed. */
static int burst(log_limit_t *limit, int n) {
    int allowed = 0;
    for (int i = 0; i < n; ++i)
        allowed += log_limit_allow(limit);
    return allowed;
}

static void test_each_kind_has_its_own_limit(void) {
    CHECK(burst(&g_a, 8) == 3);
    CHECK(burst(&g_b, 3) == 1);
    CHECK_STR(take_log(), "");
}

static void test_a_burst_that_goes_quiet_is_counted_once_its_window_ends(void) {
    log_limit_tick();
    CHECK_STR(take_log(), ""); /* both windows are open */
    g_now += 1000;
    log_limit_tick();
    CHECK_STR(take_log(), "Kind b: 2 more suppressed in the last 1 s (rate limit)\n");
    g_now += 9000;
    log_limit_tick();
    CHECK_STR(take_log(), "Kind a: 5 more suppressed in the last 10 s (rate limit)\n");
    log_limit_tick();
    CHECK_STR(take_log(), "");
}

static void test_the_next_line_reports_the_window_before_it(void) {
    CHECK(burst(&g_b, 4) == 1);
    g_now += 1000;
    CHECK(burst(&g_b, 1) == 1);
    CHECK_STR(take_log(), "Kind b: 3 more suppressed in the last 1 s (rate limit)\n");
}

static void test_a_flush_does_not_wait_for_the_window(void) {
    CHECK(burst(&g_a, 5) == 3);
    log_limit_flush();
    CHECK_STR(take_log(), "Kind a: 2 more suppressed in the last 10 s (rate limit)\n");
    log_limit_flush();
    CHECK_STR(take_log(), "");
}

int main(void) {
    test_each_kind_has_its_own_limit();
    test_a_burst_that_goes_quiet_is_counted_once_its_window_ends();
    test_the_next_line_reports_the_window_before_it();
    test_a_flush_does_not_wait_for_the_window();
    TEST_SUMMARY("test_log_limit");
}
