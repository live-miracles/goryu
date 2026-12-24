#include "srt_opts.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "relay_config.h"

/* Every srt_setsockflag result is checked. A refused option used to be ignored,
 * which is how a passphrase libsrt rejected (it must be 10 to 79 bytes) left the
 * relay running without encryption. */
int set_srt_flag(SRTSOCKET sock, SRT_SOCKOPT opt, const char *name, const void *val, int len,
                 char *err, size_t err_sz) {
    if (srt_setsockflag(sock, opt, val, len) != SRT_ERROR) return 0;
    if (err && err_sz > 0) {
        snprintf(err, err_sz, "libsrt rejected option %s: %s", name, srt_getlasterror_str());
    }
    return -1;
}

/* Sets an option whose value is a number, if the query names it. */
static int set_number_opt(SRTSOCKET sock, const char *query, SRT_SOCKOPT opt, const char *name,
                          char *err, size_t err_sz) {
    char val[512];
    if (!get_param(query, name, val, sizeof val)) return 0;
    int v = parse_number(val, strlen(val), INT_MAX);
    if (v < 0) {
        if (err && err_sz > 0) snprintf(err, err_sz, "option %s is not a number", name);
        return -1;
    }
    return set_srt_flag(sock, opt, name, &v, sizeof v, err, err_sz);
}

int apply_srt_opts(SRTSOCKET sock, const char *query, char *err, size_t err_sz) {
    char val[512];
    if (err && err_sz > 0) err[0] = '\0';

    if (get_param(query, "transtype", val, sizeof val)) {
        SRT_TRANSTYPE tt = strcmp(val, "live") == 0 ? SRTT_LIVE : SRTT_FILE;
        if (set_srt_flag(sock, SRTO_TRANSTYPE, "transtype", &tt, sizeof tt, err, err_sz) != 0)
            return -1;
    }
    if (set_number_opt(sock, query, SRTO_GROUPCONNECT, "groupconnect", err, err_sz) != 0) return -1;
    if (set_number_opt(sock, query, SRTO_LATENCY, "latency", err, err_sz) != 0) return -1;
    if (set_number_opt(sock, query, SRTO_RCVLATENCY, "rcvlatency", err, err_sz) != 0) return -1;
    if (get_param(query, "passphrase", val, sizeof val)) {
        if (set_srt_flag(sock, SRTO_PASSPHRASE, "passphrase", val, (int)strlen(val), err, err_sz) !=
            0) {
            return -1;
        }
    }
    if (set_number_opt(sock, query, SRTO_PBKEYLEN, "pbkeylen", err, err_sz) != 0) return -1;
    return 0;
}
