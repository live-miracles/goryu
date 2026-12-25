/*
 * bench_client.c - the load generator of scripts/benchmark.sh: one publisher, or many readers.
 *
 *   bench_client publish --port P --streamid S --file CLIP.ts --rate BITS_PER_SECOND
 *                        [--skip N]    leave out every Nth message, to see that the readers notice
 *   bench_client read    --port P --streamid S --file CLIP.ts --count N
 *   bench_client check   --file CLIP.ts
 *
 * The publisher sends the clip once, in 1316-byte messages at a constant rate. A reader compares
 * every video frame with the clip. A server may remux the stream, so what is compared is what
 * survives that: the time from one frame to the next, the continuity counters, and the size of
 * the frame's payload. The clip has no B-frames and one frame per PES packet, at FRAME_TICKS.
 *
 * Both print a "ready" line once connected. SIGUSR1 starts the measured window and SIGUSR2 ends
 * it: then one JSON object goes to stdout and the program exits.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/sock_diag.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <srt/srt.h>

#define TS_PACKET 188
#define MESSAGE (7 * TS_PACKET)
#define FRAME_TICKS 3600 /* 25 frames a second, on the 90 kHz clock */
#define LATENCY_MS 200
#define MAX_READERS 200
/* A UDP port has one libsrt receive thread and one kernel buffer. */
#define READERS_PER_PORT 10
#define UDP_BUFFER (16 * 1024 * 1024)
/* A remuxer may write 3-byte start codes as 4, and add or drop a delimiter. A lost TS packet is
 * about 184 bytes. */
#define SIZE_SLACK 100
#define ALIGN_FRAMES 6

typedef struct frame {
    int64_t pts;
    int size;
    int damaged;
} frame_t;

/* Takes a stream of TS packets apart into the frames of its video. */
typedef struct demux {
    int pid;        /* of the video, -1 until the first video PES packet */
    int cc[0x2000]; /* continuity counter + 1 */
    int open;       /* a frame has started */
    frame_t frame;
} demux_t;

static void demux_init(demux_t *d) {
    memset(d, 0, sizeof *d);
    d->pid = -1;
}

/* 1 when `p` starts a new frame, and *done is the one before it, if there was one. */
static int demux_packet(demux_t *d, const unsigned char *p, frame_t *done) {
    int pid = (p[1] & 0x1f) << 8 | p[2], start = p[1] & 0x40, has_payload = p[3] & 0x10;
    if (pid == 0x1fff || !has_payload) return 0;
    int lost = d->cc[pid] && (p[3] & 0x0f) != d->cc[pid] % 16;
    d->cc[pid] = (p[3] & 0x0f) + 1;
    int at = 4;
    if (p[3] & 0x20) at += 1 + p[4];
    if (at >= TS_PACKET) return 0;
    if (start && at + 14 <= TS_PACKET && p[at] == 0 && p[at + 1] == 0 && p[at + 2] == 1 &&
        (p[at + 3] & 0xf0) == 0xe0) {
        const unsigned char *h = p + at;
        int had = d->open;
        if (lost) d->frame.damaged = 1;
        *done = d->frame;
        d->pid = pid;
        d->open = 1;
        d->frame.damaged = 0;
        d->frame.pts = (int64_t)(h[9] >> 1 & 7) << 30 | h[10] << 22 | (h[11] >> 1) << 15 |
                       h[12] << 7 | h[13] >> 1;
        d->frame.size = TS_PACKET - at - 9 - h[8];
        return had;
    }
    if (pid == d->pid) {
        if (lost) d->frame.damaged = 1;
        d->frame.size += TS_PACKET - at;
    }
    return 0;
}

/* --- the clip --- */

static unsigned char *g_clip;
static size_t g_clip_len;
static int *g_sizes; /* of its frames */
static int g_frames;

static int load_clip(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END) != 0) return -1;
    long len = ftell(f);
    rewind(f);
    if (len <= 0 || !(g_clip = malloc((size_t)len))) return -1;
    if (fread(g_clip, 1, (size_t)len, f) != (size_t)len) return -1;
    fclose(f);
    g_clip_len = (size_t)len / TS_PACKET * TS_PACKET;
    g_sizes = malloc(g_clip_len / TS_PACKET * sizeof *g_sizes);
    static demux_t d;
    demux_init(&d);
    frame_t done;
    int64_t last = -1;
    for (size_t at = 0; at < g_clip_len; at += TS_PACKET) {
        if (g_clip[at] != 0x47) return -1;
        if (!demux_packet(&d, g_clip + at, &done)) continue;
        if (done.damaged || (last >= 0 && done.pts != last + FRAME_TICKS)) return -1;
        last = done.pts;
        g_sizes[g_frames++] = done.size;
    }
    return g_frames > ALIGN_FRAMES ? 0 : -1;
}

/* --- common --- */

static volatile sig_atomic_t g_begin, g_end;
static void on_signal(int s) {
    if (s == SIGUSR1)
        g_begin = 1;
    else
        g_end = 1;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static struct sockaddr_in g_target;

/* --- the publisher --- */

static int publish(const char *streamid, double rate, size_t skip) {
    int latency = LATENCY_MS;
    SRTSOCKET s = srt_create_socket();
    srt_setsockflag(s, SRTO_STREAMID, streamid, (int)strlen(streamid));
    srt_setsockflag(s, SRTO_LATENCY, &latency, sizeof latency);
    if (srt_connect(s, (struct sockaddr *)&g_target, sizeof g_target) == SRT_ERROR) {
        fprintf(stderr, "publish: connect: %s\n", srt_getlasterror_str());
        return 1;
    }
    printf("ready\n");
    fflush(stdout);
    double start = now_s(), max_late = 0;
    int begun = 0;
    SRT_TRACEBSTATS b, e;
    memset(&b, 0, sizeof b);
    for (size_t at = 0; at + MESSAGE <= g_clip_len && !g_end; at += MESSAGE) {
        double due = start + (double)at * 8 / rate, late = now_s() - due;
        if (late < 0) {
            struct timespec ts = {(time_t)due, (long)((due - (double)(time_t)due) * 1e9)};
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        }
        if (g_begin && !begun) {
            begun = 1;
            srt_bstats(s, &b, 0);
        }
        if (begun && late > max_late) max_late = late;
        if (skip && at / MESSAGE % skip == skip - 1) continue;
        if (srt_sendmsg2(s, (char *)g_clip + at, MESSAGE, NULL) == SRT_ERROR) {
            fprintf(stderr, "publish: send: %s\n", srt_getlasterror_str());
            return 1;
        }
    }
    if (!g_end || !begun) {
        fprintf(stderr, "publish: the clip ended before the window did\n");
        return 1;
    }
    srt_bstats(s, &e, 0);
    printf("{\"sent\":%lld,\"send_dropped\":%d,\"retransmitted\":%d,\"max_late_ms\":%.0f}\n",
           (long long)(e.pktSentTotal - b.pktSentTotal), e.pktSndDropTotal - b.pktSndDropTotal,
           e.pktRetransTotal - b.pktRetransTotal, max_late * 1000);
    return 0;
}

/* --- the readers --- */

typedef struct reader {
    SRTSOCKET sock;
    int open;
    demux_t demux;
    int64_t last_pts;
    int started;             /* last_pts is set */
    int seen;                /* whole frames in a row so far, until they are found in the clip */
    int early[ALIGN_FRAMES]; /* the sizes of those */
    int aligned;             /* they were found */
    int64_t offset;          /* of frame 0 of the clip, in ticks */
    long long frames, missing, damaged, unaligned;
    int dropped0, retrans0;
} reader_t;

static reader_t g_readers[MAX_READERS];
static int g_counting;

static int same_size(int a, int b) {
    return abs(a - b) <= SIZE_SLACK;
}

static void align(reader_t *r, int64_t pts) {
    for (int i = 0; i + ALIGN_FRAMES <= g_frames; ++i) {
        int k = 0;
        while (k < ALIGN_FRAMES && same_size(r->early[k], g_sizes[i + k]))
            ++k;
        if (k < ALIGN_FRAMES) continue;
        r->offset = pts - (int64_t)(i + ALIGN_FRAMES - 1) * FRAME_TICKS;
        r->aligned = 1;
        return;
    }
    r->seen = 0; /* a frame among them was cut: try with the next ones */
}

static void on_frame(reader_t *r, const frame_t *f) {
    int gap = 0;
    if (r->started) {
        /* Rounded: a remuxer may not keep the clock to the tick. */
        gap = (int)((f->pts - r->last_pts + FRAME_TICKS / 2) / FRAME_TICKS) - 1;
        if (gap < 0) gap = 0;
    }
    r->started = 1;
    r->last_pts = f->pts;
    if (!r->aligned) {
        if (gap || f->damaged) r->seen = 0;
        if (!f->damaged) r->early[r->seen++] = f->size;
        if (r->seen == ALIGN_FRAMES) align(r, f->pts);
    }
    if (!g_counting) return;
    ++r->frames;
    r->missing += gap;
    int wrong = f->damaged;
    if (r->aligned) {
        int64_t i = (f->pts - r->offset + FRAME_TICKS / 2) / FRAME_TICKS;
        if (i < 0 || i >= g_frames || !same_size(f->size, g_sizes[i])) wrong = 1;
    } else {
        ++r->unaligned;
    }
    r->damaged += wrong;
}

static void read_all(reader_t *r) {
    unsigned char buf[1500];
    for (;;) {
        int n = srt_recvmsg2(r->sock, (char *)buf, sizeof buf, NULL);
        if (n <= 0) {
            if (srt_getlasterror(NULL) == SRT_EASYNCRCV) return;
            r->open = 0;
            srt_close(r->sock);
            return;
        }
        if (n % TS_PACKET) ++r->damaged;
        frame_t done;
        for (int at = 0; at + TS_PACKET <= n; at += TS_PACKET)
            if (demux_packet(&r->demux, buf + at, &done)) on_frame(r, &done);
    }
}

/* A UDP socket with a buffer that the machine's limit does not cut, where root may do that: the
 * readers' own losses must not be counted against the server. */
static int udp_port(struct sockaddr_in *local) {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    socklen_t len = sizeof *local;
    memset(local, 0, sizeof *local);
    local->sin_family = AF_INET;
    local->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || bind(fd, (struct sockaddr *)local, sizeof *local) != 0 ||
        getsockname(fd, (struct sockaddr *)local, &len) != 0) {
        perror("read: udp port");
        exit(1);
    }
    return fd;
}

static long udp_drops(int fd) {
    uint32_t info[SK_MEMINFO_VARS] = {0};
    socklen_t len = sizeof info;
    return getsockopt(fd, SOL_SOCKET, SO_MEMINFO, info, &len) == 0 ? (long)info[SK_MEMINFO_DROPS]
                                                                   : 0;
}

static int read_streams(const char *streamid, int count) {
    int latency = LATENCY_MS, off = 0;
    int fds[MAX_READERS], ports = 0, connected = 0, buffer = UDP_BUFFER;
    struct sockaddr_in local;
    for (int i = 0; i < count; ++i) {
        reader_t *r = &g_readers[i];
        demux_init(&r->demux);
        r->sock = srt_create_socket();
        srt_setsockflag(r->sock, SRTO_STREAMID, streamid, (int)strlen(streamid));
        srt_setsockflag(r->sock, SRTO_LATENCY, &latency, sizeof latency);
        int rc;
        if (i % READERS_PER_PORT == 0) {
            int fd = udp_port(&local);
            rc = srt_bind_acquire(r->sock, fd);
            /* After the bind, which sets the size itself. */
            if (setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &buffer, sizeof buffer) != 0 && i == 0)
                fprintf(stderr, "read: UDP buffer not enlarged: %s\n", strerror(errno));
            fds[ports++] = fd;
        } else {
            rc = srt_bind(r->sock, (struct sockaddr *)&local, sizeof local);
        }
        if (rc == SRT_ERROR ||
            srt_connect(r->sock, (struct sockaddr *)&g_target, sizeof g_target) == SRT_ERROR) {
            fprintf(stderr, "read: reader %d: %s\n", i, srt_getlasterror_str());
            continue; /* the socket stays, and with it the port */
        }
        srt_setsockflag(r->sock, SRTO_RCVSYN, &off, sizeof off);
        r->open = 1;
        ++connected;
    }
    printf("ready\n");
    fflush(stdout);

    long drops0 = 0, drops = 0;
    double start = 0;
    while (!g_end) {
        if (g_begin && !g_counting) {
            g_counting = 1;
            start = now_s();
            for (int i = 0; i < ports; ++i)
                drops0 += udp_drops(fds[i]);
            for (int i = 0; i < count; ++i) {
                SRT_TRACEBSTATS t;
                if (!g_readers[i].open || srt_bstats(g_readers[i].sock, &t, 0) != 0) continue;
                g_readers[i].dropped0 = t.pktRcvDropTotal;
                g_readers[i].retrans0 = t.pktRcvLossTotal;
            }
        }
        /* Not an epoll that wakes for every packet: that took the CPU the load needs. libsrt's
         * buffer holds far more than these 5 ms. */
        for (int i = 0; i < count; ++i)
            if (g_readers[i].open) read_all(&g_readers[i]);
        usleep(5000);
    }
    double seconds = now_s() - start;
    /* What a reader should have got: less two frames for the edges of the window, and five
     * for frames on their way, as one that arrived late is not a lost one. */
    int expected = (int)(seconds * 90000 / FRAME_TICKS) - 7;
    long long stalled = 0;
    int still_open = 0, clean = 0, lost = 0, dropped = 0;
    long long frames = 0, missing = 0, damaged = 0, unaligned = 0;
    for (int i = 0; i < ports; ++i)
        drops += udp_drops(fds[i]);
    for (int i = 0; i < count; ++i) {
        reader_t *r = &g_readers[i];
        SRT_TRACEBSTATS t;
        if (r->open && srt_bstats(r->sock, &t, 0) == 0) {
            dropped += t.pktRcvDropTotal - r->dropped0;
            lost += t.pktRcvLossTotal - r->retrans0;
        }
        /* Frames that never came leave no gap when nothing came after them. */
        if (r->frames + r->missing < expected) {
            stalled += expected - r->frames - r->missing;
            r->missing = expected - r->frames;
        }
        still_open += r->open;
        clean += r->open && !r->missing && !r->damaged && !r->unaligned;
        frames += r->frames;
        missing += r->missing;
        damaged += r->damaged;
        unaligned += r->unaligned;
    }
    printf("{\"readers\":%d,\"connected\":%d,\"open\":%d,\"clean\":%d,\"frames\":%lld,"
           "\"missing\":%lld,\"damaged\":%lld,\"stalled\":%lld,\"unaligned\":%lld,\"srt_lost\":%d,"
           "\"srt_dropped\":%d,\"udp_drops\":%ld}\n",
           count, connected, still_open, clean, frames, missing, damaged, stalled, unaligned, lost,
           dropped, drops - drops0);
    return 0;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "", *streamid = "", *file = NULL;
    int port = 0, count = 1, skip = 0;
    double rate = 0;
    for (int i = 2; i + 1 < argc; i += 2) {
        const char *k = argv[i], *v = argv[i + 1];
        if (!strcmp(k, "--port"))
            port = atoi(v);
        else if (!strcmp(k, "--streamid"))
            streamid = v;
        else if (!strcmp(k, "--file"))
            file = v;
        else if (!strcmp(k, "--count"))
            count = atoi(v);
        else if (!strcmp(k, "--skip"))
            skip = atoi(v);
        else if (!strcmp(k, "--rate"))
            rate = atof(v);
        else {
            fprintf(stderr, "bench_client: unknown option %s\n", k);
            return 2;
        }
    }
    if (!file || load_clip(file) != 0) {
        fprintf(stderr,
                "bench_client: --file must be a constant 25 fps MPEG-TS without B-frames\n");
        return 2;
    }
    if (!strcmp(mode, "check")) {
        printf("%d frames, %zu bytes\n", g_frames, g_clip_len);
        return 0;
    }
    g_target.sin_family = AF_INET;
    g_target.sin_port = htons((uint16_t)port);
    g_target.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    /* Only this thread takes the signals, not libsrt's. */
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    srt_startup();
    srt_setloglevel(LOG_CRIT);
    signal(SIGUSR1, on_signal);
    signal(SIGUSR2, on_signal);
    int rc = 2;
    if (!strcmp(mode, "publish") && port > 0 && rate > 0) {
        SRTSOCKET warm = srt_create_socket(); /* starts libsrt's threads with the signals off */
        pthread_sigmask(SIG_UNBLOCK, &set, NULL);
        srt_close(warm);
        rc = publish(streamid, rate, (size_t)skip);
    } else if (!strcmp(mode, "read") && port > 0 && count >= 1 && count <= MAX_READERS) {
        /* Its threads start with each connection, so the signals wait until all are up: the
         * script sends none before the ready line. */
        pthread_sigmask(SIG_UNBLOCK, &set, NULL);
        rc = read_streams(streamid, count);
    } else {
        fprintf(stderr, "Usage: see the top of bench_client.c\n");
    }
    fflush(stdout);
    _exit(rc); /* closing hundreds of connections politely takes long and measures nothing */
}
