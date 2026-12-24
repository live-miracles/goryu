#ifndef RELAY_OPTIONS_H
#define RELAY_OPTIONS_H

#include <stddef.h>

#include "srt_settings.h"

/* What the relay runs with, from the config file. */
typedef struct relay_options {
    char in_host[256];
    int in_port;
    srt_settings_t in_srt; /* of the listener */
    /* Not 0: serve readers on this port. The out_* fields are then empty. */
    int reader_port;
    char out_host[256];
    int out_port;
    srt_settings_t out_srt;      /* of the downstream connection */
    char out_uri_redacted[2048]; /* the downstream as it may be logged: no passphrase */
    int status_port;
    /* The publish hook; hook_host is "" without one. hook_path may hold a token: it is
     * never logged. */
    char hook_host[256];
    int hook_port;
    char hook_path[1025];  /* the URL's path and query, plus the "/" a bare host gets */
    int unknown_key_count; /* keys in the config file that Goryu does not know */
    char unknown_key[64];  /* the first of them */
} relay_options_t;

/* Reads the config file at path without logging or touching libsrt.
 *
 * Returns 0, or -1 with a one-line reason in err. The reason never contains a
 * passphrase: it names the key, and a URI given as the path is not shown. */
int read_relay_options(const char *path, relay_options_t *opts, char *err, size_t err_sz);

#endif
