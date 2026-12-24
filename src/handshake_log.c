#include "handshake_log.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>

#include "log.h"
#include "net.h"
#include "ratelimit.h"
#include "runtime.h"

/* libsrt's longest streamid (MAX_SID_LENGTH) plus the terminator. */
#define HANDSHAKE_STREAMID_MAX 512

/* The handshake the hook saw last on this thread. libsrt logs a refusal from the same
 * thread and the same function (newConnection) that called the hook, so the socket id in
 * the line is enough to tell this handshake's refusal from any other line. */
static __thread struct {
    int valid;
    SRTSOCKET sock;
    char ip[64];
    int port;
    char streamid[HANDSHAKE_STREAMID_MAX + 1];
} g_pending;

static pthread_mutex_t g_window_mu = PTHREAD_MUTEX_INITIALIZER;
static rate_window_t g_window;

int handshake_log_hook(void *opaque, SRTSOCKET ns, int hsversion, const struct sockaddr *peer,
                       const char *streamid) {
    (void)opaque;
    (void)hsversion;

    g_pending.valid = 1;
    g_pending.sock = ns;
    g_pending.ip[0] = '\0';
    g_pending.port = 0;
    g_pending.streamid[0] = '\0';

    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof ss);
    if (peer && peer->sa_family == AF_INET)
        memcpy(&ss, peer, sizeof(struct sockaddr_in));
    else if (peer && peer->sa_family == AF_INET6)
        memcpy(&ss, peer, sizeof(struct sockaddr_in6));
    format_leg_addr(&ss, g_pending.ip, sizeof g_pending.ip, &g_pending.port);

    if (streamid) snprintf(g_pending.streamid, sizeof g_pending.streamid, "%s", streamid);
    return 0;
}

/* One line per handshake, within the window. */
static void log_pending(const char *reason, long long now) {
    g_pending.valid = 0;

    pthread_mutex_lock(&g_window_mu);
    int emit =
        rate_window_allow(&g_window, now, HANDSHAKE_LOG_MAX_PER_WINDOW, HANDSHAKE_LOG_WINDOW_MS);
    pthread_mutex_unlock(&g_window_mu);
    if (emit) {
        relay_logf("Rejected handshake peer=%s:%d reason=%s streamid=%s\n", g_pending.ip,
                   g_pending.port, reason, g_pending.streamid);
    }
}

void handshake_log_refused(const char *reason) {
    long long now = now_ms();
    handshake_log_tick();
    if (g_pending.valid) log_pending(reason, now);
}

/* Every refusal that is about the encryption goes through one of these messages in
 * libsrt 1.5.6 (core.cpp, interpretSrtHandshake). "KMREQ result abnornal" is printed for
 * a wrong key and for other key states alike, so the text cannot separate the two and
 * neither does the reason. A libsrt upgrade re-checks them: tests/unit/test_handshake_log.c
 * and the passphrase scenarios of scripts/test-e2e.sh. */
const char *handshake_reject_reason(const char *message) {
    if (!message || !strstr(message, "rejecting")) return NULL;
    if (strstr(message, "KMREQ result abnornal") || strstr(message, "KMRSP failed"))
        return "passphrase";
    if (strstr(message, "declares encryption") || strstr(message, "at compile time"))
        return "encryption";
    return "other";
}

void handshake_log_tick(void) {
    pthread_mutex_lock(&g_window_mu);
    long long suppressed =
        rate_window_take_suppressed(&g_window, now_ms(), HANDSHAKE_LOG_WINDOW_MS);
    pthread_mutex_unlock(&g_window_mu);
    if (suppressed > 0) {
        relay_logf("Rejected handshake: %lld more suppressed in the last %d s (rate limit)\n",
                   suppressed, HANDSHAKE_LOG_WINDOW_MS / 1000);
    }
}

int handshake_log_filter(int level, const char *message) {
    long long now = now_ms();
    handshake_log_tick();

    if (level > LOG_ERR || !message || !g_pending.valid) return 0;
    char conid[24];
    snprintf(conid, sizeof conid, "@%d:", g_pending.sock);
    if (!strstr(message, conid)) return 0;
    const char *reason = handshake_reject_reason(message);
    if (!reason) return 0;

    /* Also if libsrt explains the refusal twice: the first line clears the record. */
    log_pending(reason, now);
    return 1;
}
