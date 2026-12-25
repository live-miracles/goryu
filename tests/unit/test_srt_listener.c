/* A port that accepts SRT callers (src/srt_listener.c): how it opens, what it leaves open when
 * that fails, and that an error that stays costs a pause and a few log lines. libsrt's calls are
 * stubs here; scripts/test-e2e.sh makes the real ones fail (accept_fails and its like). */

#include "../../src/srt_listener.h"
#include "../../src/srt_opts.h"
#include "../../src/stream_state.h"
#include "fake_clock.h"
#include "fake_log.h"
#include "fake_srt_close.h"
#include "test.h"

#include <arpa/inet.h>

#define SOCK 7
#define EPOLL 3
#define CONN 50

/* ---- stubs ---- */

/* The call that fails, "" for none, and every call in order. */
static const char *g_fails;
static char g_calls[512];
static int g_error;       /* what srt_getlasterror() says */
static int g_ready;       /* what srt_epoll_uwait() returns when it does not fail */
static int g_epoll_opens; /* created and not released */
static int64_t g_waited_ms;
static srt_listen_callback_fn *g_hook;
static char g_last_error[256];

static int call(const char *name) {
    size_t used = strlen(g_calls);
    snprintf(g_calls + used, sizeof g_calls - used, "%s ", name);
    return strcmp(g_fails, name) == 0 ? SRT_ERROR : 0;
}

SRTSOCKET srt_create_socket(void) {
    return call("create") ? SRT_INVALID_SOCK : SOCK;
}
int set_srt_flag(SRTSOCKET sock, SRT_SOCKOPT opt, const char *name, const void *val, int len,
                 char *err, size_t err_sz) {
    CHECK(sock == SOCK && opt == SRTO_RCVSYN && len == sizeof(int) && *(const int *)val == 0);
    snprintf(err, err_sz, "refused %s", name);
    return call("rcvsyn");
}
int srt_bind(SRTSOCKET u, const struct sockaddr *name, int namelen) {
    const struct sockaddr_in *sa = (const struct sockaddr_in *)name;
    CHECK(u == SOCK && namelen == sizeof *sa && ntohs(sa->sin_port) == 10081);
    return call("bind");
}
int srt_listen_callback(SRTSOCKET lsn, srt_listen_callback_fn *hook_fn, void *hook_opaque) {
    CHECK(lsn == SOCK && hook_opaque == NULL);
    g_hook = hook_fn;
    return call("hook");
}
int srt_listen(SRTSOCKET u, int backlog) {
    CHECK(u == SOCK && backlog == 64);
    return call("listen");
}
int srt_epoll_create(void) {
    if (call("epoll")) return SRT_ERROR;
    ++g_epoll_opens;
    return EPOLL;
}
int srt_epoll_add_usock(int eid, SRTSOCKET u, const int *events) {
    CHECK(eid == EPOLL && u == SOCK && *events == (SRT_EPOLL_IN | SRT_EPOLL_ERR));
    return call("add");
}
int srt_epoll_release(int eid) {
    CHECK(eid == EPOLL);
    --g_epoll_opens;
    return 0;
}
int srt_epoll_uwait(int eid, SRT_EPOLL_EVENT *fdsSet, int fdsSize, int64_t msTimeOut) {
    CHECK(eid == EPOLL && fdsSet != NULL && fdsSize == 1);
    g_waited_ms = msTimeOut;
    return call("wait") ? SRT_ERROR : g_ready;
}
SRTSOCKET srt_accept(SRTSOCKET u, struct sockaddr *addr, int *addrlen) {
    CHECK(u == SOCK && *addrlen == sizeof(struct sockaddr_storage));
    if (call("accept")) return SRT_INVALID_SOCK;
    struct sockaddr_in *sa = (struct sockaddr_in *)addr;
    sa->sin_family = AF_INET;
    sa->sin_port = htons(4000);
    return CONN;
}
const char *srt_getlasterror_str(void) {
    return "libsrt's reason";
}
int srt_getlasterror(int *errno_loc) {
    (void)errno_loc;
    return g_error;
}
void set_last_errorf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_error, sizeof g_last_error, fmt, ap);
    va_end(ap);
}

/* ---- the port under test ---- */

static const int g_ctx = 1;
static int own_options(SRTSOCKET sock, const void *ctx, char *err, size_t err_sz) {
    CHECK(sock == SOCK && ctx == &g_ctx);
    snprintf(err, err_sz, "refused its own");
    return call("options");
}
static int hook(void *opaque, SRTSOCKET ns, int hsversion, const struct sockaddr *peer,
                const char *streamid) {
    (void)opaque, (void)ns, (void)hsversion, (void)peer, (void)streamid;
    return 0;
}

static log_limit_t g_limit = LOG_LIMIT("Test port error", 3, 60000);
static srt_listener_t g_port;

/* Opens the port with `fails` as the call that fails, on an empty log and a new window. */
static int open_port(const char *fails) {
    g_now += 100000;
    log_limit_tick();
    g_log_count = 0;
    g_fails = fails;
    g_calls[0] = g_last_error[0] = '\0';
    g_error = g_ready = g_epoll_opens = g_sleeps = 0;
    g_running = 1;
    fake_close_reset();
    const srt_listener_spec_t spec = {
        .error_prefix = "test port: ",
        .option_prefix = "test options: ",
        .bind_op = "srt_bind here",
        .addr = {.sin_family = AF_INET, .sin_port = htons(10081)},
        .backlog = 64,
        .set_options = own_options,
        .ctx = &g_ctx,
        .handshake_hook = hook,
        .error_log = &g_limit,
    };
    return srt_listener_open(&g_port, &spec);
}

/* ---- opening and closing ---- */

static void test_opening(void) {
    CHECK(open_port("") == 0);
    /* options and the hook are in place before a caller can arrive */
    CHECK_STR(g_calls, "create rcvsyn options bind hook listen epoll add ");
    CHECK(g_hook == hook);
    CHECK(g_log_count == 0 && g_closes == 0);

    srt_listener_close(&g_port);
    CHECK(g_closed[SOCK] == 1 && g_epoll_opens == 0);
    srt_listener_close(&g_port);
    CHECK(g_closes == 1 && g_epoll_opens == 0);
}

static void test_a_failed_open_is_logged_and_leaves_nothing_open(void) {
    static const struct {
        const char *fails, *line;
    } cases[] = {
        {"create", "test port: srt_create_socket: libsrt's reason\n"},
        {"rcvsyn", "test options: refused rcvsyn\n"},
        {"options", "test options: refused its own\n"},
        {"bind", "test port: srt_bind here: libsrt's reason\n"},
        {"hook", "test port: srt_listen_callback: libsrt's reason\n"},
        {"listen", "test port: srt_listen: libsrt's reason\n"},
        {"epoll", "test port: srt_epoll_create: libsrt's reason\n"},
        {"add", "test port: srt_epoll_add_usock: libsrt's reason\n"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        CHECK(open_port(cases[i].fails) == -1);
        CHECK(g_log_count == 1);
        CHECK_STR(g_log[0], cases[i].line);
        CHECK(g_closes == (i == 0 ? 0 : 1) && g_epoll_opens == 0);
        srt_listener_close(&g_port); /* safe after a failure too */
        CHECK(g_closes == (i == 0 ? 0 : 1) && g_epoll_opens == 0);
    }
}

/* ---- accepting ---- */

static SRTSOCKET accept_one(struct sockaddr_storage *peer) {
    g_calls[0] = '\0';
    return srt_listener_accept(&g_port, 500, peer);
}

static void test_accepting(void) {
    struct sockaddr_storage peer;
    CHECK(open_port("") == 0);
    CHECK(accept_one(&peer) == SRT_INVALID_SOCK); /* nobody came */
    CHECK_STR(g_calls, "wait ");
    CHECK(g_waited_ms == 500);

    g_ready = 1;
    CHECK(accept_one(&peer) == CONN);
    CHECK(ntohs(((struct sockaddr_in *)&peer)->sin_port) == 4000);

    /* the relay was stopped during the wait: the caller is not taken */
    g_running = 0;
    CHECK(accept_one(&peer) == SRT_INVALID_SOCK);
    CHECK_STR(g_calls, "wait ");
    CHECK(g_log_count == 0 && g_sleeps == 0);
    CHECK_STR(g_last_error, "");
}

/* It is no error, and the next caller must not wait for a pause. */
static void test_a_caller_that_left_while_queued(void) {
    struct sockaddr_storage peer;
    CHECK(open_port("") == 0);
    g_ready = 1;
    g_fails = "accept";
    g_error = SRT_EASYNCRCV;
    CHECK(accept_one(&peer) == SRT_INVALID_SOCK);
    CHECK(g_log_count == 0 && g_sleeps == 0);
    CHECK_STR(g_last_error, "");
}

static void check_error_that_stays(const char *fails, const char *line) {
    struct sockaddr_storage peer;
    CHECK(open_port("") == 0);
    g_ready = 1;
    g_fails = fails;
    g_error = 5000;
    long long before = g_now;
    for (int i = 0; i < 100; ++i) {
        g_last_error[0] = '\0';
        CHECK(accept_one(&peer) == SRT_INVALID_SOCK);
        /* lastError has it also when the log does not */
        CHECK(g_last_error[0] && strncmp(g_last_error, line, strlen(g_last_error)) == 0);
    }
    CHECK(g_now - before == 100 * 100); /* a pause after each */
    CHECK(g_log_count == 3);
    CHECK_STR(g_log[0], line);
    CHECK(g_closes == 0 && g_epoll_opens == 1); /* the port stays open */

    g_fails = "";
    CHECK(accept_one(&peer) == CONN); /* and works again */
}

static void test_errors_that_stay(void) {
    check_error_that_stays("wait", "test port: srt_epoll_uwait: libsrt's reason\n");
    check_error_that_stays("accept", "test port: srt_accept: libsrt's reason\n");
}

int main(void) {
    test_opening();
    test_a_failed_open_is_logged_and_leaves_nothing_open();
    test_accepting();
    test_a_caller_that_left_while_queued();
    test_errors_that_stay();
    TEST_SUMMARY("srt_listener");
}
