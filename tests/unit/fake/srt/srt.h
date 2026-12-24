#ifndef FAKE_SRT_H
#define FAKE_SRT_H

/* Stands in for libsrt's <srt/srt.h> in the unit tests, which build without libsrt
 * installed. It declares only what tracker.c and srt_log.c take from libsrt; the tests
 * define the functions (srt_close() records what was closed). Keep these equal to
 * libsrt's. */

#include <syslog.h> /* LOG_ERR; libsrt's logging_api.h includes it */

typedef int SRTSOCKET;
#define SRT_INVALID_SOCK (-1)

int srt_close(SRTSOCKET u);

typedef void SRT_LOG_HANDLER_FN(void *opaque, int level, const char *file, int line,
                                const char *area, const char *message);
void srt_setloglevel(int ll);
void srt_setloghandler(void *opaque, SRT_LOG_HANDLER_FN *handler);

#endif
