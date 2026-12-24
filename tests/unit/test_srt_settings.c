/* The passphrase rules (src/srt_settings.c). */

#include "../../src/srt_settings.h"
#include "test.h"

static void test_check_passphrase(void) {
    char err[128];
    CHECK(check_passphrase("passphrase", "", NULL, 0) == 0);
    CHECK(check_passphrase("passphrase", "123456789", err, sizeof err) == -1);
    CHECK(check_passphrase("passphrase", "1234567890", err, sizeof err) == 0);
    char longest[PASSPHRASE_MAX_LEN + 2] = {0};
    memset(longest, 'x', PASSPHRASE_MAX_LEN);
    CHECK(check_passphrase("passphrase", longest, err, sizeof err) == 0);
    longest[PASSPHRASE_MAX_LEN] = 'x';
    CHECK(check_passphrase("output_passphrase", longest, err, sizeof err) == -1);
    CHECK(strstr(err, "\"output_passphrase\"") && strstr(err, "got 80") && !strstr(err, "xx"));
    /* length is counted in bytes, as libsrt does: 5 x 2-byte characters = 10 */
    CHECK(check_passphrase("passphrase", "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", err,
                           sizeof err) == 0);
    CHECK(check_passphrase("passphrase", "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", err, sizeof err) ==
          -1);
}

int main(void) {
    test_check_passphrase();
    TEST_SUMMARY("srt_settings");
}
