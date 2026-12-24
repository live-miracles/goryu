#ifndef FAKE_LOG_H
#define FAKE_LOG_H

/* log.c's relay_logf, captured. A line that does not fit fails the test: a dropped one
 * would let a check that something was not logged pass. */

#include "../../src/log.h"
#include "test.h"

#include <stdarg.h>
#include <string.h>

#define FAKE_LOG_LINES 4096

static char g_log[FAKE_LOG_LINES][512];
static int g_log_count;

void relay_logf(const char *fmt, ...) {
    int len = -1;
    if (g_log_count < FAKE_LOG_LINES) {
        va_list ap;
        va_start(ap, fmt);
        len = vsnprintf(g_log[g_log_count], sizeof g_log[0], fmt, ap);
        va_end(ap);
    }
    if (len < 0 || len >= (int)sizeof g_log[0]) {
        ++g_failures;
        printf("  FAIL log capture cannot hold line %d: %s", g_log_count + 1, fmt);
        return;
    }
    ++g_log_count;
}

/* How many captured lines hold `text`. */
__attribute__((unused)) static int logged(const char *text) {
    int n = 0;
    for (int i = 0; i < g_log_count; ++i)
        if (strstr(g_log[i], text)) ++n;
    return n;
}

#endif
