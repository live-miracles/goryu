#include "publish_hook.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "json_out.h"
#include "log.h"
#include "ratelimit.h"
#include "relay_common.h"
#include "runtime.h"
#include "timed_send.h"

/* The status and the byte that ends it: "HTTP/1.1 200 ". Nothing after it matters. */
#define STATUS_PREFIX_LEN 13

static int left_ms(long long deadline) {
    long long left = deadline - now_ms();
    return left > 0 ? (int)left : 0;
}

/* Waits for the socket until the deadline. Returns 1 when it is ready, else 0 with the
 * reason in cause. `doing` says what was being waited for. */
static int wait_until(int fd, short events, long long deadline, const char *doing, char *cause,
                      size_t cause_sz) {
    for (;;) {
        struct pollfd pfd = {.fd = fd, .events = events};
        int ready = poll(&pfd, 1, left_ms(deadline));
        if (ready > 0) return 1;
        if (ready == 0) {
            snprintf(cause, cause_sz, "timed out waiting for %s", doing);
            return 0;
        }
        if (errno != EINTR) {
            snprintf(cause, cause_sz, "poll: %s", strerror(errno));
            return 0;
        }
    }
}

static int connect_until(int fd, const publish_hook_t *hook, long long deadline, char *cause,
                         size_t cause_sz) {
    int err = 0;
    if (connect(fd, (const struct sockaddr *)&hook->addr, hook->addrlen) != 0) {
        err = errno;
        if (err == EINPROGRESS || err == EINTR) {
            if (!wait_until(fd, POLLOUT, deadline, "the connection", cause, cause_sz)) return 0;
            socklen_t len = sizeof err;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0) err = errno;
        }
    }
    if (err == 0) return 1;
    snprintf(cause, cause_sz, "connect: %s", strerror(err));
    return 0;
}

/* The whole request in memory the caller frees, or NULL when there is none to be had. */
static char *build_request(const publish_hook_t *hook, const char *streamid, const char *ip,
                           size_t *len) {
    char *body = NULL;
    size_t body_len = 0;
    FILE *f = open_memstream(&body, &body_len);
    if (!f) return NULL;
    int first = 1;
    fputc('{', f);
    json_str(f, &first, "streamid", streamid);
    json_str(f, &first, "ip", ip);
    fputc('}', f);
    if (fclose(f) != 0) {
        free(body);
        return NULL;
    }

    char *request = NULL;
    f = open_memstream(&request, len);
    if (!f) {
        free(body);
        return NULL;
    }
    fprintf(f,
            "POST %s HTTP/1.1\r\n"
            "Host: %s:%d\r\n"
            "User-Agent: goryu\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: %zu\r\n"
            "Connection: close\r\n"
            "\r\n"
            "%s",
            hook->path, hook->host, hook->port, body_len, body);
    free(body);
    if (fclose(f) != 0) {
        free(request);
        return NULL;
    }
    return request;
}

/* The status in "HTTP/1.x NNN" followed by a space or the end of the line, or 0. */
static int parse_status(const char *s) {
    if (strncmp(s, "HTTP/1.", 7) != 0 || (s[7] != '0' && s[7] != '1') || s[8] != ' ') return 0;
    if (s[9] < '1' || s[9] > '9' || s[10] < '0' || s[10] > '9' || s[11] < '0' || s[11] > '9')
        return 0;
    if (s[12] != ' ' && s[12] != '\r' && s[12] != '\n') return 0;
    return (s[9] - '0') * 100 + (s[10] - '0') * 10 + (s[11] - '0');
}

/* Reads until the status is there. Returns it, or 0 with the reason in cause. */
static int read_status(int fd, long long deadline, char *cause, size_t cause_sz) {
    /* Larger than the status needs, so that a short reply is taken whole and closing does
     * not reset the hook's connection. */
    char buf[1024];
    size_t used = 0;
    while (used < STATUS_PREFIX_LEN) {
        if (!wait_until(fd, POLLIN, deadline, "the reply", cause, cause_sz)) return 0;
        ssize_t n = recv(fd, buf + used, sizeof buf - used, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            snprintf(cause, cause_sz, "recv: %s", strerror(errno));
            return 0;
        }
        if (n == 0) {
            snprintf(cause, cause_sz, "connection closed without an HTTP status");
            return 0;
        }
        used += (size_t)n;
    }
    int status = parse_status(buf);
    if (status == 0) snprintf(cause, cause_sz, "the reply is not HTTP/1.x");
    return status;
}

/* One exchange on a socket the caller closes. Returns the status, or 0 with a cause. */
static int exchange(int fd, const publish_hook_t *hook, const char *request, size_t len,
                    long long deadline, char *cause, size_t cause_sz) {
    if (!connect_until(fd, hook, deadline, cause, cause_sz)) return 0;
    if (send_all_within(fd, request, len, left_ms(deadline)) != 0) {
        if (errno == ETIMEDOUT)
            snprintf(cause, cause_sz, "timed out sending the request");
        else
            snprintf(cause, cause_sz, "send: %s", strerror(errno));
        return 0;
    }
    return read_status(fd, deadline, cause, cause_sz);
}

publish_hook_reply_t publish_hook_ask(const publish_hook_t *hook, const char *streamid,
                                      const char *ip, int timeout_ms) {
    long long deadline = now_ms() + timeout_ms;
    publish_hook_reply_t reply;
    memset(&reply, 0, sizeof reply);
    reply.result = PUBLISH_HOOK_NO_ANSWER;

    size_t len = 0;
    char *request = build_request(hook, streamid, ip, &len);
    if (!request) {
        snprintf(reply.cause, sizeof reply.cause, "out of memory");
        return reply;
    }
    int fd = socket(hook->addr.ss_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        snprintf(reply.cause, sizeof reply.cause, "socket: %s", strerror(errno));
    } else {
        reply.status = exchange(fd, hook, request, len, deadline, reply.cause, sizeof reply.cause);
        close(fd);
    }
    free(request);

    if (reply.status == 200) {
        reply.result = PUBLISH_HOOK_OK;
    } else if (reply.status == 403) {
        reply.result = PUBLISH_HOOK_FORBIDDEN;
    } else if (reply.status != 0) {
        reply.result = PUBLISH_HOOK_OTHER_STATUS;
    }
    return reply;
}

/* Each kind of line has its own window, so a burst of one cannot hide the other. */
static pthread_mutex_t g_window_mu = PTHREAD_MUTEX_INITIALIZER;
static rate_window_t g_refused_window;
static rate_window_t g_failed_window;

static void log_suppressed(rate_window_t *window, const char *what) {
    pthread_mutex_lock(&g_window_mu);
    long long suppressed =
        rate_window_take_suppressed(window, now_ms(), PUBLISH_HOOK_LOG_WINDOW_MS);
    pthread_mutex_unlock(&g_window_mu);
    if (suppressed > 0) {
        relay_logf("%s: %lld more suppressed in the last %d s (rate limit)\n", what, suppressed,
                   PUBLISH_HOOK_LOG_WINDOW_MS / 1000);
    }
}

void publish_hook_log_tick(void) {
    log_suppressed(&g_refused_window, "Publisher refused");
    log_suppressed(&g_failed_window, "Publish hook failed");
}

/* Whether one more line fits the window. */
static int may_log(rate_window_t *window) {
    publish_hook_log_tick();
    pthread_mutex_lock(&g_window_mu);
    int emit = rate_window_allow(window, now_ms(), PUBLISH_HOOK_LOG_MAX_PER_WINDOW,
                                 PUBLISH_HOOK_LOG_WINDOW_MS);
    pthread_mutex_unlock(&g_window_mu);
    return emit;
}

/* In every line the streamid is last: it is the caller's text and could look like another
 * field. */

int publish_hook_admits(const publish_hook_t *hook, const char *streamid, const char *ip,
                        int port) {
    if (!hook->enabled) return 1;
    publish_hook_reply_t reply =
        publish_hook_ask(hook, streamid, ip, PUBLISH_HOOK_NEW_PUBLISHER_TIMEOUT_MS);
    if (reply.result == PUBLISH_HOOK_OK) return 1;
    if (!may_log(&g_refused_window)) return 0;

    if (reply.result == PUBLISH_HOOK_NO_ANSWER) {
        relay_logf("Publisher refused peer=%s:%d reason=hook_failed error=\"%s\" streamid=%s\n", ip,
                   port, reply.cause, streamid_or_empty(streamid));
    } else {
        relay_logf("Publisher refused peer=%s:%d reason=hook_refused status=%d streamid=%s\n", ip,
                   port, reply.status, streamid_or_empty(streamid));
    }
    return 0;
}

int publish_hook_allows_reconnect(const publish_hook_t *hook, const char *streamid, const char *ip,
                                  int port) {
    if (!hook->enabled) return 1;
    publish_hook_reply_t reply =
        publish_hook_ask(hook, streamid, ip, PUBLISH_HOOK_RECONNECT_TIMEOUT_MS);
    if (reply.result == PUBLISH_HOOK_FORBIDDEN) return 0;
    if (reply.result == PUBLISH_HOOK_OK || !may_log(&g_failed_window)) return 1;

    if (reply.result == PUBLISH_HOOK_NO_ANSWER) {
        relay_logf("Publish hook failed, reconnecting anyway peer=%s:%d error=\"%s\" streamid=%s\n",
                   ip, port, reply.cause, streamid_or_empty(streamid));
    } else {
        relay_logf("Publish hook failed, reconnecting anyway peer=%s:%d status=%d streamid=%s\n",
                   ip, port, reply.status, streamid_or_empty(streamid));
    }
    return 1;
}
