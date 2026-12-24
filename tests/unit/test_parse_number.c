/* Reading a number from text (src/parse_number.c). */

#include "../../src/parse_number.h"
#include "test.h"

#include <limits.h>

static void test_parse_number(void) {
    CHECK(parse_number("0", 1, 65535) == 0);
    CHECK(parse_number("65535", 5, 65535) == 65535);
    CHECK(parse_number("65536", 5, 65535) == -1);
    CHECK(parse_number("2147483647", 10, INT_MAX) == INT_MAX);
    CHECK(parse_number("2147483648", 10, INT_MAX) == -1);
    CHECK(parse_number("99999999999999999999999999", 26, INT_MAX) == -1); /* no overflow */
    CHECK(parse_number("0080", 4, 65535) == 80);
    CHECK(parse_number("80/path", 2, 65535) == 80); /* only len bytes are read */
    static const char *const bad[] = {"", "abc", "10x", "x10", "-1", "+1", " 1", "1 ", "1.5"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        CHECK(parse_number(bad[i], strlen(bad[i]), 65535) == -1);
    }
}

int main(void) {
    test_parse_number();
    TEST_SUMMARY("parse_number");
}
