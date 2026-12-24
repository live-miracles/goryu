#ifndef SRT_SETTINGS_H
#define SRT_SETTINGS_H

#include "relay_config.h"

/* A number that may be absent: an option that was not given is not set on the socket, which
 * is not the same as setting it to 0. */
typedef struct opt_int {
    int given;
    int value;
} opt_int_t;

typedef enum { TRANSTYPE_NOT_GIVEN, TRANSTYPE_LIVE, TRANSTYPE_FILE } transtype_t;

/* The SRT options of one side of the relay, checked by parse_relay_options. All zero means
 * that nothing was given. */
typedef struct srt_settings {
    transtype_t transtype;
    opt_int_t groupconnect;
    opt_int_t latency_ms;
    opt_int_t rcvlatency_ms;
    opt_int_t pbkeylen;
    int passphrase_given; /* "" can be given too */
    char passphrase[PASSPHRASE_MAX_LEN + 1];
    /* The downstream's only: for a publisher that sets none. Not a socket option here. */
    char default_streamid[1024];
} srt_settings_t;

#endif
