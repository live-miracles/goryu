/* The status server (src/status_api.c), over real loopback connections: what each kind of
 * client gets, that one which stalls is dropped, what is logged about it, and a port that is
 * taken. The JSON itself is test_status_json.c's. */

#include "../../src/log_limit.h"
#include "../../src/readers.h"
#include "../../src/runtime.h"
#include "../../src/status_api.h"
#include "../../src/status_json.h"
#include "fake_log.h"
#include "test.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* ---- what the server uses; what its thread writes is read once it has been joined ---- */

static atomic_int g_running;
static atomic_llong g_clock_skew_ms; /* added to step over a log window */
long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000 + g_clock_skew_ms;
}
long long wall_ms(void) {
    return 1700000000000LL;
}
int relay_running(void) {
    return g_running;
}
void sleep_ms(int ms) {
    usleep((useconds_t)ms * 1000);
}

static char g_last_error[LAST_ERROR_MAX];
void set_last_errorf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_error, sizeof g_last_error, fmt, ap);
    va_end(ap);
}

void stream_state_snapshot(relay_stream_state_t *out, char *last_error, size_t last_error_len) {
    memset(out, 0, sizeof out[0] * MAX_ACTIVE_SESSIONS);
    snprintf(last_error, last_error_len, "an error");
}
int readers_snapshot(reader_status_t *out) {
    memset(out, 0, sizeof out[0] * MAX_READERS);
    return 7;
}

static atomic_int g_padding; /* bytes added to the body */
void status_json_write(FILE *f, const status_snapshot_t *snap) {
    fprintf(f, "started=%lld error=%s serving=%d readers=%d ", snap->started_at_ms,
            snap->last_error, snap->serving, snap->reader_count);
    for (int i = 0; i < g_padding; ++i)
        fputc('x', f);
    fputs("end\n", f);
}

/* ---- the server and its clients ---- */

static int g_port;

/* A socket bound to a free loopback port, which g_port is set to. */
static int take_a_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof sa;
    if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(fd, 1) != 0 ||
        getsockname(fd, (struct sockaddr *)&sa, &len) != 0) {
        perror("taking a port");
        exit(2);
    }
    g_port = ntohs(sa.sin_port);
    return fd;
}

/* Connects to the status port on `ip`; -1 when refused. No read or write waits over 10 s. */
static int connect_to(const char *ip) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct timeval limit = {.tv_sec = 10};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    int small = 4096; /* so that a client that stops reading is soon noticed */
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons((unsigned short)g_port)};
    inet_pton(AF_INET, ip, &sa.sin_addr);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0) return fd;
    close(fd);
    return -1;
}

static void start_server(int serving) {
    close(take_a_port());
    g_log_count = 0;
    g_last_error[0] = '\0';
    g_padding = 0;
    g_running = 1;
    status_server_start(g_port, 1234, serving);
    for (int i = 0; i < 500; ++i) {
        int fd = connect_to("127.0.0.1"); /* and leaves without a request: a port probe */
        if (fd >= 0) {
            close(fd);
            return;
        }
        usleep(10000);
    }
    puts("the status server did not start");
    exit(2);
}

/* Ends the server; the log and g_last_error may be read afterwards. The next test starts with
 * new log windows. */
static void stop_server(void) {
    g_running = 0;
    status_server_join();
    log_limit_flush();
    g_clock_skew_ms += 120000;
}

static int client_sending(const char *request) {
    int fd = connect_to("127.0.0.1");
    CHECK(fd >= 0);
    CHECK(send(fd, request, strlen(request), MSG_NOSIGNAL) == (ssize_t)strlen(request));
    return fd;
}

/* The start of what comes until the server closes. Returns the bytes in all, or -1 when the
 * connection failed instead of ending. Closes fd. */
static long read_reply(int fd, char *start, size_t size) {
    static char buf[65536];
    long total = 0;
    ssize_t n;
    start[0] = '\0';
    while ((n = recv(fd, buf, sizeof buf, 0)) > 0) {
        size_t used = strlen(start);
        snprintf(start + used, size - used, "%.*s", (int)n, buf);
        total += n;
    }
    close(fd);
    return n == 0 ? total : -1;
}

static int answers(void) {
    char reply[1024];
    return read_reply(client_sending("GET /status HTTP/1.1\r\n\r\n"), reply, sizeof reply) > 0;
}

/* ---- tests ---- */

static void test_the_reply(void) {
    char reply[1024];
    start_server(0);
    CHECK(read_reply(client_sending("GET /status HTTP/1.1\r\nHost: a\r\n\r\n"), reply,
                     sizeof reply) > 0);
    CHECK_STR(reply, "HTTP/1.1 200 OK\r\n"
                     "Content-Type: application/json\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n"
                     "\r\n"
                     "started=1234 error=an error serving=0 readers=0 end\n");
    stop_server();
    CHECK(g_last_error[0] == '\0');
}

static void test_the_readers_are_listed_when_serving(void) {
    char reply[1024];
    start_server(1);
    CHECK(read_reply(client_sending("GET / HTTP/1.1\r\n\r\n"), reply, sizeof reply) > 0);
    CHECK(strstr(reply, "serving=1 readers=7") != NULL);
    stop_server();
}

/* ADR 0013: 127.0.0.2 is this host too, and reaches a port bound to every interface. */
static void test_only_127_0_0_1_is_served(void) {
    start_server(0);
    int fd = connect_to("127.0.0.2");
    CHECK(fd < 0);
    if (fd >= 0) close(fd);
    stop_server();
}

/* A cut-off request still gets its reply, and a port probe nothing: neither is worth a line. */
static void test_a_client_that_leaves_early_is_not_logged(void) {
    char reply[1024];
    start_server(0);
    int fd = client_sending("GET /status");
    shutdown(fd, SHUT_WR);
    CHECK(read_reply(fd, reply, sizeof reply) > 0);
    for (int i = 0; i < 5; ++i)
        close(connect_to("127.0.0.1"));
    CHECK(answers()); /* so all of them have been handled */
    stop_server();
    CHECK(logged("Status client") == 0);
}

/* The one thread that serves the port must come free again, or shutdown would wait for it. */
static void test_a_client_that_stalls_is_dropped(void) {
    start_server(0);

    int silent = connect_to("127.0.0.1");
    long long start = now_ms();
    CHECK(answers());
    long long took = now_ms() - start;
    CHECK(took >= 1500 && took < 5000);
    close(silent);

    g_padding = 16 * 1024 * 1024; /* more than the socket buffers hold */
    int stuck = client_sending("GET /status HTTP/1.1\r\n\r\n");
    char first;
    CHECK(recv(stuck, &first, 1, 0) == 1); /* its reply has begun */
    g_padding = 0;
    start = now_ms();
    CHECK(answers());
    took = now_ms() - start;
    CHECK(took >= 1500 && took < 5000);
    close(stuck);

    stop_server();
    CHECK(logged("Status client sent no request within 2 s, dropped") == 1);
    CHECK(logged("Status client did not read the response within 2 s, dropped") == 1);
}

static void test_a_large_reply_arrives_whole(void) {
    char reply[1024];
    start_server(0);
    g_padding = 4 * 1024 * 1024;
    CHECK(read_reply(client_sending("GET / HTTP/1.1\r\n\r\n"), reply, sizeof reply) >
          4 * 1024 * 1024);
    stop_server();
    CHECK(logged("Status client") == 0);
}

/* Clients that reset the connection fail at once, so they are the quickest to repeat. */
static void test_lines_about_clients_are_limited(void) {
    start_server(0);
    for (int i = 0; i < 8; ++i) {
        int fd = connect_to("127.0.0.1");
        struct linger reset = {.l_onoff = 1, .l_linger = 0};
        setsockopt(fd, SOL_SOCKET, SO_LINGER, &reset, sizeof reset);
        close(fd);
    }
    CHECK(answers());
    stop_server();
    CHECK(logged("Status client sent no request") == 3);
    CHECK(logged("Status client: 5 more suppressed in the last 60 s (rate limit)") == 1);
}

/* The relay goes on without its status port, and says why there is none. */
static void test_a_port_that_is_taken(void) {
    int holder = take_a_port();
    char expected[128];
    snprintf(expected, sizeof expected, "status bind :%d failed: Address already in use", g_port);
    g_log_count = 0;
    g_running = 1;
    status_server_start(g_port, 1234, 0);
    status_server_join(); /* returns although the relay runs */
    CHECK_STR(g_last_error, expected);
    CHECK(logged(expected) == 1);
    close(holder);
}

int main(void) {
    test_the_reply();
    test_the_readers_are_listed_when_serving();
    test_only_127_0_0_1_is_served();
    test_a_client_that_leaves_early_is_not_logged();
    test_a_client_that_stalls_is_dropped();
    test_a_large_reply_arrives_whole();
    test_lines_about_clients_are_limited();
    test_a_port_that_is_taken();
    TEST_SUMMARY("status_api");
}
