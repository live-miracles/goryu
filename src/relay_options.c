#include "relay_options.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "relay_config.h"

static int fail(char *err, size_t err_sz, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* Writes the reason, if the caller wants one, and returns -1. */
static int fail(char *err, size_t err_sz, const char *fmt, ...) {
    if (err && err_sz > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, err_sz, fmt, ap);
        va_end(ap);
    }
    return -1;
}

/* Every query piece is name=value with a name Goryu knows. The offending piece is never
 * shown: it may be the rest of a passphrase that holds a bare "&". */
static int uri_names_are_known(const char *query) {
    static const char *const known[] = {"mode",       "transtype",  "groupconnect", "latency",
                                        "rcvlatency", "passphrase", "pbkeylen",     "streamid"};
    for (const char *p = query; *p;) {
        size_t len = strcspn(p, "&");
        size_t name_len = strcspn(p, "=&");
        int ok = len == 0; /* "&&" and a trailing "&" say nothing */
        for (size_t i = 0; !ok && i < sizeof known / sizeof known[0]; ++i) {
            ok = p[name_len] == '=' && strlen(known[i]) == name_len &&
                 memcmp(p, known[i], name_len) == 0;
        }
        if (!ok) return 0;
        p += len;
        if (*p) ++p;
    }
    return 1;
}

static int is_one_of(const char *text, const char *const *allowed) {
    for (; *allowed; ++allowed) {
        if (strcmp(text, *allowed) == 0) return 1;
    }
    return 0;
}

/* The two-URI form takes SRT options straight from the query strings, so they are checked
 * here like the config file's keys, before libsrt sees them. */
static int check_uri_options(const char *query, const char *which, char *err, size_t err_sz) {
    static const char *const on_off[] = {"0", "1", NULL};
    static const char *const key_lengths[] = {"0", "16", "24", "32", NULL};
    static const char *const transtypes[] = {"live", "file", NULL};
    static const char *const latencies[] = {"latency", "rcvlatency"};
    char val[512];
    char reason[256];

    if (!uri_names_are_known(query)) {
        return fail(err, err_sz,
                    "Bad %s URI: every option must be name=value, with a name from: mode, "
                    "transtype, groupconnect, latency, rcvlatency, passphrase, pbkeylen, streamid "
                    "(write a \"&\" in a value as %%26)",
                    which);
    }
    if (strstr(query, "%00")) {
        /* It would end the value there: a passphrase that starts with it is empty, and an empty
         * one means no encryption. */
        return fail(err, err_sz, "Bad %s URI: an option must not contain %%00", which);
    }
    for (size_t i = 0; i < sizeof latencies / sizeof latencies[0]; ++i) {
        /* the SRT handshake carries it in 16 bits */
        if (get_param(query, latencies[i], val, sizeof val) &&
            parse_number(val, strlen(val), 65535) < 0) {
            return fail(err, err_sz,
                        "Bad %s URI: \"%s\" must be a whole number of milliseconds, 0 to 65535",
                        which, latencies[i]);
        }
    }
    if (get_param(query, "groupconnect", val, sizeof val) && !is_one_of(val, on_off)) {
        return fail(err, err_sz, "Bad %s URI: \"groupconnect\" must be 0 or 1", which);
    }
    if (get_param(query, "pbkeylen", val, sizeof val) && !is_one_of(val, key_lengths)) {
        return fail(err, err_sz, "Bad %s URI: \"pbkeylen\" must be 0, 16, 24 or 32", which);
    }
    if (get_param(query, "transtype", val, sizeof val) && !is_one_of(val, transtypes)) {
        return fail(err, err_sz, "Bad %s URI: \"transtype\" must be live or file", which);
    }
    if (get_param(query, "passphrase", val, sizeof val) &&
        check_passphrase("passphrase", val, reason, sizeof reason) != 0) {
        return fail(err, err_sz, "Bad %s URI: %s", which, reason);
    }
    return 0;
}

/* Splits one of the two URIs ("input" or "output") and checks its options. */
static int split_srt_uri(const char *uri, const char *which, char *host, size_t host_sz, int *port,
                         char *query, size_t query_sz, char *err, size_t err_sz) {
    char scheme[8];
    int rc = parse_uri(uri, scheme, sizeof scheme, host, host_sz, port, query, query_sz);
    if (rc == -2) {
        return fail(err, err_sz, "Bad %s URI: its options are longer than %zu bytes", which,
                    query_sz - 1);
    }
    if (rc != 0) {
        /* Not shown, not even redacted: where a passphrase ends in it is a guess. */
        return fail(err, err_sz, "Bad %s URI: expected srt://host:port, then ?options", which);
    }
    if (strcmp(scheme, "srt") != 0) {
        return fail(err, err_sz, "%s URI must use srt://", which[0] == 'i' ? "Input" : "Output");
    }
    return check_uri_options(query, which, err, err_sz);
}

/* The SRT URIs of a config file: the listener's and the downstream's, "" when the relay
 * serves readers. */
static int uris_from_config_file(const char *path, char *in_uri, size_t in_sz, char *out_uri,
                                 size_t out_sz, relay_options_t *opts, char *err, size_t err_sz) {
    file_config_t cfg;
    char reason[256];
    if (load_config_file(path, &cfg, reason, sizeof reason) < 0) {
        return fail(err, err_sz, "Bad config file %s: %s", path, reason);
    }
    opts->reader_port = cfg.reader_port;
    out_uri[0] = '\0';
    if (build_srt_uri(in_uri, in_sz, cfg.input_host, cfg.input_port, cfg.passphrase, 1) != 0 ||
        (!cfg.reader_port && build_srt_uri(out_uri, out_sz, cfg.output_host, cfg.output_port,
                                           cfg.output_passphrase, 0) != 0)) {
        return fail(err, err_sz, "Bad config file %s: failed to build SRT URI", path);
    }
    if (cfg.publish_hook[0] &&
        parse_http_url(cfg.publish_hook, opts->hook_host, sizeof opts->hook_host, &opts->hook_port,
                       opts->hook_path, sizeof opts->hook_path) != 0) {
        return fail(err, err_sz, "Bad config file %s: invalid \"publish_hook\"", path);
    }
    opts->status_port = cfg.status_port;
    opts->unknown_key_count = cfg.unknown_key_count;
    snprintf(opts->unknown_key, sizeof opts->unknown_key, "%s", cfg.unknown_key);
    return 0;
}

/* A port number and nothing else. */
static int parse_port(const char *text, int *port) {
    int v = parse_number(text, strlen(text), 65535);
    if (v < 1) return 0;
    *port = v;
    return 1;
}

int parse_relay_options(int argc, char *argv[], const char *status_port_env, relay_options_t *opts,
                        char *err, size_t err_sz) {
    memset(opts, 0, sizeof *opts);
    opts->status_port = RELAY_DEFAULT_STATUS_PORT;

    char in_uri[2048], out_uri[2048];
    if (argc == 2) {
        if (uris_from_config_file(argv[1], in_uri, sizeof in_uri, out_uri, sizeof out_uri, opts,
                                  err, err_sz) != 0)
            return -1;
    } else if (argc == 3) {
        snprintf(in_uri, sizeof in_uri, "%s", argv[1]);
        snprintf(out_uri, sizeof out_uri, "%s", argv[2]);
    } else {
        return fail(err, err_sz, "expected a config file or an input and an output URI");
    }

    /* A URI can carry a passphrase, so only a redacted copy is ever written down. */
    redact_srt_uri(out_uri, opts->out_uri_redacted, sizeof opts->out_uri_redacted);

    if (split_srt_uri(in_uri, "input", opts->in_host, sizeof opts->in_host, &opts->in_port,
                      opts->in_query, sizeof opts->in_query, err, err_sz) != 0)
        return -1;
    if (!opts->reader_port &&
        split_srt_uri(out_uri, "output", opts->out_host, sizeof opts->out_host, &opts->out_port,
                      opts->out_query, sizeof opts->out_query, err, err_sz) != 0)
        return -1;

    if (status_port_env && status_port_env[0]) {
        if (parse_port(status_port_env, &opts->status_port) == 0) opts->status_port_env_ignored = 1;
    }
    return 0;
}
