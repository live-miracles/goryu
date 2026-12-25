#ifndef SRT_SETTINGS_H
#define SRT_SETTINGS_H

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

#endif
