/* The readers (src/readers.c) under real contention: publishers come and go on a few
 * streamids and send, while the reader thread adds readers, sees them leave, be too slow or
 * fail, and closes them, until shutdown closes the rest under the running sessions.
 * test_readers.c plays each case by hand; this one is what gives ThreadSanitizer something to
 * see, and checks what must hold in every interleaving. */

#include "../../src/readers.h"
#include "test.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define SESSIONS 6
#define MAX_SOCKETS 200000
#define RUN_US 1000000
/* The relay's clock runs this much faster, so its 10 s limits take 50 ms. */
#define SPEEDUP 200

static atomic_int g_running = 1;
static atomic_int g_closed[MAX_SOCKETS];
static atomic_int g_sending[MAX_SOCKETS];
static atomic_int g_closed_twice, g_sent_after_close, g_closed_while_sending, g_sent_by_two;
static atomic_int g_out_of_order;
static atomic_llong g_sends;
static int g_last[MAX_SOCKETS]; /* the last packet number; its gate orders the writes */

long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec * 1000LL + t.tv_nsec / 1000000) * SPEEDUP;
}
void relay_logf(const char *fmt, ...) {
    (void)fmt;
}
int srt_close(SRTSOCKET u) {
    if (atomic_fetch_add(&g_closed[u], 1)) ++g_closed_twice;
    if (g_sending[u]) ++g_closed_while_sending;
    return 0;
}

static reader_send_result_t fake_send(SRTSOCKET sock, const char *buf, int len, char *reason,
                                      size_t reason_sz) {
    (void)len;
    if (atomic_fetch_add(&g_sending[sock], 1)) ++g_sent_by_two;
    if (g_closed[sock]) ++g_sent_after_close;
    int number;
    memcpy(&number, buf, sizeof number);
    if (number <= g_last[sock]) ++g_out_of_order;
    g_last[sock] = number;
    ++g_sends;
    --g_sending[sock];
    if (sock % 50 == 0) {
        snprintf(reason, reason_sz, "fake");
        return READER_FAILED;
    }
    return sock % 7 == 0 ? READER_FULL : READER_SENT;
}
static int fake_connected(SRTSOCKET sock) {
    return sock % 5 != 0 || rand() % 20 != 0;
}
static int fake_counters(SRTSOCKET sock, long long *dropped, long long *bytes_sent) {
    *dropped = sock % 11 == 0 ? now_ms() : 0;
    *bytes_sent = now_ms();
    return 1;
}
static const reader_transport_t g_transport = {fake_send, fake_connected, fake_counters};

long long wall_ms(void) {
    return now_ms();
}

/* The status thread, copying while readers come, go and are sent to. */
static atomic_int g_bad_snapshots;
static void *status(void *arg) {
    static reader_status_t list[MAX_READERS];
    (void)arg;
    while (g_running) {
        int n = readers_snapshot(list);
        for (int i = 0; i < n; ++i)
            if (strncmp(list[i].streamid, "cam/", 4) != 0) ++g_bad_snapshots;
        usleep(100);
    }
    return NULL;
}

/* Two sessions share each streamid, and the mutex stands in for the tracker's claim. */
static pthread_mutex_t g_claim[SESSIONS / 2];
static int g_number[SESSIONS / 2];

static void *session(void *arg) {
    int slot = (int)(long)arg, stream = slot / 2;
    unsigned seed = (unsigned)slot;
    char streamid[16];
    snprintf(streamid, sizeof streamid, "cam/%d", stream);
    reader_feed_t feed;
    while (g_running) {
        pthread_mutex_lock(&g_claim[stream]);
        readers_feed_begin(&feed, slot, streamid);
        for (int i = rand_r(&seed) % 100; i > 0; --i) {
            int number = ++g_number[stream];
            readers_feed_send(&feed, (const char *)&number, sizeof number);
            usleep(20);
        }
        readers_feed_end(&feed);
        pthread_mutex_unlock(&g_claim[stream]);
        usleep(rand_r(&seed) % 2000);
    }
    return NULL;
}

int main(void) {
    readers_init(&g_transport);
    pthread_t threads[SESSIONS];
    for (long i = 0; i < SESSIONS / 2; ++i)
        pthread_mutex_init(&g_claim[i], NULL);
    for (long i = 0; i < SESSIONS; ++i)
        pthread_create(&threads[i], NULL, session, (void *)i);

    pthread_t status_thread;
    pthread_create(&status_thread, NULL, status, NULL);

    /* This is the reader thread. */
    int sock = 0;
    for (int elapsed = 0; elapsed < RUN_US && sock < MAX_SOCKETS - 10; elapsed += 500) {
        for (int i = 0; i < 3; ++i) {
            char streamid[16];
            snprintf(streamid, sizeof streamid, "cam/%d", rand() % (SESSIONS / 2 + 1));
            readers_add(++sock, streamid, "127.0.0.1", 1);
        }
        readers_tick();
        usleep(500);
    }
    readers_close_all();
    usleep(20000); /* the sessions go on for a moment, as they do in a shutdown */
    long long sends = g_sends;
    usleep(20000);
    CHECK(g_sends == sends);
    g_running = 0;
    for (int i = 0; i < SESSIONS; ++i)
        pthread_join(threads[i], NULL);
    pthread_join(status_thread, NULL);

    int open = 0;
    for (int i = 1; i <= sock; ++i)
        open += !g_closed[i];
    printf("sockets=%d sends=%lld\n", sock, sends);
    CHECK(sends > 1000);
    CHECK(open == 0);
    CHECK(g_closed_twice == 0);
    CHECK(g_sent_after_close == 0);
    CHECK(g_closed_while_sending == 0);
    CHECK(g_sent_by_two == 0);
    CHECK(g_out_of_order == 0);
    CHECK(g_bad_snapshots == 0);
    TEST_SUMMARY("readers_threads");
}
