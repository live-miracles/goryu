#include "srt_settings.h"

#include <stdio.h>
#include <string.h>

opt_int_t opt_int(int value) {
    return (opt_int_t){.given = 1, .value = value};
}

int check_passphrase(const char *key, const char *passphrase, char *err, size_t err_sz) {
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

void set_passphrase(srt_settings_t *s, const char *passphrase) {
    s->passphrase_given = 1;
    snprintf(s->passphrase, sizeof s->passphrase, "%s", passphrase);
}
