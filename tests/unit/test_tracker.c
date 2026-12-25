/* A session's place in the relay (src/tracker.c): the slot table, the streamid claim, the
 * duplicate-publisher wait and takeover, the ordered release, and that each socket is
 * closed exactly once. libsrt is not involved: srt_close is recorded, and the clock is
 * fake, so the 5 s waits run in microseconds. Each step of "a session ends" that the
 * tracker orders is checked through the stream state's snapshot. */

#include "../../src/relay_common.h"
#include "../../src/stream_state.h"
#include "../../src/tracker.h"
#include "fake_clock.h"
#include "fake_log.h"
#include "fake_srt_close.h"
#include "test.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static int closed_times(SRTSOCKET sock) {
    return g_closed[sock];
}

static relay_stream_state_t *g_snap;
static char g_snap_error[LAST_ERROR_MAX];
static const relay_stream_state_t *snapshot(int slot) {
    stream_state_snapshot(g_snap, g_snap_error, sizeof g_snap_error);
    return &g_snap[slot];
}

static void reset(void) {
    tracker_init();
    for (int i = 0; i < MAX_ACTIVE_SESSIONS; ++i)
        stream_state_end(i);
    g_now = 1000;
    g_running = 1;
    g_on_sleep = NULL;
    g_sleeps = 0;
    fake_close_reset();
    g_log_count = 0;
}

/* A session's registration, with a socket number derived from its slot's order. */
static int start_session(SRTSOCKET input) {
    int slot = tracker_register(input);
    CHECK(slot >= 0);
    return slot;
}

/* ---- the slot table ---- */

static void test_the_table_is_bounded(void) {
    reset();
    for (int i = 0; i < MAX_ACTIVE_SESSIONS; ++i)
        CHECK(tracker_register(100 + i) == i);
    CHECK(tracker_register(999) == -1);
    tracker_release(5, 105);
    CHECK(tracker_register(999) == 5); /* a released slot is handed on */
    for (int i = 0; i < MAX_ACTIVE_SESSIONS; ++i)
        tracker_release(i, i == 5 ? 999 : 100 + i);
}

/* ---- the claim ---- */

static void test_a_free_streamid_is_claimed(void) {
    reset();
    int a = start_session(10);
    CHECK(tracker_acquire_stream(a, "camera1/main") == 0);
    CHECK_STR(snapshot(a)->streamid, "camera1/main");
    CHECK(g_sleeps == 0 && g_log_count == 0);
    tracker_release(a, 10);
}

static void test_an_empty_streamid_has_no_stream(void) {
    reset();
    int a = start_session(10);
    CHECK(tracker_acquire_stream(a, "") == 0);
    CHECK(tracker_acquire_stream(a, NULL) == 0);
    CHECK(snapshot(a)->streamid[0] == '\0');
    /* it holds nothing, so two such sessions never contend */
    int b = start_session(11);
    CHECK(tracker_acquire_stream(b, "") == 0);
    CHECK(g_sleeps == 0);
    tracker_release(a, 10);
    tracker_release(b, 11);
}

/* ---- a duplicate publisher ---- */

static int g_holder_slot;
static void holder_keeps_sending(void) {
    record_stream_input_progress(g_holder_slot);
}

static void test_a_duplicate_of_a_live_stream_waits_then_is_rejected(void) {
    reset();
    int holder = start_session(10);
    CHECK(tracker_acquire_stream(holder, "camera1/main") == 0);
    int dup = start_session(11);

    g_holder_slot = holder;
    g_on_sleep = holder_keeps_sending;
    long long started = g_now;
    CHECK(tracker_acquire_stream(dup, "camera1/main") == -1);
    CHECK(g_now - started >= DUPLICATE_TAKEOVER_WAIT_MS);
    CHECK(g_now - started < DUPLICATE_TAKEOVER_WAIT_MS + 100);
    snapshot(holder);
    CHECK_STR(g_snap_error, "Duplicate publisher rejected for active streamid=camera1/main");
    CHECK(logged("Duplicate publisher rejected for active streamid=camera1/main") == 1);
    CHECK(logged("takeover") == 0);
    CHECK(closed_times(10) == 0 && closed_times(11) == 0); /* nobody is closed */
    CHECK_STR(snapshot(holder)->streamid, "camera1/main");
    CHECK(snapshot(dup)->streamid[0] == '\0');

    /* the rejected session still ends with a release, and the holder is untouched */
    tracker_release(dup, 11);
    CHECK(closed_times(11) == 1);
    CHECK_STR(snapshot(holder)->streamid, "camera1/main");
    tracker_release(holder, 10);
}

/* The stale holder's thread notices its socket was closed and ends its session. */
static int g_holder_input;
static void holder_notices_it_was_closed(void) {
    if (closed_times(g_holder_input) > 0 && g_holder_slot >= 0) {
        tracker_release(g_holder_slot, g_holder_input);
        g_holder_slot = -1;
    }
}

static void test_a_stale_holder_is_taken_over(void) {
    reset();
    int holder = start_session(10);
    CHECK(tracker_acquire_stream(holder, "camera1/main") == 0);
    tracker_set_output_socket(holder, 20);
    g_now += DUPLICATE_TAKEOVER_STALE_MS; /* its input has been silent for 5 s */
    int dup = start_session(11);

    g_holder_slot = holder;
    g_holder_input = 10;
    g_on_sleep = holder_notices_it_was_closed;
    CHECK(tracker_acquire_stream(dup, "camera1/main") == 0);
    CHECK(logged("Duplicate publisher takeover for stale streamid=camera1/main") == 1);
    CHECK(logged("rejected") == 0);
    /* both of the holder's sockets were closed, once each, though its own release ran
     * after the takeover took them */
    CHECK(closed_times(10) == 1 && closed_times(20) == 1);
    CHECK_STR(snapshot(dup)->streamid, "camera1/main");
    CHECK_STR(g_snap_error, "Duplicate publisher takeover for stale streamid=camera1/main");
    CHECK(snapshot(holder)->streamid[0] == '\0');
    tracker_release(dup, 11);
}

/* An encoder that crashed and reconnected at once: its old session, whose last packet has only
 * just arrived, goes stale within the wait and not at the very end of it. */
static void test_an_encoder_that_reconnects_at_once_takes_over(void) {
    reset();
    int holder = start_session(10);
    CHECK(tracker_acquire_stream(holder, "camera1/main") == 0);
    int again = start_session(11);
    g_now -= 500; /* the last packets were still on their way when it reconnected */

    g_holder_slot = holder;
    g_holder_input = 10;
    g_on_sleep = holder_notices_it_was_closed;
    CHECK(tracker_acquire_stream(again, "camera1/main") == 0);
    CHECK(logged("takeover") == 1 && logged("rejected") == 0);
    CHECK_STR(snapshot(again)->streamid, "camera1/main");
    tracker_release(again, 11);
}

static void test_a_stale_holder_that_never_ends_is_closed_once_and_the_newcomer_rejected(void) {
    reset();
    int holder = start_session(10);
    CHECK(tracker_acquire_stream(holder, "camera1/main") == 0);
    g_now += DUPLICATE_TAKEOVER_STALE_MS;
    int dup = start_session(11);

    CHECK(tracker_acquire_stream(dup, "camera1/main") == -1);
    CHECK(logged("takeover") == 1); /* the holder is closed once, not every 50 ms */
    CHECK(closed_times(10) == 1);
    CHECK(logged("rejected") == 1);
    CHECK_STR(snapshot(holder)->streamid, "camera1/main");
    tracker_release(dup, 11);
    tracker_release(holder, 10);
    CHECK(closed_times(10) == 1); /* its release finds the input already taken */
}

/* A takeover closes the stale holder and nobody else: a second duplicate that is still
 * waiting out its own time keeps its sockets. */
static void test_a_takeover_closes_only_the_holder(void) {
    reset();
    int holder = start_session(10);
    CHECK(tracker_acquire_stream(holder, "camera1/main") == 0);
    g_now += DUPLICATE_TAKEOVER_STALE_MS;
    int waiting = start_session(11); /* a second duplicate, not yet acquired */
    int taker = start_session(12);

    g_holder_slot = holder;
    g_holder_input = 10;
    g_on_sleep = holder_notices_it_was_closed;
    CHECK(tracker_acquire_stream(taker, "camera1/main") == 0);
    CHECK(closed_times(10) == 1);
    CHECK(closed_times(11) == 0 && closed_times(12) == 0);

    /* the second duplicate now meets a fresh holder and is rejected the normal way */
    g_holder_slot = taker;
    g_on_sleep = holder_keeps_sending;
    CHECK(tracker_acquire_stream(waiting, "camera1/main") == -1);
    CHECK(closed_times(12) == 0);
    tracker_release(waiting, 11);
    tracker_release(taker, 12);
}

/* Two newcomers find the same holder stale; only the first has anything to take from it. */
static int g_second;
static void a_second_newcomer_comes(void) {
    g_on_sleep = NULL;
    CHECK(tracker_acquire_stream(g_second, "camera1/main") == -1);
}
static void test_a_holder_is_taken_over_once(void) {
    reset();
    int holder = start_session(10);
    CHECK(tracker_acquire_stream(holder, "camera1/main") == 0);
    g_now += DUPLICATE_TAKEOVER_STALE_MS;
    int first = start_session(11);
    g_second = start_session(12);
    g_on_sleep = a_second_newcomer_comes;
    CHECK(tracker_acquire_stream(first, "camera1/main") == -1); /* the holder never ends */
    CHECK(logged("takeover") == 1);
    CHECK(closed_times(10) == 1);
    tracker_release(g_second, 12);
    tracker_release(first, 11);
    tracker_release(holder, 10);
}

static void test_shutdown_ends_the_wait(void) {
    reset();
    int holder = start_session(10);
    CHECK(tracker_acquire_stream(holder, "camera1/main") == 0);
    int dup = start_session(11);
    g_running = 0;
    long long started = g_now;
    CHECK(tracker_acquire_stream(dup, "camera1/main") == -1);
    CHECK(g_now - started <= 50); /* one poll, not the whole 5 s */
    tracker_release(dup, 11);
    tracker_release(holder, 10);
}

/* ---- release ---- */

/* One release frees the streamid and the slot: the next session on the same slot and the
 * next publisher of the same streamid are both accepted at once. */
static void test_release_frees_the_stream_and_the_slot_together(void) {
    reset();
    int a = start_session(10);
    CHECK(tracker_acquire_stream(a, "camera1/main") == 0);
    tracker_release(a, 10);
    CHECK(snapshot(a)->streamid[0] == '\0');

    int b = start_session(11);
    CHECK(b == a); /* the slot is reused */
    CHECK(tracker_acquire_stream(b, "camera1/main") == 0);
    CHECK(g_sleeps == 0 && g_log_count == 0);
    tracker_release(b, 11);

    int c = start_session(12);
    CHECK(tracker_acquire_stream(c, "camera1/other") == 0);
    CHECK_STR(snapshot(c)->streamid, "camera1/other");
    tracker_release(c, 12);
}

/* Closing can take long, so the next publisher must not have to wait for it. */
static void the_stream_is_free_already(SRTSOCKET sock) {
    if (sock == 10) CHECK(snapshot(0)->streamid[0] == '\0');
}
static void test_the_streamid_is_free_before_the_close(void) {
    reset();
    int a = start_session(10);
    CHECK(a == 0 && tracker_acquire_stream(a, "camera1/main") == 0);
    g_on_close = the_stream_is_free_already;
    tracker_release(a, 10);
    CHECK(closed_times(10) == 1);
    g_on_close = NULL;
}

static void test_a_session_that_never_claimed_releases_cleanly(void) {
    reset();
    int a = start_session(10);
    int b = start_session(11);
    CHECK(tracker_acquire_stream(b, "camera1/main") == 0);
    tracker_release(a, 10); /* a holds nothing, and must not touch b's stream */
    CHECK_STR(snapshot(b)->streamid, "camera1/main");
    CHECK(closed_times(10) == 1);
    tracker_release(b, 11);
}

/* ---- the sampler's read ---- */

typedef struct read_result {
    int calls;
    int input_tracked;
    int output_tracked;
} read_result_t;

static void record_read(int input_tracked, int output_tracked, void *ctx) {
    read_result_t *r = ctx;
    ++r->calls;
    r->input_tracked = input_tracked;
    r->output_tracked = output_tracked;
}

static read_result_t read_sockets(int slot, SRTSOCKET in, SRTSOCKET out) {
    read_result_t r = {0, -1, -1};
    tracker_read_sockets(slot, in, out, record_read, &r);
    return r;
}

static void test_a_read_says_which_sockets_are_still_tracked(void) {
    reset();
    int a = start_session(10);
    tracker_set_output_socket(a, 20);

    read_result_t r = read_sockets(a, 10, 20);
    CHECK(r.calls == 1 && r.input_tracked == 1 && r.output_tracked == 1);
    r = read_sockets(a, 10, SRT_INVALID_SOCK); /* "no output socket" is never tracked */
    CHECK(r.input_tracked == 1 && r.output_tracked == 0);
    r = read_sockets(a, 11, 21); /* sockets that are not the slot's */
    CHECK(r.input_tracked == 0 && r.output_tracked == 0);
    r = read_sockets(a + 1, 10, 20); /* another slot's */
    CHECK(r.input_tracked == 0 && r.output_tracked == 0);
    r = read_sockets(-1, 10, 20);
    CHECK(r.calls == 1 && r.input_tracked == 0 && r.output_tracked == 0);

    /* a closed socket is no longer reported, so it is never read */
    tracker_close_output(a, 20);
    r = read_sockets(a, 10, 20);
    CHECK(r.input_tracked == 1 && r.output_tracked == 0);
    tracker_close_all();
    r = read_sockets(a, 10, 20);
    CHECK(r.input_tracked == 0 && r.output_tracked == 0);
    tracker_release(a, 10);
    r = read_sockets(a, 10, 20); /* a released slot tracks nothing */
    CHECK(r.input_tracked == 0 && r.output_tracked == 0);
}

typedef struct closer {
    int slot;
    atomic_int done;
} closer_t;

static void *close_output_thread(void *arg) {
    closer_t *c = arg;
    tracker_close_output(c->slot, 20);
    c->done = 1;
    return NULL;
}

typedef struct hold {
    closer_t closer;
    pthread_t tid;
    int done_while_held;
} hold_t;

static void hold_while_a_closer_waits(int input_tracked, int output_tracked, void *ctx) {
    (void)input_tracked;
    (void)output_tracked;
    hold_t *h = ctx;
    pthread_create(&h->tid, NULL, close_output_thread, &h->closer);
    usleep(100 * 1000); /* ample time for the closer to run, if it could */
    h->done_while_held = h->closer.done;
}

/* What the sampler relies on: while it reads, no other thread can close a socket. The close
 * only happens after the read returns. */
static void test_no_socket_can_be_closed_during_a_read(void) {
    reset();
    int a = start_session(10);
    tracker_set_output_socket(a, 20);
    hold_t h;
    memset(&h, 0, sizeof h);
    atomic_init(&h.closer.done, 0);
    h.closer.slot = a;
    tracker_read_sockets(a, 10, 20, hold_while_a_closer_waits, &h);
    CHECK(h.done_while_held == 0);
    pthread_join(h.tid, NULL);
    CHECK(closed_times(20) == 1);
    tracker_release(a, 10);
    CHECK(closed_times(20) == 1);
}

typedef struct blocked_sample {
    pthread_mutex_t mu;
    pthread_cond_t cond;
    int entered;
    int release;
    int started;
    int registered;
    int slot;
    int new_slot;
} blocked_sample_t;

static void block_sample(int in, int out, void *arg) {
    (void)in;
    (void)out;
    blocked_sample_t *s = arg;
    pthread_mutex_lock(&s->mu);
    s->entered = 1;
    pthread_cond_broadcast(&s->cond);
    while (!s->release)
        pthread_cond_wait(&s->cond, &s->mu);
    pthread_mutex_unlock(&s->mu);
}

static void *sampling_thread(void *arg) {
    blocked_sample_t *s = arg;
    tracker_read_sockets(s->slot, 10, SRT_INVALID_SOCK, block_sample, s);
    return NULL;
}

static void *register_thread(void *arg) {
    blocked_sample_t *s = arg;
    int slot = tracker_register(11);
    read_result_t read = read_sockets(slot, 11, SRT_INVALID_SOCK);
    pthread_mutex_lock(&s->mu);
    s->new_slot = slot;
    s->registered = read.calls == 1 && read.input_tracked && !read.output_tracked;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

static void *shutdown_thread(void *arg) {
    blocked_sample_t *s = arg;
    pthread_mutex_lock(&s->mu);
    s->started = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->mu);
    tracker_close_all();
    pthread_mutex_lock(&s->mu);
    s->registered = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

static void *takeover_thread(void *arg) {
    blocked_sample_t *s = arg;
    pthread_mutex_lock(&s->mu);
    s->started = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->mu);
    int result = tracker_acquire_stream(s->new_slot, "camera1/main");
    pthread_mutex_lock(&s->mu);
    s->new_slot = result;
    s->registered = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

/* A stalled libsrt read for one session must not hold up accepting another. */
static void test_a_blocked_sample_does_not_block_registration(void) {
    reset();
    blocked_sample_t s = {.mu = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};
    s.slot = start_session(10);
    pthread_t sampler, registrar;
    CHECK(pthread_create(&sampler, NULL, sampling_thread, &s) == 0);
    pthread_mutex_lock(&s.mu);
    while (!s.entered)
        pthread_cond_wait(&s.cond, &s.mu);
    pthread_mutex_unlock(&s.mu);
    CHECK(pthread_create(&registrar, NULL, register_thread, &s) == 0);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 1;
    pthread_mutex_lock(&s.mu);
    while (!s.registered && pthread_cond_timedwait(&s.cond, &s.mu, &deadline) == 0) {
    }
    int registered_during_sample = s.registered;
    s.release = 1;
    pthread_cond_broadcast(&s.cond);
    pthread_mutex_unlock(&s.mu);
    pthread_join(sampler, NULL);
    pthread_join(registrar, NULL);
    CHECK(registered_during_sample);
    CHECK(s.new_slot >= 0);
    tracker_release(s.new_slot, 11);
    tracker_release(s.slot, 10);
    pthread_cond_destroy(&s.cond);
    pthread_mutex_destroy(&s.mu);
}

static void test_shutdown_waits_for_a_sample_before_closing(void) {
    reset();
    blocked_sample_t s = {.mu = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};
    s.slot = start_session(10);
    tracker_set_output_socket(s.slot, 20);
    pthread_t sampler, shutdown;
    CHECK(pthread_create(&sampler, NULL, sampling_thread, &s) == 0);
    pthread_mutex_lock(&s.mu);
    while (!s.entered)
        pthread_cond_wait(&s.cond, &s.mu);
    pthread_mutex_unlock(&s.mu);
    CHECK(pthread_create(&shutdown, NULL, shutdown_thread, &s) == 0);
    pthread_mutex_lock(&s.mu);
    while (!s.started)
        pthread_cond_wait(&s.cond, &s.mu);
    pthread_mutex_unlock(&s.mu);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 100000000;
    if (deadline.tv_nsec >= 1000000000) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&s.mu);
    while (!s.registered && pthread_cond_timedwait(&s.cond, &s.mu, &deadline) == 0) {
    }
    CHECK(!s.registered);
    s.release = 1;
    pthread_cond_broadcast(&s.cond);
    pthread_mutex_unlock(&s.mu);
    pthread_join(sampler, NULL);
    pthread_join(shutdown, NULL);
    CHECK(closed_times(10) == 1 && closed_times(20) == 1);
    tracker_release(s.slot, 10);
    CHECK(closed_times(10) == 1 && closed_times(20) == 1);
    pthread_cond_destroy(&s.cond);
    pthread_mutex_destroy(&s.mu);
}

static void test_takeover_waits_for_the_holders_sample(void) {
    reset();
    blocked_sample_t s = {.mu = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};
    s.slot = start_session(10);
    CHECK(tracker_acquire_stream(s.slot, "camera1/main") == 0);
    tracker_set_output_socket(s.slot, 20);
    g_now += DUPLICATE_TAKEOVER_STALE_MS;
    int duplicate = start_session(11);
    s.new_slot = duplicate;
    g_holder_slot = s.slot;
    g_holder_input = 10;
    g_on_sleep = holder_notices_it_was_closed;
    pthread_t sampler, takeover;
    CHECK(pthread_create(&sampler, NULL, sampling_thread, &s) == 0);
    pthread_mutex_lock(&s.mu);
    while (!s.entered)
        pthread_cond_wait(&s.cond, &s.mu);
    pthread_mutex_unlock(&s.mu);
    CHECK(pthread_create(&takeover, NULL, takeover_thread, &s) == 0);
    pthread_mutex_lock(&s.mu);
    while (!s.started)
        pthread_cond_wait(&s.cond, &s.mu);
    pthread_mutex_unlock(&s.mu);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 100000000;
    if (deadline.tv_nsec >= 1000000000) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&s.mu);
    while (!s.registered && pthread_cond_timedwait(&s.cond, &s.mu, &deadline) == 0) {
    }
    CHECK(!s.registered);
    s.release = 1;
    pthread_cond_broadcast(&s.cond);
    pthread_mutex_unlock(&s.mu);
    pthread_join(sampler, NULL);
    pthread_join(takeover, NULL);
    CHECK(s.new_slot == 0);
    CHECK(closed_times(10) == 1 && closed_times(20) == 1);
    tracker_release(duplicate, 11);
    pthread_cond_destroy(&s.cond);
    pthread_mutex_destroy(&s.mu);
}

/* The holder may resume sending while the duplicate waits for its sample. */
static void test_takeover_rechecks_age_after_waiting_for_sample(void) {
    reset();
    blocked_sample_t s = {.mu = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};
    s.slot = start_session(10);
    CHECK(tracker_acquire_stream(s.slot, "camera1/main") == 0);
    g_now += DUPLICATE_TAKEOVER_STALE_MS;
    int duplicate = start_session(11);
    s.new_slot = duplicate;
    g_holder_slot = s.slot;
    g_on_sleep = holder_keeps_sending;
    pthread_t sampler, takeover;
    CHECK(pthread_create(&sampler, NULL, sampling_thread, &s) == 0);
    pthread_mutex_lock(&s.mu);
    while (!s.entered)
        pthread_cond_wait(&s.cond, &s.mu);
    pthread_mutex_unlock(&s.mu);
    CHECK(pthread_create(&takeover, NULL, takeover_thread, &s) == 0);
    pthread_mutex_lock(&s.mu);
    while (!s.started)
        pthread_cond_wait(&s.cond, &s.mu);
    pthread_mutex_unlock(&s.mu);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 100000000;
    if (deadline.tv_nsec >= 1000000000) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&s.mu);
    while (!s.registered && pthread_cond_timedwait(&s.cond, &s.mu, &deadline) == 0) {
    }
    CHECK(!s.registered);
    record_stream_input_progress(s.slot);
    s.release = 1;
    pthread_cond_broadcast(&s.cond);
    pthread_mutex_unlock(&s.mu);
    pthread_join(sampler, NULL);
    pthread_join(takeover, NULL);
    CHECK(s.new_slot == -1);
    CHECK(closed_times(10) == 0);
    tracker_release(duplicate, 11);
    tracker_release(s.slot, 10);
    pthread_cond_destroy(&s.cond);
    pthread_mutex_destroy(&s.mu);
}

/* ---- sockets are closed exactly once ---- */

static void test_each_socket_is_closed_exactly_once(void) {
    reset();
    int a = start_session(10);
    tracker_set_output_socket(a, 20);
    CHECK(tracker_is_current(a, 10, 20));
    tracker_close_output(a, 21); /* not the tracked socket */
    tracker_close_output(a, SRT_INVALID_SOCK);
    CHECK(g_closes == 0 && tracker_is_current(a, 10, 20));
    tracker_close_output(a, 20);
    tracker_close_output(a, 20); /* already closed */
    CHECK(closed_times(20) == 1);
    CHECK(!tracker_is_current(a, SRT_INVALID_SOCK, 20));
    tracker_release(a, 10);
    CHECK(closed_times(10) == 1 && closed_times(20) == 1);
}

static void test_shutdown_closes_every_socket_once(void) {
    reset();
    int a = start_session(10);
    int b = start_session(11);
    tracker_set_output_socket(b, 21);
    tracker_close_all();
    CHECK(closed_times(10) == 1 && closed_times(11) == 1 && closed_times(21) == 1);
    tracker_release(a, 10); /* each session's own release finds its sockets closed */
    tracker_release(b, 11);
    CHECK(closed_times(10) == 1 && closed_times(11) == 1 && closed_times(21) == 1);
    tracker_wait_all(); /* every session released, so this returns */
}

int main(void) {
    g_snap = calloc(MAX_ACTIVE_SESSIONS, sizeof *g_snap);
    test_the_table_is_bounded();
    test_a_free_streamid_is_claimed();
    test_an_empty_streamid_has_no_stream();
    test_a_duplicate_of_a_live_stream_waits_then_is_rejected();
    test_a_stale_holder_is_taken_over();
    test_an_encoder_that_reconnects_at_once_takes_over();
    test_a_stale_holder_that_never_ends_is_closed_once_and_the_newcomer_rejected();
    test_a_takeover_closes_only_the_holder();
    test_a_holder_is_taken_over_once();
    test_shutdown_ends_the_wait();
    test_release_frees_the_stream_and_the_slot_together();
    test_the_streamid_is_free_before_the_close();
    test_a_session_that_never_claimed_releases_cleanly();
    test_a_read_says_which_sockets_are_still_tracked();
    test_no_socket_can_be_closed_during_a_read();
    test_a_blocked_sample_does_not_block_registration();
    test_shutdown_waits_for_a_sample_before_closing();
    test_takeover_waits_for_the_holders_sample();
    test_takeover_rechecks_age_after_waiting_for_sample();
    test_each_socket_is_closed_exactly_once();
    test_shutdown_closes_every_socket_once();
    free(g_snap);
    TEST_SUMMARY("test_tracker");
}
