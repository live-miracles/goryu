#ifndef SRT_SETTINGS_H
#define SRT_SETTINGS_H

#include <stddef.h>

/* libsrt accepts a passphrase of 10 to 79 bytes (SRTO_PASSPHRASE). Anything
 * else makes srt_setsockflag fail, which used to leave the relay running
 * unencrypted, so the config is refused instead. An empty passphrase means
 * "no encryption". */
#define PASSPHRASE_MIN_LEN 10
#define PASSPHRASE_MAX_LEN 79

/* A number that may be absent: an option that was not given is not set on the socket, which
 * is not the same as setting it to 0. */
typedef struct opt_int {
    int given;
    int value;
} opt_int_t;

typedef enum { TRANSTYPE_NOT_GIVEN, TRANSTYPE_LIVE, TRANSTYPE_FILE } transtype_t;

/* The SRT options of one side of the relay, checked by whoever fills it. All zero means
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

opt_int_t opt_int(int value);

/* Returns 0 for an empty passphrase or one of 10 to 79 bytes. Otherwise -1,
 * with a message in err that names the key (for example "passphrase" or
 * "output_passphrase") and states the length, never the passphrase. */
int check_passphrase(const char *key, const char *passphrase, char *err, size_t err_sz);

/* Gives a passphrase that check_passphrase took ("" included). */
void set_passphrase(srt_settings_t *s, const char *passphrase);

#endif
