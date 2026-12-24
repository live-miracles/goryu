#include "srt_log.h"

#include <stdio.h>
#include <string.h>
#include <syslog.h>

#include "log.h"
#include "log_limit.h"
#include "net.h"

/* libsrt's longest streamid (MAX_SID_LENGTH) plus the terminator. */
#define HANDSHAKE_STREAMID_MAX 512

/* At most this many "Rejected handshake" lines per window; the rest are counted and
 * summarised. See docs/3-operations/1-reliability.md#rejected-handshakes. */
#define HANDSHAKE_LOG_MAX_PER_WINDOW 10
#define HANDSHAKE_LOG_WINDOW_MS 1000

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

static log_limit_t g_rejected_log =
    LOG_LIMIT("Rejected handshake", HANDSHAKE_LOG_MAX_PER_WINDOW, HANDSHAKE_LOG_WINDOW_MS);

int srt_log_handshake_hook(void *opaque, SRTSOCKET ns, int hsversion, const struct sockaddr *peer,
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
static void log_pending(const char *reason) {
    g_pending.valid = 0;
    if (log_limit_allow(&g_rejected_log)) {
        relay_logf("Rejected handshake peer=%s:%d reason=%s streamid=%s\n", g_pending.ip,
                   g_pending.port, reason, g_pending.streamid);
    }
}

void srt_log_handshake_refused(const char *reason) {
    if (g_pending.valid) log_pending(reason);
}

/* What the message says about a refused handshake, or NULL when it is not a refusal:
 * "passphrase" (the caller's key did not match), "encryption" (one side encrypts and the other
 * does not: a caller with no passphrase) or "other".
 *
 * Every refusal that is about the encryption goes through one of these messages in
 * libsrt 1.5.6 (core.cpp, interpretSrtHandshake). "KMREQ result abnornal" is printed for
 * a wrong key and for other key states alike, so the text cannot separate the two and
 * neither does the reason. A libsrt upgrade re-checks them: tests/unit/test_srt_log.c
 * and the passphrase scenarios of scripts/test-e2e.sh. */
static const char *reject_reason(const char *message) {
    if (!message || !strstr(message, "rejecting")) return NULL;
    if (strstr(message, "KMREQ result abnornal") || strstr(message, "KMRSP failed"))
        return "passphrase";
    if (strstr(message, "declares encryption") || strstr(message, "at compile time"))
        return "encryption";
    return "other";
}

/* Writes the "Rejected handshake" line when this is libsrt refusing the handshake the hook last
 * saw on this thread (an error with that socket's "@id:" that says "rejecting"), and returns 1:
 * the message is dealt with, whether or not the limit let the line out. */
static int log_refused_handshake(int level, const char *message) {
    if (level > LOG_ERR || !message || !g_pending.valid) return 0;
    char conid[24];
    snprintf(conid, sizeof conid, "@%d:", g_pending.sock);
    if (!strstr(message, conid)) return 0;
    const char *reason = reject_reason(message);
    if (!reason) return 0;

    /* Also if libsrt explains the refusal twice: the first line clears the record. */
    log_pending(reason);
    return 1;
}

/* libsrt's own internal logging, capped at the source.
 *
 * Incident (2026-09-29): a receive-queue backlog on a bonded leg made libsrt
 * log "No room to store incoming packet"/"RCV-DROPPED" once per affected
 * packet — ~35 lines/sec sustained for 16 minutes (34k+ lines from that one
 * message class alone). On a small host that log volume alone was enough
 * CPU/IO load to starve systemd-journald, which cascaded into every
 * D-Bus-dependent service (logind, resolved, networkd) going unresponsive —
 * taking SSH and the dashboard down with it, well beyond just this relay.
 *
 * Two layers of defense:
 *  1. srt_setloglevel(LOG_ERR) below stops libsrt from even formatting/
 *     emitting anything at WARNING or below — this is what the incident's
 *     message class was tagged at, so this alone would have prevented it.
 *  2. This handler is a hard backstop for whatever's still allowed through:
 *     a flat cap on total lines per second, regardless of level or message
 *     content, so no future high-volume message class (known or not) can
 *     reproduce the same failure. Excess lines are dropped, not queued —
 *     with a one-line "N more suppressed" summary once the window rolls
 *     over, so the fact that something was noisy is still visible without
 *     the volume itself being the danger. */
#define SRT_LOG_MAX_LINES_PER_SEC 20
#define SRT_LOG_WINDOW_MS 1000

static log_limit_t g_srt_log = LOG_LIMIT("srt", SRT_LOG_MAX_LINES_PER_SEC, SRT_LOG_WINDOW_MS);

static void srt_log_handler(void *opaque, int level, const char *file, int line, const char *area,
                            const char *message) {
    (void)opaque;
    (void)file;
    (void)line;

    /* A refused handshake gets its own line, with the caller's address and its own
     * bound, so it neither takes from the cap below nor is dropped by it. */
    if (log_refused_handshake(level, message)) return;

    if (log_limit_allow(&g_srt_log)) {
        const char *text = message ? message : "";
        /* libsrt ends it with a newline, which relay_logf would write as '?'. */
        size_t len = strlen(text);
        if (len > 0 && text[len - 1] == '\n') --len;
        relay_logf("srt[%d] %s: %.*s\n", level, area ? area : "?", (int)len, text);
    }
}

void srt_log_install(void) {
    srt_setloglevel(LOG_ERR);
    srt_setloghandler(NULL, srt_log_handler);
}
