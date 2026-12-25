#include "relay_config.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* What the file says. A key whose value is used as it stands is written into cfg; the
 * others are checked first. */
typedef struct file_values {
    relay_config_t cfg;
    char passphrase[256];
    char output_passphrase[256];
    char publish_hook[1024];
} file_values_t;

/* fmt must contain exactly one %s. */
static void set_err(char *err, size_t err_sz, const char *fmt, const char *arg) {
    if (!err || err_sz == 0) return;
    snprintf(err, err_sz, fmt, arg);
}

/* The number that the first len bytes of text are, or -1 unless they are all digits, at
 * least one, and the number is at most max. */
static int parse_number(const char *text, size_t len, int max) {
    if (len == 0) return -1;
    long long v = 0;
    for (size_t i = 0; i < len; ++i) {
        if (text[i] < '0' || text[i] > '9') return -1;
        v = v * 10 + (text[i] - '0');
        if (v > max) return -1;
    }
    return (int)v;
}

/* Splits http://host[:port][/path][?query]. The port defaults to 80 and `path` gets the
 * request target, query included ("/" when there is none). Returns -1 for anything else:
 * another scheme, userinfo, an IPv6 literal (the relay resolves IPv4 only), a fragment, a
 * space or a byte that is not printable ASCII (it goes into a request line as it is), or a
 * part that does not fit. */
static int parse_http_url(const char *url, char *host, size_t host_sz, int *port, char *path,
                          size_t path_sz) {
    static const char scheme[] = "http://";
    for (const char *c = url; *c; ++c) {
        if (*c <= 0x20 || *c >= 0x7f || *c == '#') return -1;
    }
    if (strncmp(url, scheme, sizeof scheme - 1) != 0) return -1;

    const char *h = url + sizeof scheme - 1;
    size_t hlen = strspn(h, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_");
    if (hlen == 0 || hlen >= host_sz) return -1;
    memcpy(host, h, hlen);
    host[hlen] = '\0';

    const char *p = h + hlen;
    *port = 80;
    if (*p == ':') {
        size_t digits = strspn(p + 1, "0123456789");
        *port = parse_number(p + 1, digits, 65535);
        if (*port < 1) return -1;
        p += 1 + digits;
    }
    if (*p && *p != '/' && *p != '?') return -1; /* userinfo, "[::1]", "80x" */

    int n = snprintf(path, path_sz, "%s%s", *p == '/' ? "" : "/", p);
    return n > 0 && (size_t)n < path_sz ? 0 : -1;
}

/* Returns 0 for an empty passphrase or one that libsrt accepts. Otherwise -1, with a message
 * that names the key and states the length, never the passphrase. */
static int check_passphrase(const char *key, const char *passphrase, char *err, size_t err_sz) {
    size_t len = strlen(passphrase);
    if (len == 0) return 0;
    if (len >= PASSPHRASE_MIN_LEN && len <= PASSPHRASE_MAX_LEN) return 0;
    if (err && err_sz > 0) {
        snprintf(err, err_sz,
                 "\"%s\" must be %d to %d characters (got %zu); use \"\" to disable encryption",
                 key, PASSPHRASE_MIN_LEN, PASSPHRASE_MAX_LEN, len);
    }
    return -1;
}

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')
        ++p;
    return p;
}

/* goryu.json is a flat object of the keys in docs/2-usage/1-configuration.md, with
 * string and integer values. It is read in one pass by the scanner below, not by a
 * JSON library (the build depends on nothing but libsrt and OpenSSL). Anything outside
 * that shape (a duplicate key, a nested value, a missing comma, text after the
 * object) is refused with the byte where it went wrong, so it cannot be mistaken
 * for a setting. */

typedef enum { STR_OK, STR_UNUSABLE, STR_SYNTAX } str_result_t;

/* Scans the string whose opening quote *pp points at and moves *pp past the
 * closing quote. Copies it into out (NULL with out_sz 0 to skip it), always
 * NUL-terminated, decoding only the escapes \" \\ and \/. Returns STR_UNUSABLE for
 * a well-formed string that cannot be a value: any other escape is refused rather
 * than silently turned into a different string (a passphrase containing \n would
 * otherwise be read as the letter n), and so is one that does not fit. Returns
 * STR_SYNTAX, leaving *pp alone, when the string never ends. */
static str_result_t scan_string(const char **pp, char *out, size_t out_sz) {
    const char *p = *pp + 1;
    size_t len = 0;
    int usable = 1;

    while (*p && *p != '"') {
        if (*p == '\\') {
            ++p;
            if (!*p) break;
            if (*p != '"' && *p != '\\' && *p != '/') usable = 0;
        }
        if (len + 1 < out_sz)
            out[len] = *p;
        else
            usable = 0;
        ++len;
        ++p;
    }
    if (*p != '"') return STR_SYNTAX;
    if (out_sz > 0) out[len < out_sz ? len : out_sz - 1] = '\0';
    *pp = p + 1;
    return usable ? STR_OK : STR_UNUSABLE;
}

/* The end of a number or literal (true, false, null): the next delimiter. */
static const char *scan_token(const char *p) {
    while (*p && *p != ',' && *p != '}' && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t')
        ++p;
    return p;
}

/* The shape of a value the relay ignores: a JSON number or true, false or null. */
static int is_number_or_literal(const char *tok, const char *end) {
    size_t n = (size_t)(end - tok);
    if ((n == 4 && memcmp(tok, "true", 4) == 0) || (n == 4 && memcmp(tok, "null", 4) == 0) ||
        (n == 5 && memcmp(tok, "false", 5) == 0))
        return 1;
    if (!(*tok == '-' || (*tok >= '0' && *tok <= '9'))) return 0;
    for (const char *c = tok; c < end; ++c) {
        if (!((*c >= '0' && *c <= '9') || *c == '-' || *c == '+' || *c == '.' || *c == 'e' ||
              *c == 'E'))
            return 0;
    }
    return 1;
}

/* An integer value: digits only (optional sign), no fraction or exponent, and it
 * must fit an int, so 4294977377 is refused instead of wrapping to 10081. */
static int parse_int_token(const char *tok, const char *end, int *out) {
    char *num_end = NULL;
    errno = 0;
    long v = strtol(tok, &num_end, 10);
    if (num_end != end || errno == ERANGE || v < INT_MIN || v > INT_MAX) return 0;
    *out = (int)v;
    return 1;
}

typedef enum { REQUIRED, FORWARDING, OPTIONAL } key_need_t;

typedef struct known_key {
    key_need_t need; /* FORWARDING: required unless the relay serves (reader_port) */
    const char *name;
    int is_int;
    size_t offset; /* of the field in file_values_t */
    size_t size;   /* of a string field */
} known_key_t;

#define STRING_KEY(name, field)                                                                    \
    name, 0, offsetof(file_values_t, field), sizeof(((file_values_t *)0)->field)
#define INT_KEY(name, field) name, 1, offsetof(file_values_t, field), 0

/* In the order they are checked, so the first problem reported is the first key's. */
enum { OUTPUT_HOST_KEY = 2, OUTPUT_PORT_KEY = 3, OUTPUT_PASSPHRASE_KEY = 6, READER_PORT_KEY = 8 };
static const known_key_t KNOWN_KEYS[] = {
    {REQUIRED, STRING_KEY("input_host", cfg.in_host)},
    {REQUIRED, INT_KEY("input_port", cfg.in_port)},
    [OUTPUT_HOST_KEY] = {FORWARDING, STRING_KEY("output_host", cfg.out_host)},
    [OUTPUT_PORT_KEY] = {FORWARDING, INT_KEY("output_port", cfg.out_port)},
    {REQUIRED, INT_KEY("status_port", cfg.status_port)},
    {REQUIRED, STRING_KEY("passphrase", passphrase)},
    [OUTPUT_PASSPHRASE_KEY] = {OPTIONAL, STRING_KEY("output_passphrase", output_passphrase)},
    {OPTIONAL, STRING_KEY("publish_hook", publish_hook)},
    [READER_PORT_KEY] = {OPTIONAL, INT_KEY("reader_port", cfg.reader_port)},
};
#define KNOWN_KEY_COUNT (sizeof KNOWN_KEYS / sizeof KNOWN_KEYS[0])

static int syntax_error(char *err, size_t err_sz, const char *json, const char *at,
                        const char *what) {
    if (err && err_sz > 0) {
        snprintf(err, err_sz, "not a flat JSON object: %s at byte %zu", what, (size_t)(at - json));
    }
    return -1;
}

/* Keeps the first unknown key's name for the warning, cut to fit and with anything
 * that is not printable ASCII replaced, because it is written to the log. */
static void note_unknown_key(relay_config_t *cfg, const char *name) {
    if (cfg->unknown_key_count++ > 0) return;
    size_t n = 0;
    for (; name[n] && n + 1 < sizeof cfg->unknown_key; ++n) {
        unsigned char c = (unsigned char)name[n];
        cfg->unknown_key[n] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
    }
    cfg->unknown_key[n] = '\0';
}

/* Reads the object into v. seen[i] and usable[i] say, for each known key, that it
 * appeared and that its value has the right type and fits. A value of the wrong
 * type is not a syntax error: read_config reports it by key name. */
static int scan_config(const char *json, file_values_t *v, int *seen, int *usable, char *err,
                       size_t err_sz) {
    /* A UTF-8 byte order mark, which some Windows editors put at the start of a file,
     * is not part of the object. */
    const char *p = skip_ws(strncmp(json, "\xEF\xBB\xBF", 3) == 0 ? json + 3 : json);
    if (*p != '{') return syntax_error(err, err_sz, json, p, "expected '{'");
    p = skip_ws(p + 1);

    int first = 1;
    for (;;) {
        if (first && *p == '}') {
            ++p;
            break;
        }
        if (*p != '"') return syntax_error(err, err_sz, json, p, "expected a key");
        const char *at = p;
        char name[64];
        str_result_t key_result = scan_string(&p, name, sizeof name);
        if (key_result == STR_SYNTAX)
            return syntax_error(err, err_sz, json, at, "unterminated key");

        int idx = -1;
        for (size_t i = 0; key_result == STR_OK && i < KNOWN_KEY_COUNT; ++i) {
            if (strcmp(name, KNOWN_KEYS[i].name) == 0) idx = (int)i;
        }
        p = skip_ws(p);
        if (*p != ':') return syntax_error(err, err_sz, json, p, "expected ':'");
        p = skip_ws(p + 1);

        if (idx < 0) {
            note_unknown_key(&v->cfg, name);
        } else if (seen[idx]) {
            set_err(err, err_sz, "duplicate \"%s\"", KNOWN_KEYS[idx].name);
            return -1;
        } else {
            seen[idx] = 1;
        }
        char *field = idx >= 0 ? (char *)v + KNOWN_KEYS[idx].offset : NULL;
        int want_string = idx >= 0 && !KNOWN_KEYS[idx].is_int;

        if (*p == '{' || *p == '[') return syntax_error(err, err_sz, json, p, "nested value");
        if (*p == '"') {
            at = p;
            str_result_t value_result =
                scan_string(&p, want_string ? field : NULL, want_string ? KNOWN_KEYS[idx].size : 0);
            if (value_result == STR_SYNTAX)
                return syntax_error(err, err_sz, json, at, "unterminated string");
            if (want_string) usable[idx] = value_result == STR_OK;
        } else {
            const char *end = scan_token(p);
            if (end == p) return syntax_error(err, err_sz, json, p, "expected a value");
            if (idx >= 0) {
                if (KNOWN_KEYS[idx].is_int) usable[idx] = parse_int_token(p, end, (int *)field);
            } else if (!is_number_or_literal(p, end)) {
                return syntax_error(err, err_sz, json, p, "unexpected value");
            }
            p = end;
        }

        p = skip_ws(p);
        if (*p == ',') {
            p = skip_ws(p + 1);
            first = 0;
            continue;
        }
        if (*p == '}') {
            ++p;
            break;
        }
        return syntax_error(err, err_sz, json, p, "expected ',' or '}'");
    }

    p = skip_ws(p);
    if (*p) return syntax_error(err, err_sz, json, p, "unexpected text after the object");
    return 0;
}

static int port_in_range(int port) {
    return port > 0 && port <= 65535;
}

/* A relay either forwards (the output keys) or serves (reader_port). Asking for both, or
 * for neither, is refused, so a mistake in the config does not pick the mode. */
static int check_mode(const int *seen, char *err, size_t err_sz) {
    static const int output_keys[] = {OUTPUT_HOST_KEY, OUTPUT_PORT_KEY, OUTPUT_PASSPHRASE_KEY};
    if (seen[READER_PORT_KEY]) {
        for (size_t i = 0; i < sizeof output_keys / sizeof output_keys[0]; ++i) {
            if (!seen[output_keys[i]]) continue;
            set_err(err, err_sz,
                    "\"reader_port\" (serve readers) cannot be combined with \"%s\" (forward)",
                    KNOWN_KEYS[output_keys[i]].name);
            return -1;
        }
    } else if (!seen[OUTPUT_HOST_KEY] && !seen[OUTPUT_PORT_KEY]) {
        set_err(err, err_sz,
                "needs \"output_host\" and \"output_port\" to forward, or \"%s\" to serve readers",
                KNOWN_KEYS[READER_PORT_KEY].name);
        return -1;
    }
    return 0;
}

/* s is all zero, and the passphrase was checked, so it fits. */
static void set_side(srt_settings_t *s, int latency_ms, const char *passphrase) {
    s->latency_ms = latency_ms;
    memcpy(s->passphrase, passphrase, strnlen(passphrase, PASSPHRASE_MAX_LEN));
}

static int read_config(const char *json, file_values_t *v, char *err, size_t err_sz) {
    relay_config_t *cfg = &v->cfg;
    int seen[KNOWN_KEY_COUNT] = {0};
    int usable[KNOWN_KEY_COUNT] = {0};
    if (scan_config(json, v, seen, usable, err, err_sz) != 0) return -1;
    if (check_mode(seen, err, err_sz) != 0) return -1;
    int serving = seen[READER_PORT_KEY];

    for (size_t i = 0; i < KNOWN_KEY_COUNT; ++i) {
        /* An optional key that is present but not a usable string is an error, not
         * "absent". */
        key_need_t need = KNOWN_KEYS[i].need;
        if (!seen[i] && (need == OPTIONAL || (need == FORWARDING && serving))) continue;
        int in_range =
            KNOWN_KEYS[i].is_int ? port_in_range(*(int *)((char *)v + KNOWN_KEYS[i].offset)) : 1;
        if (!seen[i] || !usable[i] || !in_range) {
            set_err(err, err_sz, "missing or invalid \"%s\"", KNOWN_KEYS[i].name);
            return -1;
        }
    }

    /* The two listeners are separate sockets, and libsrt would let both bind the port on
     * different addresses, where the readers' would take the local publishers. */
    if (serving && cfg->reader_port == cfg->in_port) {
        set_err(err, err_sz, "\"%s\" must differ from \"input_port\"",
                KNOWN_KEYS[READER_PORT_KEY].name);
        return -1;
    }

    /* Present means the downstream has its own passphrase, "" included. */
    if (!serving && !seen[OUTPUT_PASSPHRASE_KEY]) {
        snprintf(v->output_passphrase, sizeof v->output_passphrase, "%s", v->passphrase);
    }
    if (check_passphrase("passphrase", v->passphrase, err, err_sz) != 0) return -1;
    if (check_passphrase("output_passphrase", v->output_passphrase, err, err_sz) != 0) return -1;

    cfg->in_srt.groupconnect = 1;
    set_side(&cfg->in_srt, 240, v->passphrase);
    if (!serving) {
        set_side(&cfg->out_srt, 200, v->output_passphrase);
        snprintf(cfg->out_uri_redacted, sizeof cfg->out_uri_redacted,
                 "srt://%s:%d?mode=caller&transtype=live&latency=%d%s", cfg->out_host,
                 cfg->out_port, cfg->out_srt.latency_ms,
                 cfg->out_srt.passphrase[0] ? "&passphrase=<redacted>&pbkeylen=16" : "");
    }

    if (v->publish_hook[0] &&
        parse_http_url(v->publish_hook, cfg->hook_host, sizeof cfg->hook_host, &cfg->hook_port,
                       cfg->hook_path, sizeof cfg->hook_path) != 0) {
        set_err(err, err_sz, "\"%s\" must be a plain http://host[:port]/path URL", "publish_hook");
        return -1;
    }
    return 0;
}

int relay_config_parse(const char *json, relay_config_t *cfg, char *err, size_t err_sz) {
    file_values_t v;
    memset(&v, 0, sizeof v);
    memset(cfg, 0, sizeof *cfg); /* no half-read config is left behind */
    if (read_config(json, &v, err, err_sz) != 0) return -1;
    *cfg = v.cfg;
    return 0;
}

/* A config is a few hundred bytes. Refuse anything that is not a regular file
 * (a directory reports a size of LONG_MAX on some filesystems, /dev/zero never
 * ends) and anything over this limit, instead of trusting the size. */
#define MAX_CONFIG_BYTES (64 * 1024)

static int read_file(const char *path, char **buf_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > MAX_CONFIG_BYTES) {
        fclose(f);
        return -1;
    }
    size_t len = (size_t)st.st_size;
    char *buf = calloc(len + 1, 1);
    if (!buf) {
        fclose(f);
        return -1;
    }
    if (fread(buf, 1, len, f) != len) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    buf[len] = '\0';
    *buf_out = buf;
    return 0;
}

int relay_config_load(const char *path, relay_config_t *cfg, char *err, size_t err_sz) {
    memset(cfg, 0, sizeof *cfg);
    /* Not shown: it can hold a passphrase. */
    if (strstr(path, "://")) {
        set_err(err, err_sz, "%s", "Expected a config file, but got a URI");
        return -1;
    }
    char reason[256];
    char *json = NULL;
    int rc = read_file(path, &json);
    if (rc != 0) {
        set_err(reason, sizeof reason, "cannot read %s (not a regular file, or over 64 KiB)", path);
    } else {
        rc = relay_config_parse(json, cfg, reason, sizeof reason);
        free(json);
    }
    if (rc != 0 && err && err_sz > 0) {
        snprintf(err, err_sz, "Bad config file %s: %s", path, reason);
    }
    return rc;
}
