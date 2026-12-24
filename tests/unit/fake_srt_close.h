#ifndef FAKE_SRT_CLOSE_H
#define FAKE_SRT_CLOSE_H

/* libsrt's srt_close, recorded: g_closed[sock] counts the closes of one socket and
 * g_closes all of them. A socket number outside the table fails the test. */

#include "test.h"

#include <srt/srt.h>
#include <string.h>

#define FAKE_SOCKETS 4096

static int g_closed[FAKE_SOCKETS];
static int g_closes;
static void (*g_on_close)(SRTSOCKET sock);

int srt_close(SRTSOCKET u) {
    ++g_closes;
    if (u < 0 || u >= FAKE_SOCKETS) {
        ++g_failures;
        printf("  FAIL srt_close of socket %d, outside the fake's table\n", u);
        return -1;
    }
    ++g_closed[u];
    if (g_on_close) g_on_close(u);
    return 0;
}

__attribute__((unused)) static void fake_close_reset(void) {
    memset(g_closed, 0, sizeof g_closed);
    g_closes = 0;
    g_on_close = NULL;
}

#endif
