#ifndef PUBLISH_HOOK_H
#define PUBLISH_HOOK_H

#include <sys/socket.h>

/* How long a new publisher may wait for the hook. A session holds a slot of the table
 * while it waits and shutdown waits for the session, so it is short; a hook on the same
 * host or network answers in milliseconds. One attempt: the encoder reconnects by itself. */
#define PUBLISH_HOOK_NEW_PUBLISHER_TIMEOUT_MS 2000

/* Refusal log lines for the whole process, since a refused encoder may reconnect in a
 * loop: the same bound as the leg join/leave lines. */
#define PUBLISH_HOOK_LOG_MAX_PER_WINDOW 12
#define PUBLISH_HOOK_LOG_WINDOW_MS 30000

/* The operator's HTTP endpoint that says whether a publisher may use a streamid (ADR
 * 0020). Resolved once at startup and only read afterwards, so sessions share it. */
typedef struct publish_hook {
    int enabled;
    struct sockaddr_storage addr;
    socklen_t addrlen;
    char host[256];
    int port;
    char path[1025]; /* may hold a token: never logged */
} publish_hook_t;

/* What asking came to. */
typedef enum publish_hook_result {
    PUBLISH_HOOK_OK,           /* 200 */
    PUBLISH_HOOK_FORBIDDEN,    /* 403 */
    PUBLISH_HOOK_OTHER_STATUS, /* any other status */
    PUBLISH_HOOK_NOT_ASKED,    /* no answer to go by: connect, send, timeout, not HTTP */
} publish_hook_result_t;

typedef struct publish_hook_reply {
    publish_hook_result_t result;
    int status;      /* the HTTP status; 0 for PUBLISH_HOOK_NOT_ASKED */
    char cause[128]; /* why, for PUBLISH_HOOK_NOT_ASKED; "" otherwise */
} publish_hook_reply_t;

/* Asks the hook once about a publisher and blocks for at most `timeout_ms`, which covers
 * connect, send and reply together. Only the status decides; the reply's body is not
 * read for meaning. Does not log. Any thread may call it. */
publish_hook_reply_t publish_hook_ask(const publish_hook_t *hook, const char *streamid,
                                      const char *ip, int timeout_ms);

/* Whether a new publisher may go on: 1 when there is no hook (nothing is asked) or it
 * answered 200. Anything else, a hook that could not be asked included, is 0 and logged
 * here, within the limit above. Blocks for at most PUBLISH_HOOK_NEW_PUBLISHER_TIMEOUT_MS. */
int publish_hook_admits(const publish_hook_t *hook, const char *streamid, const char *ip, int port);

/* Logs how many refusal lines a window that has ended left out. The accept loop calls it
 * on every turn, so the count of a burst that then goes quiet is still written. */
void publish_hook_log_tick(void);

#endif
