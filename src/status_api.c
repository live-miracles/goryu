#include "status_api.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <srt/srt.h>

#include "log.h"
#include "log_limit.h"
#include "readers.h"
#include "relay_common.h"
#include "runtime.h"
#include "status_json.h"
#include "stream_state.h"
#include "timed_send.h"

/* The status port has no authentication, and one thread serves it. A client that
 * connects and sends nothing, or never reads the reply, must not hold that thread:
 * the endpoint would stall and so would shutdown, which joins it. Measured before
 * the limit: one idle local connection stopped the endpoint, and SIGTERM did not
 * stop the relay within 13 s. A real client sends its request at once. The limit
 * is for the request, and again for the whole reply. */
#define STATUS_CLIENT_TIMEOUT_S 2
/* The log lines about such clients: a poller stuck in a loop could otherwise write
 * one every STATUS_CLIENT_TIMEOUT_S, for as long as it runs. */
#define STATUS_LOG_MAX_PER_WINDOW 3
#define STATUS_LOG_WINDOW_MS 60000

static log_limit_t g_client_log =
    LOG_LIMIT("Status client", STATUS_LOG_MAX_PER_WINDOW, STATUS_LOG_WINDOW_MS);

/* A client that cannot be accepted (no file descriptors left) stays queued, so the port stays
 * ready: without a pause the thread used a whole core until one was free. */
#define STATUS_ERROR_PAUSE_MS 100
static log_limit_t g_accept_log =
    LOG_LIMIT("Status accept error", STATUS_LOG_MAX_PER_WINDOW, STATUS_LOG_WINDOW_MS);

static int g_status_port = 8081;
static long long g_started_at_ms = 0;
static int g_serving = 0;
static pthread_t g_thread;
static int g_started = 0;

/* No real request comes near it; the end of a longer one is left unread. */
#define STATUS_REQUEST_MAX 65536

/* Reads the request up to the empty line that ends it, and ignores what it says. It has to be
 * read: closing a socket with bytes unread resets the connection, and the client may lose the
 * reply. All of it gets STATUS_CLIENT_TIMEOUT_S, however slowly it comes. Returns 1 to answer
 * (also a request that is late or cut off), 0 when the client closed without sending any, or -1
 * when it sent none in time. */
static int read_request(int client_fd) {
    long long deadline = now_ms() + STATUS_CLIENT_TIMEOUT_S * 1000;
    int total = 0;
    int newlines = 0; /* in a row, "\r" aside */
    while (total < STATUS_REQUEST_MAX) {
        long long left = deadline - now_ms();
        struct pollfd pfd = {.fd = client_fd, .events = POLLIN};
        if (left <= 0 || poll(&pfd, 1, (int)left) <= 0) return total > 0 ? 1 : -1;

        char buf[1024];
        ssize_t n = recv(client_fd, buf, sizeof buf, MSG_DONTWAIT);
        if (n <= 0) return total > 0 ? 1 : (int)n;
        total += (int)n;
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == '\n' && ++newlines == 2) return 1;
            if (buf[i] != '\n' && buf[i] != '\r') newlines = 0;
        }
    }
    return 1;
}

/* Returns 0 when the whole response was sent, -1 when it was not (the client
 * stopped reading, or the connection failed). The response is built in memory first
 * (at most one entry per session table slot) so that sending it has one deadline;
 * through stdio on the socket every buffer flush would wait for the client again. */
static int write_status_response(int client_fd) {
    /* The whole session table, about 1.5 MB: static, not on the stack. A thread's stack
     * is sized from the process's stack limit, and under a limit of 1 MB the first status
     * request overflowed it and crashed the relay. Only the status thread calls this, one
     * client at a time, so the buffer is not shared. */
    static relay_stream_state_t states[MAX_ACTIVE_SESSIONS];
    static reader_status_t readers[MAX_READERS]; /* the same: about 300 KB */
    char last_error[LAST_ERROR_MAX];
    long long updated_at_ms = wall_ms();

    stream_state_snapshot(states, last_error, sizeof last_error);
    int reader_count = g_serving ? readers_snapshot(readers) : 0;

    char *body = NULL;
    size_t body_len = 0;
    FILE *f = open_memstream(&body, &body_len);
    if (!f) return -1;

    fputs("HTTP/1.1 200 OK\r\n"
          "Content-Type: application/json\r\n"
          "Cache-Control: no-store\r\n"
          "Connection: close\r\n"
          "\r\n",
          f);

    status_snapshot_t snap = {
        .pid = (long long)getpid(),
        .started_at_ms = g_started_at_ms,
        .updated_at_ms = updated_at_ms,
        .last_error = last_error,
        .states = states,
        .serving = g_serving,
        .readers = readers,
        .reader_count = reader_count,
    };
    status_json_write(f, &snap);
    if (fclose(f) != 0) {
        free(body);
        return -1;
    }
    int rc = send_all_within(client_fd, body, body_len, STATUS_CLIENT_TIMEOUT_S * 1000);
    free(body);
    return rc;
}

static void *status_http_main(void *arg) {
    (void)arg;

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        set_last_errorf("status socket(): %s", strerror(errno));
        relay_logf("status socket(): %s\n", strerror(errno));
        return NULL;
    }

    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons((unsigned short)g_status_port);

    if (bind(srv, (struct sockaddr *)&sa, sizeof sa) < 0) {
        set_last_errorf("status bind :%d failed: %s", g_status_port, strerror(errno));
        relay_logf("status bind :%d failed: %s\n", g_status_port, strerror(errno));
        close(srv);
        return NULL;
    }
    if (listen(srv, 16) < 0) {
        set_last_errorf("status listen failed: %s", strerror(errno));
        relay_logf("status listen failed: %s\n", strerror(errno));
        close(srv);
        return NULL;
    }

    relay_logf("Status HTTP listening on 127.0.0.1:%d\n", g_status_port);

    while (relay_running()) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(srv, &rfds);
        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        int ready = select(srv + 1, &rfds, NULL, NULL, &tv);

        if (ready <= 0) continue;

        int client = accept(srv, NULL, NULL);
        if (client < 0) {
            int error = errno;
            set_last_errorf("status accept(): %s", strerror(error));
            if (log_limit_allow(&g_accept_log)) {
                relay_logf("status accept(): %s\n", strerror(error));
            }
            sleep_ms(STATUS_ERROR_PAUSE_MS);
            continue;
        }

        int request = read_request(client);
        const char *problem = NULL;
        if (request < 0) {
            problem = "sent no request";
        } else if (request > 0 && write_status_response(client) != 0) {
            problem = "did not read the response";
        } /* request == 0: the client closed without a request (a port probe); nothing to say */
        if (problem && log_limit_allow(&g_client_log)) {
            relay_logf("Status client %s within %d s, dropped\n", problem, STATUS_CLIENT_TIMEOUT_S);
        }
        close(client);
    }

    close(srv);
    return NULL;
}

void status_server_start(int port, long long started_at_ms, int serving) {
    g_status_port = port;
    g_started_at_ms = started_at_ms;
    g_serving = serving;
    g_started = pthread_create(&g_thread, NULL, status_http_main, NULL) == 0;
    if (!g_started) {
        set_last_errorf("pthread_create(status) failed");
        relay_logf("pthread_create(status) failed\n");
    }
}

void status_server_join(void) {
    if (g_started) pthread_join(g_thread, NULL);
}
