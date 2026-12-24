#ifndef RELAY_CONFIG_H
#define RELAY_CONFIG_H

#include <stddef.h>

/* libsrt accepts a passphrase of 10 to 79 bytes (SRTO_PASSPHRASE). Anything
 * else makes srt_setsockflag fail, which used to leave the relay running
 * unencrypted, so the config is refused instead. An empty passphrase means
 * "no encryption". */
#define PASSPHRASE_MIN_LEN 10
#define PASSPHRASE_MAX_LEN 79

typedef struct file_config {
    char input_host[256];
    int input_port;
    char output_host[256]; /* "" with a reader_port */
    int output_port;
    int status_port;
    char passphrase[256];
    /* The passphrase for the downstream connection. It is the optional key
     * "output_passphrase" in goryu.json; without that key it is a copy of
     * passphrase, so one passphrase covers both sides. An explicit "" means the
     * downstream is not encrypted. */
    char output_passphrase[256];
    int output_passphrase_explicit;
    /* The optional key "publish_hook": an http:// URL that parse_http_url accepts, or ""
     * (also without the key) for no hook. Its path and query may hold a token, so it is
     * never logged. */
    char publish_hook[1024];
    /* The optional key "reader_port": the relay serves its streams to SRT readers on this
     * port instead of forwarding them, and the output keys must be absent. 0 without it. */
    int reader_port;
    /* Keys in the file that Goryu does not know. They are ignored, but a typo in
     * an optional key (an "output_passphrase" that is not spelled so) changes what
     * the relay does, so the count and the first name (never a value) are kept for
     * the caller to warn about. */
    int unknown_key_count;
    char unknown_key[64];
} file_config_t;

/* The number that the first len bytes of text are, or -1 unless they are all digits, at
 * least one, and the number is at most max. For text from outside, instead of atoi, which
 * reads "abc" as 0 and "10x" as 10. */
int parse_number(const char *text, size_t len, int max);

/* Splits scheme://host:port?query. Returns 0, -1 for a URI that is not one, or -2 when only
 * the query does not fit: it is never cut, because what is lost could be the passphrase. */
int parse_uri(const char *uri, char *scheme, size_t scheme_sz, char *host, size_t host_sz,
              int *port, char *query, size_t query_sz);
int get_param(const char *query, const char *key, char *val, size_t val_sz);
int build_srt_uri(char *out, size_t out_sz, const char *host, int port, const char *passphrase,
                  int include_groupconnect);

/* Splits http://host[:port][/path][?query]. The port defaults to 80 and `path` gets the
 * request target, query included ("/" when there is none). Returns -1 for anything else:
 * another scheme, userinfo, an IPv6 literal (the relay resolves IPv4 only), a fragment, a
 * space or a byte that is not printable ASCII (it goes into a request line as it is), or a
 * part that does not fit. */
int parse_http_url(const char *url, char *host, size_t host_sz, int *port, char *path,
                   size_t path_sz);

/* Copies uri to out with the value of any "passphrase" parameter replaced by
 * "<redacted>", so a URI can be logged. Truncates to out_sz like snprintf. */
void redact_srt_uri(const char *uri, char *out, size_t out_sz);

/* Overwrites, in place, every byte of the value of any "passphrase" parameter in uri
 * with '*'. For the command line: the process's arguments are readable by every local
 * user (ps, /proc/<pid>/cmdline), so the two-URI form scrubs its passphrase once it has
 * been read. */
void scrub_uri_passphrase(char *uri);

/* Returns 0 for an empty passphrase or one of 10 to 79 bytes. Otherwise -1,
 * with a message in err that names the key (for example "passphrase" or
 * "output_passphrase") and states the length, never the passphrase. */
int check_passphrase(const char *key, const char *passphrase, char *err, size_t err_sz);

/* Parses the flat JSON object that goryu.json holds: six required keys and the optional
 * output_passphrase and publish_hook, or a reader_port in place of the output keys.
 * Returns 0, or -1 with a one-line reason in err (when err is not NULL). The reason names
 * the offending key, never a value, so it is safe to log. */
int parse_config_json(const char *json, file_config_t *cfg, char *err, size_t err_sz);
int load_config_file(const char *path, file_config_t *cfg, char *err, size_t err_sz);

#endif
