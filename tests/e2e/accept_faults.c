/* Preloaded into goryu (LD_PRELOAD) to make its publisher port go wrong in ways a caller cannot
 * bring about on demand. ACCEPT_FAULT names what:
 *
 *   late   every srt_accept is made 4 s late, so a caller that has left by then is gone
 *          from libsrt's queue, while the listener still counts as ready
 *   fail   every srt_accept fails
 *   poll   every srt_epoll_uwait fails, from the third on */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <srt/srt.h>

static int fault_is(const char *name) {
    const char *fault = getenv("ACCEPT_FAULT");
    return fault && strcmp(fault, name) == 0;
}

SRTSOCKET srt_accept(SRTSOCKET lsn, struct sockaddr *addr, int *addrlen) {
    static SRTSOCKET (*real)(SRTSOCKET, struct sockaddr *, int *);
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "srt_accept");
    if (fault_is("fail")) return SRT_INVALID_SOCK;
    if (fault_is("late")) sleep(4);
    return real(lsn, addr, addrlen);
}

int srt_epoll_uwait(int eid, SRT_EPOLL_EVENT *events, int size, int64_t timeout_ms) {
    static int (*real)(int, SRT_EPOLL_EVENT *, int, int64_t);
    static int calls;
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "srt_epoll_uwait");
    if (fault_is("poll") && ++calls > 2) return SRT_ERROR;
    return real(eid, events, size, timeout_ms);
}
