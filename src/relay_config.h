#ifndef RELAY_CONFIG_H
#define RELAY_CONFIG_H

#include <stddef.h>

#include "srt_settings.h"

/* What the relay runs with, from goryu.json. */
typedef struct relay_config {
    char in_host[256];
    int in_port;
    srt_settings_t in_srt; /* of the listener */
    /* Not 0: serve readers on this port. The out_* fields are then empty. */
    int reader_port;
    char out_host[256];
    int out_port;
    /* Of the downstream connection. Without the key "output_passphrase" it has the
     * listener's passphrase; an explicit "" means the downstream is not encrypted. */
    srt_settings_t out_srt;
    char out_uri_redacted[2048]; /* the downstream as it may be logged: no passphrase */
    int status_port;
    /* The publish hook; hook_host is "" without one. hook_path may hold a token: it is
     * never logged. */
    char hook_host[256];
    int hook_port;
    char hook_path[1025]; /* the URL's path and query, plus the "/" a bare host gets */
    /* Keys that Goryu does not know. They are ignored, but a typo in an optional key changes
     * what the relay does, so the count and the first name (never a value) are kept for the
     * caller to warn about. */
    int unknown_key_count;
    char unknown_key[64];
} relay_config_t;

/* Reads the config file at path. Returns 0, or -1 with a one-line reason in err (when err is
 * not NULL) and *cfg all zero. The reason names the key and never a value, and a URI given as
 * the path is not shown, so it is safe to log. Does not log or touch libsrt. */
int relay_config_load(const char *path, relay_config_t *cfg, char *err, size_t err_sz);

/* The same for the text of the file; the reason does not name a path. */
int relay_config_parse(const char *json, relay_config_t *cfg, char *err, size_t err_sz);

#endif
