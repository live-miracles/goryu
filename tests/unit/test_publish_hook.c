/* Asking the publish hook (src/publish_hook.c), against a real TCP server on loopback: the
 * request it gets, what each reply comes to, and the one deadline over everything. */

#include "../../src/log.h"
#include "../../src/log_limit.h"
#include "../../src/publish_hook.h"
#include "../../src/runtime.h"
#include "test.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* The real clock, plus what a test adds to step over a log window. */
static long long g_clock_skew_ms;
long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000 + g_clock_skew_ms;
}

static char g_log[16384];
void relay_logf(const char *fmt, ...) {
    size_t used = strlen(g_log);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_log + used, sizeof g_log - used, fmt, ap);
    va_end(ap);
}

/* ---- a hook that answers one connection as scripted ---- */

typedef struct server {
    int fd;
    pthread_t tid;
    const char *reply; /* written after the request; NULL to hold the connection silently */
    int byte_delay_ms; /* between the bytes of the reply */
    char request[16384];
} server_t;

static int listen_on_loopback(int backlog, int *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof sa;
    if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(fd, backlog) != 0 ||
        getsockname(fd, (struct sockaddr *)&sa, &len) != 0) {
        perror("test server");
        exit(2);
    }
    *port = ntohs(sa.sin_port);
    return fd;
}

static publish_hook_t hook_at(int port) {
    publish_hook_t hook;
    memset(&hook, 0, sizeof hook);
    struct sockaddr_in *sa = (struct sockaddr_in *)&hook.addr;
    sa->sin_family = AF_INET;
    sa->sin_port = htons((unsigned short)port);
    sa->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    hook.addrlen = sizeof *sa;
    hook.enabled = 1;
    hook.port = port;
    snprintf(hook.host, sizeof hook.host, "hook.example");
    snprintf(hook.path, sizeof hook.path, "/publish?token=sekret");
    return hook;
}

static void *serve(void *arg) {
    server_t *s = arg;
    int c = accept(s->fd, NULL, NULL);
    size_t used = 0;
    size_t want = sizeof s->request - 1;
    while (used < want) {
        ssize_t n = recv(c, s->request + used, want - used, 0);
        if (n <= 0) break;
        used += (size_t)n;
        s->request[used] = '\0';
        char *body = strstr(s->request, "\r\n\r\n");
        char *length = strstr(s->request, "Content-Length: ");
        if (body && length) want = (size_t)(body + 4 - s->request) + (size_t)atoi(length + 16);
    }
    if (s->reply) {
        for (const char *p = s->reply; *p; ++p) {
            if (send(c, p, 1, MSG_NOSIGNAL) != 1) break;
            if (s->byte_delay_ms) usleep((useconds_t)s->byte_delay_ms * 1000);
        }
    } else {
        char byte;
        while (recv(c, &byte, 1, 0) > 0) /* until the caller gives up */
            ;
    }
    close(c);
    return NULL;
}

static publish_hook_t start_server(server_t *s, const char *reply, int byte_delay_ms) {
    memset(s, 0, sizeof *s);
    s->reply = reply;
    s->byte_delay_ms = byte_delay_ms;
    int port;
    s->fd = listen_on_loopback(4, &port);
    pthread_create(&s->tid, NULL, serve, s);
    return hook_at(port);
}

static void stop_server(server_t *s) {
    pthread_join(s->tid, NULL);
    close(s->fd);
}

/* One question to a hook that replies `reply`. */
static publish_hook_reply_t ask_replying(const char *reply) {
    server_t s;
    publish_hook_t hook = start_server(&s, reply, 0);
    publish_hook_reply_t got = publish_hook_ask(&hook, "camera1/main", "10.0.1.20", 2000);
    stop_server(&s);
    return got;
}

static int open_fds(void) {
    int n = 0;
    DIR *d = opendir("/proc/self/fd");
    while (d && readdir(d))
        ++n;
    if (d) closedir(d);
    return n;
}

/* ---- setting it up ---- */

static void test_setting_up(void) {
    publish_hook_t hook;
    g_log[0] = '\0';
    CHECK(publish_hook_init(&hook, "127.0.0.1", 9000, "/publish?token=sekret") == 0);
    const struct sockaddr_in *sa = (const struct sockaddr_in *)&hook.addr;
    CHECK(hook.enabled && hook.port == 9000 && hook.addrlen == sizeof *sa);
    CHECK(sa->sin_addr.s_addr == htonl(INADDR_LOOPBACK) && ntohs(sa->sin_port) == 9000);
    CHECK_STR(hook.host, "127.0.0.1");
    CHECK_STR(hook.path, "/publish?token=sekret");
    /* the path may hold a token */
    CHECK_STR(g_log, "Publish hook on: asking 127.0.0.1:9000 about each new publisher\n");

    g_log[0] = '\0';
    CHECK(publish_hook_init(&hook, "", 0, "") == 0);
    CHECK(!hook.enabled);
    CHECK_STR(g_log, "Publish hook off\n");

    g_log[0] = '\0';
    CHECK(publish_hook_init(&hook, "a..b", 9000, "/sekret") == -1); /* no name to look up */
    CHECK(!hook.enabled);
    CHECK(strstr(g_log, "getaddrinfo failed for publish_hook a..b:9000") &&
          !strstr(g_log, "sekret"));
    g_log[0] = '\0';
}

/* ---- asking ---- */

static void test_the_request(void) {
    server_t s;
    publish_hook_t hook = start_server(&s, "HTTP/1.1 200 OK\r\n\r\n", 0);
    publish_hook_reply_t got = publish_hook_ask(&hook, "camera1/main", "10.0.1.20", 2000);
    stop_server(&s);
    CHECK(got.result == PUBLISH_HOOK_OK);
    CHECK(strncmp(s.request, "POST /publish?token=sekret HTTP/1.1\r\n", 37) == 0);
    char host[64];
    snprintf(host, sizeof host, "\r\nHost: hook.example:%d\r\n", hook.port);
    CHECK(strstr(s.request, host) != NULL);
    CHECK(strstr(s.request, "\r\nContent-Type: application/json\r\n") != NULL);
    CHECK(strstr(s.request, "\r\nContent-Length: 44\r\n") != NULL);
    CHECK(strstr(s.request, "\r\nConnection: close\r\n") != NULL);
    const char *body = strstr(s.request, "\r\n\r\n");
    CHECK_STR(body ? body + 4 : "", "{\"streamid\":\"camera1/main\",\"ip\":\"10.0.1.20\"}");
}

static void check_body(const char *streamid, const char *expected) {
    server_t s;
    publish_hook_t hook = start_server(&s, "HTTP/1.1 200 OK\r\n\r\n", 0);
    publish_hook_ask(&hook, streamid, "10.0.1.20", 2000);
    stop_server(&s);
    const char *body = strstr(s.request, "\r\n\r\n");
    CHECK_STR(body ? body + 4 : "", expected);
}

/* The streamid goes as the publisher sent it, and cannot break out of its string. */
static void test_the_streamid_is_escaped_and_not_interpreted(void) {
    check_body(
        "a\",\"ip\":\"1.2.3.4\\\r\n\x01",
        "{\"streamid\":\"a\\\",\\\"ip\\\":\\\"1.2.3.4\\\\\\r\\n\\u0001\",\"ip\":\"10.0.1.20\"}");
    check_body("#!::r=live/key,m=publish",
               "{\"streamid\":\"#!::r=live/key,m=publish\",\"ip\":\"10.0.1.20\"}");
    check_body("caf\xc3\xa9", "{\"streamid\":\"caf\xc3\xa9\",\"ip\":\"10.0.1.20\"}");
    check_body("", "{\"streamid\":\"\",\"ip\":\"10.0.1.20\"}");
}

/* Every character escaped to six: the longest body there can be still goes out whole. */
static void test_the_longest_streamid(void) {
    char streamid[1024];
    memset(streamid, 1, sizeof streamid - 1);
    streamid[sizeof streamid - 1] = '\0';
    server_t s;
    publish_hook_t hook = start_server(&s, "HTTP/1.1 200 OK\r\n\r\n", 0);
    publish_hook_reply_t got = publish_hook_ask(&hook, streamid, "10.0.1.20", 2000);
    stop_server(&s);
    CHECK(got.result == PUBLISH_HOOK_OK);
    const char *body = strstr(s.request, "\r\n\r\n");
    CHECK(body &&
          strlen(body + 4) == 1023 * 6 + strlen("{\"streamid\":\"\",\"ip\":\"10.0.1.20\"}"));
}

static void test_the_status_decides(void) {
    const struct {
        const char *reply;
        publish_hook_result_t result;
        int status;
    } cases[] = {
        {"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", PUBLISH_HOOK_OK, 200},
        {"HTTP/1.0 200 OK\r\n\r\n", PUBLISH_HOOK_OK, 200},
        {"HTTP/1.1 200\r\n\r\n", PUBLISH_HOOK_OK, 200},
        {"HTTP/1.1 200 \r\n\r\n", PUBLISH_HOOK_OK, 200},
        /* the body is ignored, whatever it says */
        {"HTTP/1.1 200 OK\r\n\r\n{\"code\": 403}", PUBLISH_HOOK_OK, 200},
        {"HTTP/1.1 403 Forbidden\r\n\r\n", PUBLISH_HOOK_FORBIDDEN, 403},
        {"HTTP/1.1 201 Created\r\n\r\n", PUBLISH_HOOK_OTHER_STATUS, 201},
        {"HTTP/1.1 204 No Content\r\n\r\n", PUBLISH_HOOK_OTHER_STATUS, 204},
        {"HTTP/1.1 302 Found\r\nLocation: /ok\r\n\r\n", PUBLISH_HOOK_OTHER_STATUS, 302},
        {"HTTP/1.1 401 Unauthorized\r\n\r\n", PUBLISH_HOOK_OTHER_STATUS, 401},
        {"HTTP/1.1 500 Oops\r\n\r\n", PUBLISH_HOOK_OTHER_STATUS, 500},
        {"", PUBLISH_HOOK_NO_ANSWER, 0},
        {"HTTP/1.1 20", PUBLISH_HOOK_NO_ANSWER, 0},
        {"HTTP/1.1 200", PUBLISH_HOOK_NO_ANSWER, 0},
        {"HTTP/1.1 2000 OK\r\n\r\n", PUBLISH_HOOK_NO_ANSWER, 0},
        {"HTTP/1.1 200OK\r\n\r\n", PUBLISH_HOOK_NO_ANSWER, 0},
        {"HTTP/1.1  200 OK\r\n\r\n", PUBLISH_HOOK_NO_ANSWER, 0},
        {"HTTP/1.1 +20 OK\r\n\r\n", PUBLISH_HOOK_NO_ANSWER, 0},
        {"HTTP/1.1 099 OK\r\n\r\n", PUBLISH_HOOK_NO_ANSWER, 0},
        {"HTTP/2.0 200 OK\r\n\r\n", PUBLISH_HOOK_NO_ANSWER, 0},
        {"SSH-2.0-OpenSSH_9.6 200 \r\n", PUBLISH_HOOK_NO_ANSWER, 0},
        {"\r\nHTTP/1.1 200 OK\r\n\r\n", PUBLISH_HOOK_NO_ANSWER, 0},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        publish_hook_reply_t got = ask_replying(cases[i].reply);
        CHECK(got.result == cases[i].result);
        CHECK(got.status == cases[i].status);
        CHECK((got.cause[0] != '\0') == (cases[i].result == PUBLISH_HOOK_NO_ANSWER));
        if (got.result != cases[i].result) printf("    reply was [%s]\n", cases[i].reply);
    }
}

static void test_a_hook_that_is_down_fails_at_once(void) {
    int port;
    close(listen_on_loopback(1, &port)); /* a port nothing listens on */
    publish_hook_t hook = hook_at(port);
    long long start = now_ms();
    publish_hook_reply_t got = publish_hook_ask(&hook, "a", "10.0.1.20", 2000);
    CHECK(now_ms() - start < 500);
    CHECK(got.result == PUBLISH_HOOK_NO_ANSWER);
    CHECK(strstr(got.cause, "Connection refused") != NULL);
}

static void check_timed_out(publish_hook_reply_t got, long long took, int timeout_ms) {
    CHECK(got.result == PUBLISH_HOOK_NO_ANSWER && got.status == 0);
    CHECK(strstr(got.cause, "timed out") != NULL);
    CHECK(took >= timeout_ms - 5);
    CHECK(took < timeout_ms + 300);
}

static void test_a_hook_that_never_answers_is_given_up_on(void) {
    server_t s;
    publish_hook_t hook = start_server(&s, NULL, 0);
    long long start = now_ms();
    publish_hook_reply_t got = publish_hook_ask(&hook, "a", "10.0.1.20", 400);
    long long took = now_ms() - start;
    stop_server(&s); /* returns because the connection was closed */
    check_timed_out(got, took, 400);
}

/* A full accept queue drops the SYN, which is what an unreachable host looks like. */
static void test_a_connect_that_hangs_is_given_up_on(void) {
    int port, filler[4];
    int srv = listen_on_loopback(0, &port);
    publish_hook_t hook = hook_at(port);
    for (int i = 0; i < 4; ++i) {
        filler[i] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        (void)!connect(filler[i], (struct sockaddr *)&hook.addr, hook.addrlen);
    }
    usleep(50000);
    long long start = now_ms();
    publish_hook_reply_t got = publish_hook_ask(&hook, "a", "10.0.1.20", 400);
    check_timed_out(got, now_ms() - start, 400);
    CHECK(strstr(got.cause, "connect") != NULL);
    for (int i = 0; i < 4; ++i)
        close(filler[i]);
    close(srv);
}

/* The deadline is over the whole question: a byte now and then does not restart it. */
static void test_a_reply_that_trickles_does_not_extend_the_deadline(void) {
    server_t s;
    publish_hook_t hook = start_server(&s, "HTTP/1.1 200 OK\r\n\r\n", 100);
    long long start = now_ms();
    publish_hook_reply_t got = publish_hook_ask(&hook, "a", "10.0.1.20", 500);
    long long took = now_ms() - start;
    stop_server(&s);
    check_timed_out(got, took, 500);

    /* the same trickle inside the deadline is a good reply */
    hook = start_server(&s, "HTTP/1.1 200 OK\r\n\r\n", 20);
    got = publish_hook_ask(&hook, "a", "10.0.1.20", 2000);
    stop_server(&s);
    CHECK(got.result == PUBLISH_HOOK_OK);
}

static void test_no_descriptor_is_left_open(void) {
    int before = open_fds();
    ask_replying("HTTP/1.1 200 OK\r\n\r\n");
    ask_replying("HTTP/1.1 403 Forbidden\r\n\r\n");
    ask_replying("nonsense that is not HTTP\r\n");
    ask_replying("");
    test_a_hook_that_is_down_fails_at_once();
    test_a_hook_that_never_answers_is_given_up_on();
    test_a_connect_that_hangs_is_given_up_on();
    CHECK(open_fds() == before);
}

/* ---- admitting a new publisher ---- */

static int admitted(const char *reply) {
    server_t s;
    publish_hook_t hook = start_server(&s, reply, 0);
    int ok = publish_hook_admits(&hook, "camera1/main", "10.0.1.20", 5000);
    stop_server(&s);
    return ok;
}

static void test_without_a_hook_everyone_is_admitted_and_nothing_is_asked(void) {
    int port;
    int srv = listen_on_loopback(4, &port);
    publish_hook_t hook = hook_at(port);
    hook.enabled = 0;
    g_log[0] = '\0';
    CHECK(publish_hook_admits(&hook, "camera1/main", "10.0.1.20", 5000) == 1);
    struct pollfd pfd = {.fd = srv, .events = POLLIN};
    CHECK(poll(&pfd, 1, 100) == 0); /* nobody connected */
    CHECK_STR(g_log, "");
    close(srv);
}

static void test_only_a_200_admits_a_new_publisher(void) {
    g_log[0] = '\0';
    CHECK(admitted("HTTP/1.1 200 OK\r\n\r\n") == 1);
    CHECK_STR(g_log, "");

    CHECK(admitted("HTTP/1.1 403 Forbidden\r\n\r\n") == 0);
    CHECK_STR(g_log, "Publisher refused peer=10.0.1.20:5000 reason=hook_refused status=403 "
                     "streamid=camera1/main\n");
    g_log[0] = '\0';
    CHECK(admitted("HTTP/1.1 500 Oops\r\n\r\n") == 0);
    CHECK(strstr(g_log, " reason=hook_refused status=500 ") != NULL);
    g_log[0] = '\0';
    CHECK(admitted("nonsense that is not HTTP") == 0);
    CHECK_STR(g_log, "Publisher refused peer=10.0.1.20:5000 reason=hook_failed "
                     "error=\"the reply is not HTTP/1.x\" streamid=camera1/main\n");
}

/* An encoder reconnects in a loop, so the lines are bounded and the rest are counted. */
static void test_refusals_are_rate_limited_and_counted(void) {
    int port;
    close(listen_on_loopback(1, &port));
    publish_hook_t hook = hook_at(port);
    g_clock_skew_ms += PUBLISH_HOOK_LOG_WINDOW_MS; /* a fresh window */
    g_log[0] = '\0';
    for (int i = 0; i < PUBLISH_HOOK_LOG_MAX_PER_WINDOW + 5; ++i) {
        CHECK(publish_hook_admits(&hook, "", "10.0.1.20", 5000) == 0);
    }
    int lines = 0;
    for (const char *p = g_log; (p = strstr(p, "Publisher refused peer=")); ++p)
        ++lines;
    CHECK(lines == PUBLISH_HOOK_LOG_MAX_PER_WINDOW);
    CHECK(strstr(g_log, "streamid=(empty)\n") != NULL);
    CHECK(strstr(g_log, "sekret") == NULL && strstr(g_log, "/publish") == NULL);

    g_log[0] = '\0';
    log_limit_tick(); /* the window is still open */
    CHECK_STR(g_log, "");
    g_clock_skew_ms += PUBLISH_HOOK_LOG_WINDOW_MS;
    log_limit_tick();
    CHECK_STR(g_log, "Publisher refused: 5 more suppressed in the last 30 s (rate limit)\n");
    g_log[0] = '\0';
    log_limit_tick();
    CHECK_STR(g_log, "");
}

/* ---- a running session about to reconnect ---- */

static int may_reconnect(const char *reply) {
    server_t s;
    publish_hook_t hook = start_server(&s, reply, 0);
    int ok = publish_hook_allows_reconnect(&hook, "camera1/main", "10.0.1.20", 5000);
    stop_server(&s);
    return ok;
}

static void test_only_a_403_refuses_a_reconnect(void) {
    g_log[0] = '\0';
    CHECK(may_reconnect("HTTP/1.1 403 Forbidden\r\n\r\n") == 0);
    CHECK(may_reconnect("HTTP/1.1 200 OK\r\n\r\n") == 1);
    CHECK_STR(g_log, "");

    CHECK(may_reconnect("HTTP/1.1 404 Not Found\r\n\r\n") == 1);
    CHECK_STR(g_log, "Publish hook failed, reconnecting anyway peer=10.0.1.20:5000 status=404 "
                     "streamid=camera1/main\n");
    g_log[0] = '\0';
    CHECK(may_reconnect("HTTP/1.1 500 Oops\r\n\r\n") == 1);
    CHECK(strstr(g_log, " status=500 ") != NULL);
    g_log[0] = '\0';
    CHECK(may_reconnect("nonsense that is not HTTP") == 1);
    CHECK_STR(g_log, "Publish hook failed, reconnecting anyway peer=10.0.1.20:5000 "
                     "error=\"the reply is not HTTP/1.x\" streamid=camera1/main\n");
}

static void test_a_reconnect_waits_one_second_at_most(void) {
    g_log[0] = '\0';
    long long start = now_ms();
    CHECK(may_reconnect(NULL) == 1); /* never answers */
    long long took = now_ms() - start;
    CHECK(took >= 995 && took < 1300);
    CHECK(strstr(g_log, "error=\"timed out waiting for the reply\"") != NULL);
}

static void test_a_reconnect_without_a_hook_asks_nobody(void) {
    int port;
    int srv = listen_on_loopback(4, &port);
    publish_hook_t hook = hook_at(port);
    hook.enabled = 0;
    CHECK(publish_hook_allows_reconnect(&hook, "camera1/main", "10.0.1.20", 5000) == 1);
    struct pollfd pfd = {.fd = srv, .events = POLLIN};
    CHECK(poll(&pfd, 1, 100) == 0);
    close(srv);
}

static void test_failures_before_a_reconnect_have_their_own_limit(void) {
    int port;
    close(listen_on_loopback(1, &port));
    publish_hook_t hook = hook_at(port);
    g_clock_skew_ms += PUBLISH_HOOK_LOG_WINDOW_MS; /* a fresh window */
    log_limit_tick();
    g_log[0] = '\0';
    for (int i = 0; i < PUBLISH_HOOK_LOG_MAX_PER_WINDOW + 3; ++i)
        CHECK(publish_hook_allows_reconnect(&hook, "", "10.0.1.20", 5000) == 1);
    int lines = 0;
    for (const char *p = g_log; (p = strstr(p, "Publish hook failed, ")); ++p)
        ++lines;
    CHECK(lines == PUBLISH_HOOK_LOG_MAX_PER_WINDOW);
    CHECK(strstr(g_log, "error=\"connect: Connection refused\" streamid=(empty)\n") != NULL);
    CHECK(strstr(g_log, "sekret") == NULL && strstr(g_log, "/publish") == NULL);

    /* a refused publisher is still logged */
    CHECK(publish_hook_admits(&hook, "a", "10.0.1.20", 5000) == 0);
    CHECK(strstr(g_log, "Publisher refused peer=") != NULL);

    g_log[0] = '\0';
    g_clock_skew_ms += PUBLISH_HOOK_LOG_WINDOW_MS;
    log_limit_tick();
    CHECK_STR(g_log, "Publish hook failed: 3 more suppressed in the last 30 s (rate limit)\n");
}

int main(void) {
    test_setting_up();
    test_the_request();
    test_the_streamid_is_escaped_and_not_interpreted();
    test_the_longest_streamid();
    test_the_status_decides();
    test_a_reply_that_trickles_does_not_extend_the_deadline();
    test_no_descriptor_is_left_open();
    CHECK_STR(g_log, ""); /* asking says nothing; what it means is the caller's to log */
    test_without_a_hook_everyone_is_admitted_and_nothing_is_asked();
    test_only_a_200_admits_a_new_publisher();
    test_refusals_are_rate_limited_and_counted();
    test_only_a_403_refuses_a_reconnect();
    test_a_reconnect_waits_one_second_at_most();
    test_a_reconnect_without_a_hook_asks_nobody();
    test_failures_before_a_reconnect_have_their_own_limit();
    TEST_SUMMARY("publish_hook");
}
