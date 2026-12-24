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

static int set_int(SRTSOCKET sock, SRT_SOCKOPT opt, const char *name, int value, char *err,
                   size_t err_sz) {
    return set_srt_flag(sock, opt, name, &value, sizeof value, err, err_sz);
}

int apply_srt_opts(SRTSOCKET sock, const srt_settings_t *settings, char *err, size_t err_sz) {
    if (err && err_sz > 0) err[0] = '\0';

    SRT_TRANSTYPE live = SRTT_LIVE;
    if (set_srt_flag(sock, SRTO_TRANSTYPE, "transtype", &live, sizeof live, err, err_sz) != 0)
        return -1;
    if (settings->groupconnect &&
        set_int(sock, SRTO_GROUPCONNECT, "groupconnect", 1, err, err_sz) != 0)
        return -1;
    if (set_int(sock, SRTO_LATENCY, "latency", settings->latency_ms, err, err_sz) != 0) return -1;
    if (!settings->passphrase[0]) return 0;
    if (set_srt_flag(sock, SRTO_PASSPHRASE, "passphrase", settings->passphrase,
                     (int)strlen(settings->passphrase), err, err_sz) != 0)
        return -1;
    return set_int(sock, SRTO_PBKEYLEN, "pbkeylen", 16, err, err_sz);
}
