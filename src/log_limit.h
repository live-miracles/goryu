#ifndef LOG_LIMIT_H
#define LOG_LIMIT_H

#include "ratelimit.h"

/* A kind of log line that something outside the relay can cause again and again (a caller
 * that reconnects in a loop): at most `max` of them per window, then one line that counts the
 * rest. Define one as a static with LOG_LIMIT; nothing has to be registered or freed. */
typedef struct log_limit {
    const char *what; /* names the lines in the summary */
    int max;
    int window_ms;
    /* log_limit.c's own, under its lock. */
    rate_window_t window;
    int listed;
    struct log_limit *next;
} log_limit_t;

#define LOG_LIMIT(what_, max_, window_ms_)                                                         \
    {.what = (what_), .max = (max_), .window_ms = (window_ms_)}

/* Whether one more line may be written; a 0 is counted. Any thread may call it. */
int log_limit_allow(log_limit_t *limit);

/* Writes "<what>: N more suppressed in the last <n> s (rate limit)" for every limit whose
 * window has ended. The accept loop calls it at least once a second, so the summary of a
 * burst that then goes quiet is still written. */
void log_limit_tick(void);

/* The same for windows still open: the last thing the relay logs at shutdown. */
void log_limit_flush(void);

#endif
