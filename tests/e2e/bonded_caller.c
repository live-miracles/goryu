/*
 * bonded_caller.c - a test encoder that sends one stream as a bonded SRT group.
 *
 * ffmpeg cannot open a socket group, so the end-to-end tests use this instead. It
 * reads MPEG-TS from stdin (pipe ffmpeg into it), sends it over a broadcast
 * group with one leg per --locals address, and can drop or add a leg part way
 * through. Each leg is bound to a different local address (127.0.0.1 and
 * 127.0.0.2 are both loopback), which gives the relay two distinct peers without
 * needing a second network interface. Built against the same libsrt as Goryu; see
 * scripts/test-e2e.sh.
 *
 *   bonded_caller --port 24011 --streamid demo/key --locals 127.0.0.1,127.0.0.2
 *                 [--host 127.0.0.1] [--passphrase PW] [--latency MS]
 *                 [--drop-leg INDEX --drop-after SECONDS]
 *                 [--add-local IP --add-after SECONDS]
 *                 [--flap-leg INDEX --flap-interval SECONDS --flap-toggles N]
 *                 [--reconnect SECONDS] [--swap-local IP --swap-after SECONDS]
 *                 [--type broadcast|backup|plain] [--weights W,W,...]
 *                 [--sequence KBPS] [--messages N] [--hold SECONDS]
 *                 [--burst N --pause SECONDS] [--full 1] [--large 1]
 *
 * --large 1 pads every message to 1456 bytes, the most libsrt sends in live mode and more than
 * its default allows.
 *
 * --type backup sends a main/backup group: the leg with the highest weight (from
 * --weights, one per leg in --locals order) carries the stream and the others stay
 * idle until it becomes unstable. The default is broadcast, where every leg carries
 * everything.
 *
 * --type plain sends over one ordinary connection instead of a group, from the first --locals
 * address if there is one (the leg options do not apply).
 *
 * --sequence sends the numbered stream of numbered_ts.h at that rate instead of stdin, for
 * --messages messages (default: until killed), then keeps the connection up for --hold
 * seconds without sending: one second lets the last messages arrive, more makes the
 * publisher stale. With --burst it sends nothing for --pause seconds after every N messages.
 * --full 1 makes every message 1316 bytes, as real encoders do, instead of varying the length.
 *
 * --flap-leg closes the leg, then reconnects it, then closes it again, every
 * --flap-interval seconds, N times in all: a link that keeps going up and down.
 *
 * --swap-local replaces the first leg by one from that address, and closes the first before the
 * new one has connected, so the group has no leg for a moment.
 *
 * --reconnect looks at the legs every SECONDS and connects again those that libsrt has given
 * up, as an encoder does when a link has failed. The stream goes on meanwhile.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <srt/srt.h>

#include "numbered_ts.h"

#define TS_CHUNK 1316 /* 7 TS packets: the default SRT live payload size */
#define MAX_LEGS 8

static void die(const char *what) {
    fprintf(stderr, "bonded_caller: %s: %s\n", what, srt_getlasterror_str());
    fflush(stderr);
    _exit(2); /* exit() runs libsrt's static destructors with its threads still live */
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static struct sockaddr_in make_addr(const char *ip, int port) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1) {
        fprintf(stderr, "bonded_caller: bad address %s\n", ip);
        exit(2);
    }
    return sa;
}

static SRT_MEMBERSTATUS member_state(SRTSOCKET group, SRTSOCKET leg) {
    SRT_SOCKGROUPDATA data[2 * MAX_LEGS];
    size_t n = 2 * MAX_LEGS;
    if (srt_group_data(group, data, &n) == SRT_ERROR) return SRT_GST_BROKEN;
    for (size_t i = 0; i < n; ++i)
        if (data[i].id == leg) return data[i].memberstate;
    return SRT_GST_BROKEN; /* no longer a member */
}

/*
 * A leg that joins a group which is already connected connects in the background. Wait,
 * bounded, until it has, or until it has failed.
 */
static int wait_connected(SRTSOCKET leg) {
    for (int i = 0; i < 100; ++i) {
        SRT_SOCKSTATUS st = srt_getsockstate(leg);
        if (st == SRTS_CONNECTED) return 1;
        if (st >= SRTS_BROKEN) return 0;
        usleep(50000);
    }
    return 0;
}

/*
 * Wait, bounded, until no leg is pending, and replace any leg libsrt has left stuck.
 * Call it after every srt_connect_group.
 *
 * libsrt 1.5.6 marks a new member PENDING in groupConnect only after connectIn() has
 * sent the handshake. If the handshake completes first (a busy CI runner), that write
 * overwrites the IDLE the receive thread has just set, and the member stays PENDING on a
 * connected socket for good: the first send closes it, and with every leg stuck it fails
 * with "Connection was broken". libsrt sets IDLE before it reports the socket CONNECTED,
 * so reading the socket state first and the member state second cannot mistake a leg
 * that is still connecting for a stuck one. A stuck leg is closed only once its
 * replacement is connected: if the relay saw the group empty it would end the session,
 * and then reject the replacement as belonging to the old group.
 */
static void settle_legs(SRTSOCKET group, SRT_SOCKGROUPCONFIG *cfg, const struct sockaddr_in *src,
                        int legs, const struct sockaddr_in *target) {
    int pending = 0;
    for (int attempt = 0; attempt < 100; ++attempt) {
        pending = 0;
        for (int i = 0; i < legs; ++i) {
            SRT_SOCKSTATUS st = srt_getsockstate(cfg[i].id);
            if (member_state(group, cfg[i].id) != SRT_GST_PENDING) continue;
            ++pending;
            if (st != SRTS_CONNECTED) continue;
            SRT_SOCKGROUPCONFIG again = srt_prepare_endpoint(
                (const struct sockaddr *)&src[i], (const struct sockaddr *)target, sizeof *target);
            again.weight = cfg[i].weight;
            if (srt_connect_group(group, &again, 1) == SRT_ERROR) die("replace stuck leg");
            if (!wait_connected(again.id)) die("replacement leg did not connect");
            srt_close(cfg[i].id);
            cfg[i].id = again.id;
            fprintf(stderr, "bonded_caller: leg %d was stuck pending, replaced it\n", i);
        }
        if (!pending) return;
        usleep(50000);
    }
    fprintf(stderr, "bonded_caller: %d leg(s) still pending after 5 s, sending anyway\n", pending);
}

/* Connects the broken legs again, without waiting for them: the stream must not stop for a
 * link that is still down. A leg left stuck (see settle_legs) is closed, and connected again
 * the next time. */
static void reconnect_legs(SRTSOCKET group, SRT_SOCKGROUPCONFIG *cfg, const struct sockaddr_in *src,
                           int legs, const struct sockaddr_in *target) {
    for (int i = 0; i < legs; ++i) {
        SRT_SOCKSTATUS st = srt_getsockstate(cfg[i].id);
        if (st == SRTS_CONNECTED && member_state(group, cfg[i].id) == SRT_GST_PENDING)
            srt_close(cfg[i].id);
        if (st < SRTS_BROKEN) continue;
        SRT_SOCKGROUPCONFIG again = srt_prepare_endpoint(
            (const struct sockaddr *)&src[i], (const struct sockaddr *)target, sizeof *target);
        again.weight = cfg[i].weight;
        fprintf(stderr, "bonded_caller: leg %d is broken, connecting it again\n", i);
        if (srt_connect_group(group, &again, 1) == SRT_ERROR)
            fprintf(stderr, "bonded_caller: leg %d: %s\n", i, srt_getlasterror_str());
        else
            cfg[i].id = again.id;
    }
}

int main(int argc, char **argv) {
    const char *host = "127.0.0.1";
    const char *streamid = "";
    const char *passphrase = "";
    const char *locals = NULL;
    const char *add_local = NULL;
    int port = 0;
    int latency = -1;
    int drop_leg = -1;
    double drop_after = 0;
    double add_after = 0;
    int flap_leg = -1;
    double flap_interval = 1.5;
    int flap_toggles = 0;
    double reconnect = 0;
    const char *swap_local = NULL;
    double swap_after = 0;
    const char *type = "broadcast";
    const char *weights = "";
    int sequence_kbps = 0;
    long long messages = 0;
    double hold = 1;
    long long burst = 0;
    double pause_s = 0;
    int full = 0;
    int large = 0;

    for (int i = 1; i + 1 < argc; i += 2) {
        const char *k = argv[i];
        const char *v = argv[i + 1];
        if (!strcmp(k, "--host"))
            host = v;
        else if (!strcmp(k, "--port"))
            port = atoi(v);
        else if (!strcmp(k, "--streamid"))
            streamid = v;
        else if (!strcmp(k, "--passphrase"))
            passphrase = v;
        else if (!strcmp(k, "--locals"))
            locals = v;
        else if (!strcmp(k, "--latency"))
            latency = atoi(v);
        else if (!strcmp(k, "--drop-leg"))
            drop_leg = atoi(v);
        else if (!strcmp(k, "--drop-after"))
            drop_after = atof(v);
        else if (!strcmp(k, "--add-local"))
            add_local = v;
        else if (!strcmp(k, "--add-after"))
            add_after = atof(v);
        else if (!strcmp(k, "--flap-leg"))
            flap_leg = atoi(v);
        else if (!strcmp(k, "--flap-interval"))
            flap_interval = atof(v);
        else if (!strcmp(k, "--flap-toggles"))
            flap_toggles = atoi(v);
        else if (!strcmp(k, "--reconnect"))
            reconnect = atof(v);
        else if (!strcmp(k, "--swap-local"))
            swap_local = v;
        else if (!strcmp(k, "--swap-after"))
            swap_after = atof(v);
        else if (!strcmp(k, "--type"))
            type = v;
        else if (!strcmp(k, "--weights"))
            weights = v;
        else if (!strcmp(k, "--sequence"))
            sequence_kbps = atoi(v);
        else if (!strcmp(k, "--messages"))
            messages = atoll(v);
        else if (!strcmp(k, "--hold"))
            hold = atof(v);
        else if (!strcmp(k, "--burst"))
            burst = atoll(v);
        else if (!strcmp(k, "--pause"))
            pause_s = atof(v);
        else if (!strcmp(k, "--full"))
            full = atoi(v);
        else if (!strcmp(k, "--large"))
            large = atoi(v);
        else {
            fprintf(stderr, "bonded_caller: unknown option %s\n", k);
            return 2;
        }
    }
    if (port <= 0) {
        fprintf(stderr, "bonded_caller: --port is required\n");
        return 2;
    }

    srt_startup();
    int plain = strcmp(type, "plain") == 0;
    if (!plain && strcmp(type, "broadcast") != 0 && strcmp(type, "backup") != 0) {
        fprintf(stderr, "bonded_caller: --type must be broadcast, backup or plain\n");
        return 2;
    }
    SRTSOCKET group = plain ? srt_create_socket()
                            : srt_create_group(strcmp(type, "backup") == 0 ? SRT_GTYPE_BACKUP
                                                                           : SRT_GTYPE_BROADCAST);
    if (group == SRT_INVALID_SOCK) die("srt_create_group");

    /* Groups are live-only, so no SRTO_TRANSTYPE (libsrt rejects it on a group). */
    if (streamid[0]) srt_setsockflag(group, SRTO_STREAMID, streamid, (int)strlen(streamid));
    if (large) {
        int payload = TS_LARGE_MESSAGE;
        if (srt_setsockflag(group, SRTO_PAYLOADSIZE, &payload, sizeof payload) == SRT_ERROR)
            die("SRTO_PAYLOADSIZE");
    }
    if (latency >= 0) srt_setsockflag(group, SRTO_LATENCY, &latency, sizeof latency);
    if (passphrase[0]) {
        int keylen = 16;
        if (srt_setsockflag(group, SRTO_PASSPHRASE, passphrase, (int)strlen(passphrase)) ==
            SRT_ERROR)
            die("SRTO_PASSPHRASE");
        srt_setsockflag(group, SRTO_PBKEYLEN, &keylen, sizeof keylen);
    }

    struct sockaddr_in target = make_addr(host, port);
    struct sockaddr_in src[MAX_LEGS];
    SRT_SOCKGROUPCONFIG cfg[MAX_LEGS];
    int legs = 0;
    char list[256];
    snprintf(list, sizeof list, "%s", locals ? locals : "127.0.0.1,127.0.0.2");
    for (char *tok = strtok(list, ","); tok && legs < MAX_LEGS; tok = strtok(NULL, ",")) {
        src[legs] = make_addr(tok, 0);
        cfg[legs] = srt_prepare_endpoint((struct sockaddr *)&src[legs], (struct sockaddr *)&target,
                                         sizeof target);
        ++legs;
    }
    {
        char wlist[256];
        snprintf(wlist, sizeof wlist, "%s", weights);
        int i = 0;
        for (char *tok = strtok(wlist, ","); tok && i < legs; tok = strtok(NULL, ","), ++i) {
            cfg[i].weight = (uint16_t)atoi(tok);
        }
    }
    if (legs == 0) {
        fprintf(stderr, "bonded_caller: --locals needs at least one address\n");
        return 2;
    }

    if (plain) {
        if (locals && srt_bind(group, (struct sockaddr *)&src[0], sizeof src[0]) == SRT_ERROR)
            die("srt_bind");
        if (srt_connect(group, (struct sockaddr *)&target, sizeof target) == SRT_ERROR)
            die("srt_connect");
        fprintf(stderr, "bonded_caller: connected, plain\n");
        drop_leg = flap_leg = -1;
        add_local = swap_local = NULL;
        reconnect = 0;
    } else {
        if (srt_connect_group(group, cfg, legs) == SRT_ERROR) die("srt_connect_group");
        fprintf(stderr, "bonded_caller: connected, %d leg(s)\n", legs);
        settle_legs(group, cfg, src, legs, &target);
    }

    double start = now_s();
    int dropped = 0, added = 0;
    int flap_done = 0, flap_leg_up = 1;
    double next_flap_at = flap_interval;
    double next_reconnect_at = reconnect;
    char buf[TS_LARGE_MESSAGE];
    long long sent = 0;
    uint64_t run = (uint64_t)getpid() << 32 | (uint64_t)(start * 1000);
    unsigned cc = 0;
    double due = start;
    for (;;) {
        double t = now_s() - start;
        if (drop_leg >= 0 && drop_leg < legs && !dropped && t >= drop_after) {
            srt_close(cfg[drop_leg].id);
            dropped = 1;
            fprintf(stderr, "bonded_caller: dropped leg %d\n", drop_leg);
        }
        if (add_local && !added && t >= add_after && legs < MAX_LEGS) {
            src[legs] = make_addr(add_local, 0);
            cfg[legs] = srt_prepare_endpoint((struct sockaddr *)&src[legs],
                                             (struct sockaddr *)&target, sizeof target);
            if (srt_connect_group(group, &cfg[legs], 1) == SRT_ERROR) die("add leg");
            ++legs;
            settle_legs(group, cfg, src, legs, &target);
            added = 1;
            fprintf(stderr, "bonded_caller: added leg %s\n", add_local);
        }

        if (swap_local && t >= swap_after) {
            SRTSOCKET old = cfg[0].id;
            src[0] = make_addr(swap_local, 0);
            cfg[0] = srt_prepare_endpoint((struct sockaddr *)&src[0], (struct sockaddr *)&target,
                                          sizeof target);
            if (srt_connect_group(group, &cfg[0], 1) == SRT_ERROR) die("swap leg");
            srt_close(old);
            settle_legs(group, cfg, src, legs, &target);
            swap_local = NULL;
            fprintf(stderr, "bonded_caller: swapped leg 0\n");
        }

        if (flap_leg >= 0 && flap_leg < legs && flap_done < flap_toggles && t >= next_flap_at) {
            if (flap_leg_up) {
                srt_close(cfg[flap_leg].id);
                flap_leg_up = 0;
            } else {
                SRT_SOCKGROUPCONFIG again = srt_prepare_endpoint(
                    (struct sockaddr *)&src[flap_leg], (struct sockaddr *)&target, sizeof target);
                again.weight = cfg[flap_leg].weight;
                if (srt_connect_group(group, &again, 1) == SRT_ERROR) die("flap reconnect");
                cfg[flap_leg].id = again.id;
                cfg[flap_leg].weight = again.weight;
                settle_legs(group, cfg, src, legs, &target);
                flap_leg_up = 1;
            }
            ++flap_done;
            next_flap_at = t + flap_interval;
        }

        if (reconnect > 0 && t >= next_reconnect_at) {
            reconnect_legs(group, cfg, src, legs, &target);
            next_reconnect_at = t + reconnect;
        }

        size_t n;
        if (sequence_kbps > 0) {
            if (messages > 0 && sent >= messages) break;
            if (burst > 0 && sent > 0 && sent % burst == 0) due += pause_s;
            double wait = due - now_s();
            if (wait > 0) usleep((useconds_t)(wait * 1e6));
            n = (size_t)numbered_ts_write((unsigned char *)buf,
                                          numbered_ts_packets((uint64_t)sent, full), run,
                                          (uint64_t)sent, numbered_ts_now(), &cc);
            if (large) n = (size_t)numbered_ts_pad((unsigned char *)buf, (int)n);
            due += (double)n * 8 / 1000 / sequence_kbps;
        } else {
            n = fread(buf, 1, TS_CHUNK, stdin);
            if (n == 0) break;
        }
        if (srt_sendmsg2(group, buf, (int)n, NULL) == SRT_ERROR) die("srt_sendmsg2");
        ++sent;
    }
    fprintf(stderr, "bonded_caller: sent %lld message(s)\n", sent);
    if (sequence_kbps > 0) usleep((useconds_t)(hold * 1e6));

    srt_close(group);
    srt_cleanup();
    return 0;
}
