#ifndef SRT_SETTINGS_H
#define SRT_SETTINGS_H

#include <stddef.h>

/* libsrt accepts a passphrase of 10 to 79 bytes (SRTO_PASSPHRASE). Anything
 * else makes srt_setsockflag fail, which used to leave the relay running
 * unencrypted, so the config is refused instead. An empty passphrase means
 * "no encryption". */
#define PASSPHRASE_MIN_LEN 10
#define PASSPHRASE_MAX_LEN 79

/* The SRT options of one side of the relay that differ between the two, checked by whoever
 * fills it; apply_srt_opts has the ones that are always the same. */
typedef struct srt_settings {
    int groupconnect; /* accept bonded callers */
    int latency_ms;
    char passphrase[PASSPHRASE_MAX_LEN + 1]; /* "" for no encryption */
} srt_settings_t;

/* Returns 0 for an empty passphrase or one of 10 to 79 bytes. Otherwise -1,
 * with a message in err that names the key (for example "passphrase" or
 * "output_passphrase") and states the length, never the passphrase. */
int check_passphrase(const char *key, const char *passphrase, char *err, size_t err_sz);

#endif
