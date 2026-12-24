#include "srt_uri.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "parse_number.h"

#define URI_QUERY_SIZE 1024 /* with the terminator */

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

/* Splits scheme://host:port?query. Returns 0, -1 for a URI that is not one, or -2 when only
 * the query does not fit: it is never cut, because what is lost could be the passphrase. */
static int parse_uri(const char *uri, char *scheme, size_t scheme_sz, char *host, size_t host_sz,
                     int *port, char *query, size_t query_sz) {
    const char *p = strstr(uri, "://");
    if (!p) return -1;

    size_t slen = (size_t)(p - uri);
    if (slen >= scheme_sz) return -1;
    memcpy(scheme, uri, slen);
    scheme[slen] = '\0';
    p += 3;

    const char *qmark = strchr(p, '?');
    const char *host_end = qmark ? qmark : p + strlen(p);
    const char *colon = NULL;
    for (const char *c = host_end; c > p; --c) {
        if (*(c - 1) == ':') {
            colon = c - 1;
            break;
        }
    }
    if (!colon) return -1;

    size_t hlen = (size_t)(colon - p);
    if (hlen >= host_sz) return -1;
    memcpy(host, p, hlen);
    host[hlen] = '\0';

    *port = parse_number(colon + 1, (size_t)(host_end - colon - 1), 65535);
    if (*port < 1) return -1;

    const char *q = qmark ? qmark + 1 : "";
    size_t qlen = strlen(q);
    if (qlen >= query_sz) return -2;
    memcpy(query, q, qlen + 1);
    return 0;
}

static int is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

/* The decoded value of the first `key` in the query. Returns 0 without one. */
static int get_param(const char *query, const char *key, char *val, size_t val_sz) {
    size_t klen = strlen(key);
    const char *p = query;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            const char *end = strchr(v, '&');
            size_t vlen = end ? (size_t)(end - v) : strlen(v);
            if (vlen >= val_sz) vlen = val_sz - 1;
            memcpy(val, v, vlen);
            val[vlen] = '\0';
            char *src = val;
            char *dst = val;
            while (*src) {
                if (src[0] == '%' && is_hex(src[1]) && is_hex(src[2])) {
                    char hex[3];
                    hex[0] = src[1];
                    hex[1] = src[2];
                    hex[2] = '\0';
                    *dst++ = (char)strtol(hex, NULL, 16);
                    src += 3;
                    continue;
                }
                *dst++ = *src++;
            }
            *dst = '\0';
            return 1;
        }
        p = strchr(p, '&');
        if (p) ++p;
    }
    return 0;
}

/* Every query piece is name=value with a name Goryu knows, given once: of two passphrases
 * the first counted, and an empty one means no encryption. An unknown piece is never shown:
 * it may be the rest of a passphrase that holds a bare "&". */
static int check_uri_names(const char *query, const char *which, char *err, size_t err_sz) {
    static const char *const known[] = {"mode",       "transtype",  "groupconnect", "latency",
                                        "rcvlatency", "passphrase", "pbkeylen",     "streamid"};
    enum { KNOWN_COUNT = sizeof known / sizeof known[0] };
    int seen[KNOWN_COUNT] = {0};
    for (const char *p = query; *p;) {
        size_t len = strcspn(p, "&");
        size_t name_len = strcspn(p, "=&");
        if (len > 0) { /* "&&" and a trailing "&" say nothing */
            int i = 0;
            while (i < KNOWN_COUNT && !(p[name_len] == '=' && strlen(known[i]) == name_len &&
                                        memcmp(p, known[i], name_len) == 0))
                ++i;
            if (i == KNOWN_COUNT) {
                return fail(err, err_sz,
                            "Bad %s URI: every option must be name=value, with a name from: mode, "
                            "transtype, groupconnect, latency, rcvlatency, passphrase, pbkeylen, "
                            "streamid (write a \"&\" in a value as %%26)",
                            which);
            }
            if (seen[i]++)
                return fail(err, err_sz, "Bad %s URI: \"%s\" is given twice", which, known[i]);
        }
        p += len;
        if (*p) ++p;
    }
    return 0;
}

static int is_one_of(const char *text, const char *const *allowed) {
    for (; *allowed; ++allowed) {
        if (strcmp(text, *allowed) == 0) return 1;
    }
    return 0;
}

/* The two-URI form takes SRT options from the query strings, so they are checked here like
 * the config file's keys. */
static int read_uri_options(const char *query, const char *which, srt_settings_t *s, char *err,
                            size_t err_sz) {
    static const char *const on_off[] = {"0", "1", NULL};
    static const char *const key_lengths[] = {"0", "16", "24", "32", NULL};
    static const char *const transtypes[] = {"live", "file", NULL};
    static const char *const modes[] = {"caller", "listener", NULL};
    const struct {
        const char *name;
        opt_int_t *out;
    } latencies[] = {{"latency", &s->latency_ms}, {"rcvlatency", &s->rcvlatency_ms}};
    char val[URI_QUERY_SIZE]; /* no value is longer than the query, so none is cut */
    char reason[256];

    if (check_uri_names(query, which, err, err_sz) != 0) return -1;
    if (strstr(query, "%00")) {
        /* It would end the value there: a passphrase that starts with it is empty, and an empty
         * one means no encryption. */
        return fail(err, err_sz, "Bad %s URI: an option must not contain %%00", which);
    }
    for (size_t i = 0; i < sizeof latencies / sizeof latencies[0]; ++i) {
        if (!get_param(query, latencies[i].name, val, sizeof val)) continue;
        int ms = parse_number(val, strlen(val), 65535); /* the SRT handshake carries 16 bits */
        if (ms < 0) {
            return fail(err, err_sz,
                        "Bad %s URI: \"%s\" must be a whole number of milliseconds, 0 to 65535",
                        which, latencies[i].name);
        }
        *latencies[i].out = opt_int(ms);
    }
    /* It changes nothing: the input always listens and the output always calls. It is checked
     * because a ";" typed for the "&" after it hides the next option, the passphrase included. */
    if (get_param(query, "mode", val, sizeof val) && !is_one_of(val, modes))
        return fail(err, err_sz, "Bad %s URI: \"mode\" must be caller or listener", which);
    if (get_param(query, "groupconnect", val, sizeof val)) {
        if (!is_one_of(val, on_off))
            return fail(err, err_sz, "Bad %s URI: \"groupconnect\" must be 0 or 1", which);
        s->groupconnect = opt_int(val[0] == '1');
    }
    if (get_param(query, "pbkeylen", val, sizeof val)) {
        if (!is_one_of(val, key_lengths))
            return fail(err, err_sz, "Bad %s URI: \"pbkeylen\" must be 0, 16, 24 or 32", which);
        s->pbkeylen = opt_int(parse_number(val, strlen(val), 32));
    }
    if (get_param(query, "transtype", val, sizeof val)) {
        if (!is_one_of(val, transtypes))
            return fail(err, err_sz, "Bad %s URI: \"transtype\" must be live or file", which);
        s->transtype = val[0] == 'l' ? TRANSTYPE_LIVE : TRANSTYPE_FILE;
    }
    if (get_param(query, "passphrase", val, sizeof val)) {
        if (check_passphrase("passphrase", val, reason, sizeof reason) != 0)
            return fail(err, err_sz, "Bad %s URI: %s", which, reason);
        set_passphrase(s, val);
    }
    /* The other options refuse the rest of the query by its value. A streamid takes it, and the
     * relay would run without the passphrase and log it. */
    if (strstr(query, ";passphrase=")) {
        return fail(
            err, err_sz,
            "Bad %s URI: options are separated by \"&\", but \"passphrase\" follows a \";\" "
            "(write a \";\" in a value as %%3B)",
            which);
    }
    get_param(query, "streamid", s->default_streamid, sizeof s->default_streamid);
    return 0;
}

/* A host name or an IPv4 address, or "" or "*" for any. The host is logged when it does not
 * resolve, and anything else in it can be a passphrase in the wrong place
 * ("srt://host:1&passphrase=..."). */
static int is_host(const char *host) {
    return host[strspn(
               host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_*")] == '\0';
}

int read_srt_uri(const char *uri, const char *which, char *host, size_t host_sz, int *port,
                 srt_settings_t *s, char *err, size_t err_sz) {
    char scheme[8], query[URI_QUERY_SIZE];
    int rc = parse_uri(uri, scheme, sizeof scheme, host, host_sz, port, query, sizeof query);
    if (rc == -2) {
        return fail(err, err_sz, "Bad %s URI: its options are longer than %zu bytes", which,
                    sizeof query - 1);
    }
    if (rc != 0 || !is_host(host)) {
        /* Not shown, not even redacted: where a passphrase ends in it is a guess. */
        return fail(err, err_sz, "Bad %s URI: expected srt://host:port, then ?options", which);
    }
    if (strcmp(scheme, "srt") != 0) {
        return fail(err, err_sz, "%s URI must use srt://", which[0] == 'i' ? "Input" : "Output");
    }
    return read_uri_options(query, which, s, err, err_sz);
}

void scrub_uri_passphrase(char *uri) {
    static const char key[] = "passphrase=";
    for (size_t i = 0; uri[i]; ++i) {
        int at_param_start = i > 0 && (uri[i - 1] == '?' || uri[i - 1] == '&');
        if (!at_param_start || strncmp(uri + i, key, sizeof key - 1) != 0) continue;
        i += sizeof key - 1;
        while (uri[i] && uri[i] != '&')
            uri[i++] = '*';
        if (!uri[i]) break;
    }
}

void redact_srt_uri(const char *uri, char *out, size_t out_sz) {
    static const char key[] = "passphrase=";
    static const char mask[] = "<redacted>";
    size_t used = 0;
    if (!out || out_sz == 0) return;

    for (size_t i = 0; uri[i];) {
        int at_param_start = i > 0 && (uri[i - 1] == '?' || uri[i - 1] == '&');
        if (at_param_start && strncmp(uri + i, key, sizeof key - 1) == 0) {
            const char *pieces[2] = {key, mask};
            for (int k = 0; k < 2; ++k) {
                for (const char *c = pieces[k]; *c; ++c) {
                    if (used + 1 < out_sz) out[used++] = *c;
                }
            }
            i += sizeof key - 1;
            while (uri[i] && uri[i] != '&')
                ++i;
            continue;
        }
        if (used + 1 < out_sz) out[used++] = uri[i];
        ++i;
    }
    out[used] = '\0';
}
