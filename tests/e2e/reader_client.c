/*
 * reader_client.c - many SRT readers in one process, for the serve-mode tests.
 *
 * Opens --count reader connections, reads them all on one thread and checks that each gets
 * every message of a numbered stream (bonded_caller --sequence, see numbered_ts.h) once,
 * whole and in order. Every 200 ms it replaces the --report file with one JSON array, an
 * object per reader:
 *
 *   port         its local UDP port, which up to READERS_PER_PORT readers share
 *   state        "open", "closed" (by the relay) or "failed" (never connected)
 *   closed_ms    how long after its connect it was closed, 0 while open
 *   messages     received
 *   publishers   publisher runs seen, and first / last message number of the newest
 *   late_starts  runs whose first message was not number 0
 *   missing      message numbers skipped within a run
 *   lost_run, lost_from, lost_to   the newest gap: which run seen (1 is the first), and the
 *                message numbers on both sides of it
 *   disordered   messages that came twice or out of order
 *   bad          messages that are not whole
 *   max_pause_ms longest time between two messages of the same run
 *   max_delay_ms longest time from sending a message to reading it, latencies included
 *
 *   reader_client --port 24011 --streamid demo/key --report FILE [--host IP] [--count N]
 *                 [--freeze N]     the first N readers stop reading, connections up
 *                 [--freeze-after SECONDS]
 *                 [--rcvbuf BYTES] [--tlpktdrop 0|1] [--latency MS] [--passphrase PW]
 *                 [--seconds S]    leave after S seconds (default: when killed)
 *                 [--group 1]      connect as a socket group, which the reader port refuses
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <srt/srt.h>

#include "numbered_ts.h"

#define MAX_COUNT 2000
/* A UDP port has two libsrt threads, so hundreds of readers share a few ports. */
#define READERS_PER_PORT 32

typedef struct reader {
    SRTSOCKET sock;
    const char *state;
    int port;
    int frozen;
    int read_events; /* what it is watched for */
    double connected_at, closed_at, last_at, max_pause, max_delay;
    long long messages, publishers, late_starts, missing, disordered, bad;
    long long lost_run;
    uint64_t lost_from, lost_to;
    uint64_t publisher, first, last;
} reader_t;

static reader_t g_readers[MAX_COUNT];
static int g_count = 1;
static volatile sig_atomic_t g_stop;

static void on_signal(int s) {
    (void)s;
    g_stop = 1;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* The report is written on a thread of its own: a busy disk can hold a write up for a second,
 * and that must not look like a pause in the stream. */
static pthread_mutex_t g_report_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_report_cond = PTHREAD_COND_INITIALIZER;
static char *g_report; /* the newest one, not written yet; under the lock */
static int g_reports_end;

static void *report_main(void *arg) {
    const char *path = arg;
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    pthread_mutex_lock(&g_report_mu);
    for (;;) {
        while (!g_report && !g_reports_end)
            pthread_cond_wait(&g_report_cond, &g_report_mu);
        if (!g_report) break;
        char *text = g_report;
        g_report = NULL;
        pthread_mutex_unlock(&g_report_mu);
        FILE *f = fopen(tmp, "w");
        if (f) {
            int ok = fputs(text, f) >= 0;
            if (fclose(f) == 0 && ok)
                rename(tmp, path);
            else
                perror("reader_client: report");
        }
        free(text);
        pthread_mutex_lock(&g_report_mu);
    }
    pthread_mutex_unlock(&g_report_mu);
    return NULL;
}

static void write_report(void) {
    char *text = NULL;
    size_t size = 0;
    FILE *f = open_memstream(&text, &size);
    if (!f) return;
    fputc('[', f);
    for (int i = 0; i < g_count; ++i) {
        const reader_t *r = &g_readers[i];
        fprintf(f,
                "%s{\"reader\":%d,\"port\":%d,\"state\":\"%s\",\"frozen\":%s,\"closed_ms\":%.0f,"
                "\"messages\":%lld,\"publishers\":%lld,\"first\":%llu,\"last\":%llu,"
                "\"late_starts\":%lld,\"lost_run\":%lld,\"lost_from\":%llu,\"lost_to\":%llu,"
                "\"missing\":%lld,\"disordered\":%lld,\"bad\":%lld,"
                "\"max_pause_ms\":%.0f,\"max_delay_ms\":%.0f}",
                i ? ",\n" : "", i, r->port, r->state, r->frozen ? "true" : "false",
                r->closed_at ? (r->closed_at - r->connected_at) * 1000 : 0, r->messages,
                r->publishers, (unsigned long long)r->first, (unsigned long long)r->last,
                r->late_starts, r->lost_run, (unsigned long long)r->lost_from,
                (unsigned long long)r->lost_to, r->missing, r->disordered, r->bad,
                r->max_pause * 1000, r->max_delay * 1000);
    }
    fputs("]\n", f);
    fclose(f);
    pthread_mutex_lock(&g_report_mu);
    free(g_report);
    g_report = text;
    pthread_cond_signal(&g_report_cond);
    pthread_mutex_unlock(&g_report_mu);
}

static void check_message(reader_t *r, const unsigned char *buf, int len) {
    double t = now_s(), sent_at;
    uint64_t publisher, number;
    ++r->messages;
    if (numbered_ts_read(buf, len, &publisher, &number, &sent_at) != 0) {
        ++r->bad;
        return;
    }
    if (t - sent_at > r->max_delay) r->max_delay = t - sent_at;
    if (!r->publishers || publisher != r->publisher) {
        ++r->publishers;
        r->publisher = publisher;
        r->first = number;
        if (number != 0) ++r->late_starts;
    } else {
        if (number <= r->last) {
            ++r->disordered;
            return;
        }
        if (number != r->last + 1) {
            r->missing += (long long)(number - r->last - 1);
            r->lost_run = r->publishers;
            r->lost_from = r->last;
            r->lost_to = number;
        }
        if (t - r->last_at > r->max_pause) r->max_pause = t - r->last_at;
    }
    r->last = number;
    r->last_at = t;
}

static void end(reader_t *r) {
    r->state = "closed";
    r->closed_at = now_s();
    srt_close(r->sock);
}

static void read_all(reader_t *r) {
    unsigned char buf[1500];
    for (;;) {
        int n = srt_recvmsg2(r->sock, (char *)buf, sizeof buf, NULL);
        if (n > 0) {
            check_message(r, buf, n);
            continue;
        }
        if (srt_getlasterror(NULL) == SRT_EASYNCRCV) return;
        end(r);
        return;
    }
}

int main(int argc, char **argv) {
    const char *host = "127.0.0.1", *streamid = "", *report = NULL, *passphrase = "";
    int port = 0, freeze = 0, rcvbuf = 0, tlpktdrop = 1, latency = -1, group = 0;
    double freeze_after = 0, seconds = 0;
    for (int i = 1; i + 1 < argc; i += 2) {
        const char *k = argv[i], *v = argv[i + 1];
        if (!strcmp(k, "--host"))
            host = v;
        else if (!strcmp(k, "--port"))
            port = atoi(v);
        else if (!strcmp(k, "--streamid"))
            streamid = v;
        else if (!strcmp(k, "--report"))
            report = v;
        else if (!strcmp(k, "--count"))
            g_count = atoi(v);
        else if (!strcmp(k, "--freeze"))
            freeze = atoi(v);
        else if (!strcmp(k, "--freeze-after"))
            freeze_after = atof(v);
        else if (!strcmp(k, "--rcvbuf"))
            rcvbuf = atoi(v);
        else if (!strcmp(k, "--tlpktdrop"))
            tlpktdrop = atoi(v);
        else if (!strcmp(k, "--latency"))
            latency = atoi(v);
        else if (!strcmp(k, "--passphrase"))
            passphrase = v;
        else if (!strcmp(k, "--seconds"))
            seconds = atof(v);
        else if (!strcmp(k, "--group"))
            group = atoi(v);
        else {
            fprintf(stderr, "reader_client: unknown option %s\n", k);
            return 2;
        }
    }
    if (port <= 0 || !report || g_count < 1 || g_count > MAX_COUNT) {
        fprintf(stderr, "reader_client: --port and --report are required, --count 1 to %d\n",
                MAX_COUNT);
        return 2;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    struct sockaddr_in target;
    memset(&target, 0, sizeof target);
    target.sin_family = AF_INET;
    target.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, host, &target.sin_addr);
    struct sockaddr_in local;
    memset(&local, 0, sizeof local);

    pthread_t reporter;
    if (pthread_create(&reporter, NULL, report_main, (void *)report) != 0) return 2;

    srt_startup();
    /* libsrt writes an error for every packet a frozen reader has no room for. */
    srt_setloglevel(LOG_CRIT);
    int ep = srt_epoll_create();
    /* A frozen reader is still watched for its end. */
    const int until_closed = SRT_EPOLL_ERR, readable = SRT_EPOLL_IN | SRT_EPOLL_ERR;
    for (int i = 0; i < g_count && !g_stop; ++i) {
        reader_t *r = &g_readers[i];
        r->state = "failed";
        r->frozen = i < freeze;
        r->sock = group ? srt_create_group(SRT_GTYPE_BROADCAST) : srt_create_socket();
        if (streamid[0]) srt_setsockflag(r->sock, SRTO_STREAMID, streamid, (int)strlen(streamid));
        if (passphrase[0])
            srt_setsockflag(r->sock, SRTO_PASSPHRASE, passphrase, (int)strlen(passphrase));
        if (latency >= 0) srt_setsockflag(r->sock, SRTO_LATENCY, &latency, sizeof latency);
        if (rcvbuf) srt_setsockflag(r->sock, SRTO_RCVBUF, &rcvbuf, sizeof rcvbuf);
        if (!group) {
            srt_setsockflag(r->sock, SRTO_TLPKTDROP, &tlpktdrop, sizeof tlpktdrop);
            if (i % READERS_PER_PORT == 0) {
                memset(&local, 0, sizeof local);
                local.sin_family = AF_INET;
            }
            int len = sizeof local;
            if (srt_bind(r->sock, (struct sockaddr *)&local, sizeof local) == SRT_ERROR ||
                srt_getsockname(r->sock, (struct sockaddr *)&local, &len) == SRT_ERROR) {
                fprintf(stderr, "reader_client: bind: %s\n", srt_getlasterror_str());
            }
        }
        if (srt_connect(r->sock, (struct sockaddr *)&target, sizeof target) == SRT_ERROR) {
            fprintf(stderr, "reader_client: reader %d: connect: %s (%s)\n", i,
                    srt_getlasterror_str(), srt_rejectreason_str(srt_getrejectreason(r->sock)));
            srt_close(r->sock);
            continue;
        }
        int off = 0;
        srt_setsockflag(r->sock, SRTO_RCVSYN, &off, sizeof off);
        struct sockaddr_in own;
        int own_len = sizeof own;
        if (srt_getsockname(r->sock, (struct sockaddr *)&own, &own_len) != SRT_ERROR)
            r->port = ntohs(own.sin_port);
        r->state = "open";
        r->connected_at = now_s();
        r->read_events = r->frozen && freeze_after <= 0 ? until_closed : readable;
        srt_epoll_add_usock(ep, r->sock, &r->read_events);
    }
    fprintf(stderr, "reader_client: %d reader(s) tried\n", g_count);
    write_report();

    double start = now_s(), next_report = 0;
    int freezing = freeze > 0 && freeze_after > 0;
    while (!g_stop && (seconds <= 0 || now_s() - start < seconds)) {
        if (freezing && now_s() - start >= freeze_after) {
            freezing = 0;
            for (int i = 0; i < freeze && i < g_count; ++i) {
                g_readers[i].read_events = until_closed;
                srt_epoll_update_usock(ep, g_readers[i].sock, &g_readers[i].read_events);
            }
        }
        SRT_EPOLL_EVENT ev[256];
        int n = srt_epoll_uwait(ep, ev, 256, 100);
        for (int e = 0; e < n; ++e) {
            for (int i = 0; i < g_count; ++i) {
                reader_t *r = &g_readers[i];
                if (r->sock != ev[e].fd || r->state[0] != 'o') continue;
                if (r->read_events == until_closed)
                    end(r);
                else
                    read_all(r);
            }
        }
        if (n < 0) usleep(100000);
        if (now_s() >= next_report) {
            /* A connection that ended before it was watched raises no event. */
            for (int i = 0; i < g_count; ++i) {
                reader_t *r = &g_readers[i];
                if (r->state[0] == 'o' && srt_getsockstate(r->sock) > SRTS_CONNECTED) end(r);
            }
            write_report();
            next_report = now_s() + 0.2;
        }
    }
    write_report();
    pthread_mutex_lock(&g_report_mu);
    g_reports_end = 1;
    pthread_cond_signal(&g_report_cond);
    pthread_mutex_unlock(&g_report_mu);
    pthread_join(reporter, NULL);
    for (int i = 0; i < g_count; ++i)
        if (g_readers[i].state[0] == 'o') srt_close(g_readers[i].sock);
    srt_cleanup();
    return 0;
}
