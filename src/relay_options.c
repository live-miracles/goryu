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

/* s is all zero. The passphrase was checked with the file, so it fits. */
static void set_side(srt_settings_t *s, int latency_ms, const char *passphrase) {
    s->latency_ms = latency_ms;
    memcpy(s->passphrase, passphrase, strnlen(passphrase, PASSPHRASE_MAX_LEN));
}

int read_relay_options(const char *path, relay_options_t *opts, char *err, size_t err_sz) {
    memset(opts, 0, sizeof *opts);
    /* Not shown: it can hold a passphrase. */
    if (strstr(path, "://")) return fail(err, err_sz, "Expected a config file, but got a URI");

    file_config_t cfg;
    char reason[256];
    if (load_config_file(path, &cfg, reason, sizeof reason) < 0) {
        return fail(err, err_sz, "Bad config file %s: %s", path, reason);
    }
    snprintf(opts->in_host, sizeof opts->in_host, "%s", cfg.input_host);
    opts->in_port = cfg.input_port;
    opts->in_srt.groupconnect = 1;
    set_side(&opts->in_srt, 240, cfg.passphrase);
    opts->reader_port = cfg.reader_port;
    if (!cfg.reader_port) {
        snprintf(opts->out_host, sizeof opts->out_host, "%s", cfg.output_host);
        opts->out_port = cfg.output_port;
        set_side(&opts->out_srt, 200, cfg.output_passphrase);
        snprintf(opts->out_uri_redacted, sizeof opts->out_uri_redacted,
                 "srt://%s:%d?mode=caller&transtype=live&latency=%d%s", opts->out_host,
                 opts->out_port, opts->out_srt.latency_ms,
                 opts->out_srt.passphrase[0] ? "&passphrase=<redacted>&pbkeylen=16" : "");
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
