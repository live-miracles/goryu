#include "log_limit.h"

#include <pthread.h>
#include <stddef.h>

#include "log.h"
#include "runtime.h"

/* One lock for all limits: it is held for a few instructions, never while writing. */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
/* Every limit that was ever asked. They are statics and only added at the front, so the list
 * can be walked without the lock once its head was read. */
static log_limit_t *g_limits;

static void summarise(const log_limit_t *limit, long long suppressed) {
    if (suppressed == 0) return;
    relay_logf("%s: %lld more suppressed in the last %d s (rate limit)\n", limit->what, suppressed,
               limit->window_ms / 1000);
}

int log_limit_allow(log_limit_t *limit) {
    long long now = now_ms();
    pthread_mutex_lock(&g_mu);
    if (!limit->listed) {
        limit->listed = 1;
        limit->next = g_limits;
        g_limits = limit;
    }
    /* Before a new window starts, or the count would be reported as part of it. */
    long long suppressed = rate_window_take_suppressed(&limit->window, now, limit->window_ms);
    int allowed = rate_window_allow(&limit->window, now, limit->max, limit->window_ms);
    pthread_mutex_unlock(&g_mu);
    summarise(limit, suppressed);
    return allowed;
}

static void summarise_all(int open_windows_too) {
    long long now = now_ms();
    pthread_mutex_lock(&g_mu);
    log_limit_t *limit = g_limits;
    pthread_mutex_unlock(&g_mu);
    for (; limit; limit = limit->next) {
        /* A window of no length has always ended. */
        int window_ms = open_windows_too ? 0 : limit->window_ms;
        pthread_mutex_lock(&g_mu);
        long long suppressed = rate_window_take_suppressed(&limit->window, now, window_ms);
        pthread_mutex_unlock(&g_mu);
        summarise(limit, suppressed);
    }
}

void log_limit_tick(void) {
    summarise_all(0);
}

void log_limit_flush(void) {
    summarise_all(1);
}
