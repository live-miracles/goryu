#include "srt_settings.h"

#include <stdio.h>
#include <string.h>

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
