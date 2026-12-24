#include "relay_options.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "parse_number.h"
#include "relay_config.h"
#include "srt_uri.h"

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

static int read_uris(const char *in_uri, const char *out_uri, relay_options_t *opts, char *err,
                     size_t err_sz) {
    /* A URI can carry a passphrase, so only a redacted copy is ever written down. */
    redact_srt_uri(out_uri, opts->out_uri_redacted, sizeof opts->out_uri_redacted);
    if (read_srt_uri(in_uri, "input", opts->in_host, sizeof opts->in_host, &opts->in_port,
                     &opts->in_srt, err, err_sz) != 0)
        return -1;
    return read_srt_uri(out_uri, "output", opts->out_host, sizeof opts->out_host, &opts->out_port,
                        &opts->out_srt, err, err_sz);
}

/* What a config file gives both sides; the passphrase was checked with the file. */
static void config_settings(srt_settings_t *s, int latency_ms, const char *passphrase) {
    s->transtype = TRANSTYPE_LIVE;
    s->latency_ms = opt_int(latency_ms);
    if (!passphrase[0]) return;
    set_passphrase(s, passphrase);
    s->pbkeylen = opt_int(16);
}

static int read_config_file(const char *path, relay_options_t *opts, char *err, size_t err_sz) {
    file_config_t cfg;
    char reason[256];
    /* Not shown: it can hold a passphrase. */
    if (strstr(path, "://"))
        return fail(err, err_sz,
                    "Expected a config file, or an input and an output URI, but got one URI");
    if (load_config_file(path, &cfg, reason, sizeof reason) < 0) {
        return fail(err, err_sz, "Bad config file %s: %s", path, reason);
    }
    snprintf(opts->in_host, sizeof opts->in_host, "%s", cfg.input_host);
    opts->in_port = cfg.input_port;
    config_settings(&opts->in_srt, 240, cfg.passphrase);
    opts->in_srt.groupconnect = opt_int(1);
    opts->reader_port = cfg.reader_port;
    if (!cfg.reader_port) {
        snprintf(opts->out_host, sizeof opts->out_host, "%s", cfg.output_host);
        opts->out_port = cfg.output_port;
        config_settings(&opts->out_srt, 200, cfg.output_passphrase);
        /* Written like the URI that would ask for the same. */
        snprintf(opts->out_uri_redacted, sizeof opts->out_uri_redacted,
                 "srt://%s:%d?mode=caller&transtype=live&latency=%d%s", opts->out_host,
                 opts->out_port, opts->out_srt.latency_ms.value,
                 opts->out_srt.passphrase_given ? "&passphrase=<redacted>&pbkeylen=16" : "");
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

    int rc;
    if (argc == 2)
        rc = read_config_file(argv[1], opts, err, err_sz);
    else if (argc == 3)
        rc = read_uris(argv[1], argv[2], opts, err, err_sz);
    else
        rc = fail(err, err_sz, "expected a config file or an input and an output URI");
    if (rc != 0) return -1;

    if (status_port_env && status_port_env[0]) {
        if (parse_port(status_port_env, &opts->status_port) == 0) opts->status_port_env_ignored = 1;
    }
    return 0;
}
