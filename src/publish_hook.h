#ifndef PUBLISH_HOOK_H
#define PUBLISH_HOOK_H

#include <sys/socket.h>

/* How long a new publisher may wait for the hook. A session holds a slot of the table
 * while it waits and shutdown waits for the session, so it is short; a hook on the same
 * host or network answers in milliseconds. One attempt: the encoder reconnects by itself. */
#define PUBLISH_HOOK_NEW_PUBLISHER_TIMEOUT_MS 2000

/* How long a running session may wait for the hook before a downstream reconnect. It does
 * not read its input meanwhile, nor during the connect, which can take 3 s. The two come to
 * 4 s, under the DUPLICATE_TAKEOVER_STALE_MS of 5 s after which a duplicate publisher may
 * take the stream over; with the 2 s above they would reach it. The session also receives
 * between the two (output_service), because libsrt checks its 3 s only once a second and a
 * downstream that answers half a handshake can stretch it to nearly 4 s. */
#define PUBLISH_HOOK_RECONNECT_TIMEOUT_MS 1000

/* Refusal log lines for the whole process, since a refused encoder may reconnect in a
 * loop: the same bound as the leg join/leave lines. The lines about a hook that failed
 * before a reconnect have a window of their own with the same bound. */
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

/* Sets up the hook at host, port and path, or none when host is "", and logs which. The
 * address is looked up here and not for each publisher, because a lookup has no bounded time.
 * Returns 0, or -1 after logging why the host has no address. */
int publish_hook_init(publish_hook_t *hook, const char *host, int port, const char *path);

/* What asking came to. */
typedef enum publish_hook_result {
    PUBLISH_HOOK_OK,           /* 200 */
    PUBLISH_HOOK_FORBIDDEN,    /* 403 */
    PUBLISH_HOOK_OTHER_STATUS, /* any other status */
    PUBLISH_HOOK_NO_ANSWER,    /* no answer to go by: connect, send, timeout, not HTTP */
} publish_hook_result_t;

typedef struct publish_hook_reply {
    publish_hook_result_t result;
    int status;      /* the HTTP status; 0 for PUBLISH_HOOK_NO_ANSWER */
    char cause[128]; /* why, for PUBLISH_HOOK_NO_ANSWER; "" otherwise */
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

/* Whether a running session may reconnect its downstream: 0 only when the hook answered
 * 403. The opposite of the rule above on purpose: a hook that is broken or restarting must
 * not end a live stream, so any other outcome but 200 is logged here, within the limit, and
 * allowed. 1 when there is no hook. Blocks for at most PUBLISH_HOOK_RECONNECT_TIMEOUT_MS. */
int publish_hook_allows_reconnect(const publish_hook_t *hook, const char *streamid, const char *ip,
                                  int port);

#endif
