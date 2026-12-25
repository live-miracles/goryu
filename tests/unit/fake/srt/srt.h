#ifndef FAKE_SRT_H
#define FAKE_SRT_H

/* Stands in for libsrt's <srt/srt.h> in the unit tests, which build without libsrt
 * installed. It declares only what the tested modules take from libsrt; the tests
 * define the functions (srt_close() records what was closed). Keep these equal to
 * libsrt's. */

#include <stdint.h>
#include <sys/socket.h>
#include <syslog.h> /* LOG_ERR; libsrt's logging_api.h includes it */

typedef int SRTSOCKET;
#define SRT_INVALID_SOCK (-1)

#define SRT_ERROR (-1)

int srt_close(SRTSOCKET u);

#define SRT_EASYNCRCV 6002
const char *srt_getlasterror_str(void);
int srt_getlasterror(int *errno_loc);

typedef enum { SRTO_RCVSYN = 2 } SRT_SOCKOPT;

typedef int srt_listen_callback_fn(void *opaq, SRTSOCKET ns, int hsversion,
                                   const struct sockaddr *peeraddr, const char *streamid);
SRTSOCKET srt_create_socket(void);
int srt_bind(SRTSOCKET u, const struct sockaddr *name, int namelen);
int srt_listen_callback(SRTSOCKET lsn, srt_listen_callback_fn *hook_fn, void *hook_opaque);
int srt_listen(SRTSOCKET u, int backlog);
SRTSOCKET srt_accept(SRTSOCKET u, struct sockaddr *addr, int *addrlen);

#define SRT_EPOLL_IN 0x1
#define SRT_EPOLL_ERR 0x8
typedef struct SRT_EPOLL_EVENT_STR {
    SRTSOCKET fd;
    int events;
} SRT_EPOLL_EVENT;
int srt_epoll_create(void);
int srt_epoll_add_usock(int eid, SRTSOCKET u, const int *events);
int srt_epoll_uwait(int eid, SRT_EPOLL_EVENT *fdsSet, int fdsSize, int64_t msTimeOut);
int srt_epoll_release(int eid);

typedef void SRT_LOG_HANDLER_FN(void *opaque, int level, const char *file, int line,
                                const char *area, const char *message);
void srt_setloglevel(int ll);
void srt_setloghandler(void *opaque, SRT_LOG_HANDLER_FN *handler);

#endif
