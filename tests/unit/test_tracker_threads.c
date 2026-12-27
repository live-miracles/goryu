/* The tracker (src/tracker.c) under real contention: many sessions register, claim a few
 * shared streamids, sample their sockets, take each other over and release, all at once,
 * and shutdown arrives in the middle. test_tracker.c plays each interleaving by hand; this
 * one lets the threads find their own, and is what gives ThreadSanitizer something to see. */

#include "../../src/relay_common.h"
#include "../../src/stream_state.h"
#include "../../src/tracker.h"
#include "test.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define THREADS 24
#define STREAMIDS 6
#define MAX_SOCKETS 200000
#define RUN_US 1000000
/* The relay's clock runs this much faster, so its 6 s waits take 30 ms. */
#define SPEEDUP 200

static atomic_int g_running = 1;
static atomic_int g_next_socket = 1;
static atomic_int g_closed[MAX_SOCKETS];
static atomic_int g_closed_twice, g_read_after_close, g_foreign_reads, g_reads, g_takeovers;

/* ---- stubs for what tracker.c takes from libsrt, log.c and runtime.c ---- */

long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec * 1000LL + t.tv_nsec / 1000000) * SPEEDUP;
}
long long wall_ms(void) {
    return now_ms();
}
int relay_running(void) {
    return g_running;
}
void sleep_ms(int ms) {
    usleep((useconds_t)ms * 1000 / SPEEDUP);
}
int srt_close(SRTSOCKET u) {
    if (atomic_fetch_add(&g_closed[u], 1)) ++g_closed_twice;
    return 0;
}
void relay_logf(const char *fmt, ...) {
    if (strstr(fmt, "takeover")) ++g_takeovers;
}

/* ---- sessions ---- */

typedef struct {
    SRTSOCKET input, output;
} sockets_t;

/* Stands in for reading libsrt's counters: a socket it is given must be the session's own
 * and stay open for as long as it runs. */
static void read_counters(SRTSOCKET input, SRTSOCKET output, void *ctx) {
    const sockets_t *s = ctx;
    if ((input != SRT_INVALID_SOCK && input != s->input) ||
        (output != SRT_INVALID_SOCK && output != s->output))
        ++g_foreign_reads;
    ++g_reads;
    for (int i = 0; i < 3; ++i) {
        if ((input != SRT_INVALID_SOCK && g_closed[input]) ||
            (output != SRT_INVALID_SOCK && g_closed[output]))
            ++g_read_after_close;
        usleep(50);
    }
}

static void run_stream(int slot, SRTSOCKET input, unsigned *seed) {
    sockets_t s = {.input = input, .output = g_next_socket++};
    tracker_set_output_socket(slot, s.output);
    /* Half the publishers go silent, long enough to be taken over. */
    int silent = rand_r(seed) % 2;
    int rounds = silent ? 200 : rand_r(seed) % 40;
    for (int i = 0; i < rounds && g_running && !g_closed[input]; ++i) {
        if (!silent) record_stream_input_progress(slot);
        tracker_read_sockets(slot, read_counters, &s);
        usleep(200);
    }
    tracker_close_output(slot, s.output);
}

static void *sessions(void *arg) {
    unsigned seed = (unsigned)(size_t)arg;
    /* The margin leaves every thread the two sockets of its last session. */
    while (g_running && g_next_socket < MAX_SOCKETS - 4 * THREADS) {
        SRTSOCKET input = g_next_socket++;
        int slot = tracker_register(input);
        if (slot < 0) {
            srt_close(input);
            continue;
        }
        char streamid[16];
        snprintf(streamid, sizeof streamid, "camera%d", rand_r(&seed) % STREAMIDS);
        if (tracker_acquire_stream(slot, streamid) == 0) run_stream(slot, input, &seed);
        tracker_release(slot, input);
    }
    return NULL;
}

int main(void) {
    pthread_t threads[THREADS];
    tracker_init();
    for (size_t i = 0; i < THREADS; ++i)
        CHECK(pthread_create(&threads[i], NULL, sessions, (void *)i) == 0);
    usleep(RUN_US);
    g_running = 0;
    tracker_close_all();
    tracker_wait_all();
    for (int i = 0; i < THREADS; ++i)
        pthread_join(threads[i], NULL);

    int never_closed = 0;
    for (int i = 1; i < g_next_socket; ++i)
        if (!g_closed[i]) ++never_closed;
    CHECK(g_read_after_close == 0);
    CHECK(g_foreign_reads == 0);
    CHECK(g_closed_twice == 0);
    CHECK(never_closed == 0);
    /* The run proves nothing unless these happened. */
    CHECK(g_reads > 0);
    CHECK(g_takeovers > 0);
    printf("sockets=%d reads=%d takeovers=%d\n", g_next_socket - 1, g_reads, g_takeovers);
    TEST_SUMMARY("test_tracker_threads");
}
