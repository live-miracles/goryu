/* The passphrase rules that both forms of the command line share (src/srt_settings.c). */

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

/* It is a plain copy, so nothing of a longer one before it is left. */
static void test_set_passphrase(void) {
    char longest[PASSPHRASE_MAX_LEN + 1];
    memset(longest, 'x', sizeof longest - 1);
    longest[sizeof longest - 1] = '\0';
    srt_settings_t s = {0};
    set_passphrase(&s, longest);
    CHECK(s.passphrase_given);
    CHECK_STR(s.passphrase, longest);
    set_passphrase(&s, "placeholder-0123");
    CHECK_STR(s.passphrase, "placeholder-0123");
    set_passphrase(&s, ""); /* given, and no encryption */
    CHECK(s.passphrase_given);
    CHECK_STR(s.passphrase, "");
}

int main(void) {
    test_check_passphrase();
    test_set_passphrase();
    TEST_SUMMARY("srt_settings");
}
