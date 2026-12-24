#include "srt_opts.h"

#include <stdio.h>
#include <string.h>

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

static int set_given(SRTSOCKET sock, SRT_SOCKOPT opt, const char *name, const opt_int_t *number,
                     char *err, size_t err_sz) {
    if (!number->given) return 0;
    return set_srt_flag(sock, opt, name, &number->value, sizeof number->value, err, err_sz);
}

int apply_srt_opts(SRTSOCKET sock, const srt_settings_t *settings, char *err, size_t err_sz) {
    if (err && err_sz > 0) err[0] = '\0';

    if (settings->transtype != TRANSTYPE_NOT_GIVEN) {
        SRT_TRANSTYPE tt = settings->transtype == TRANSTYPE_LIVE ? SRTT_LIVE : SRTT_FILE;
        if (set_srt_flag(sock, SRTO_TRANSTYPE, "transtype", &tt, sizeof tt, err, err_sz) != 0)
            return -1;
    }
    if (set_given(sock, SRTO_GROUPCONNECT, "groupconnect", &settings->groupconnect, err, err_sz) !=
            0 ||
        set_given(sock, SRTO_LATENCY, "latency", &settings->latency_ms, err, err_sz) != 0 ||
        set_given(sock, SRTO_RCVLATENCY, "rcvlatency", &settings->rcvlatency_ms, err, err_sz) != 0)
        return -1;
    if (settings->passphrase_given &&
        set_srt_flag(sock, SRTO_PASSPHRASE, "passphrase", settings->passphrase,
                     (int)strlen(settings->passphrase), err, err_sz) != 0)
        return -1;
    return set_given(sock, SRTO_PBKEYLEN, "pbkeylen", &settings->pbkeylen, err, err_sz);
}
