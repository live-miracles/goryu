/* The SRT URIs of the two-URI command line (src/srt_uri.c): what each option may be, what is
 * refused and with which words, and that no passphrase comes out of a URI by any way. */

#include "../../src/srt_uri.h"
#include "test.h"

typedef struct uri {
    char host[256];
    int port;
    srt_settings_t srt;
} uri_t;

static int read_as(const char *which, const char *text, uri_t *u, char *err) {
    memset(u, 0, sizeof *u);
    err[0] = '\0';
    return read_srt_uri(text, which, u->host, sizeof u->host, &u->port, &u->srt, err, 512);
}

static int read_uri(const char *text, uri_t *u, char *err) {
    return read_as("input", text, u, err);
}

static int is(opt_int_t n, int value) {
    return n.given && n.value == value;
}

/* Refused in the same words on either side; the message names the side. */
static void check_text_refused(const char *text, const char *expected) {
    static const char *const sides[] = {"input", "output"};
    for (size_t i = 0; i < 2; ++i) {
        uri_t u;
        char err[512], want[512];
        snprintf(want, sizeof want, "Bad %s URI: %s", sides[i], expected);
        CHECK(read_as(sides[i], text, &u, err) == -1);
        CHECK_STR(err, want);
    }
}

static void check_uri_refused(const char *query, const char *expected) {
    char text[256];
    snprintf(text, sizeof text, "srt://0.0.0.0:10081?%s", query);
    check_text_refused(text, expected);
}

static void check_uri_accepted(const char *query) {
    uri_t u;
    char err[512], text[256];
    snprintf(text, sizeof text, "srt://0.0.0.0:10081?%s", query);
    CHECK(read_uri(text, &u, err) == 0);
    CHECK_STR(err, "");
}

#define NOT_A_URI "expected srt://host:port, then ?options"

static void test_the_host_and_the_port(void) {
    static const struct {
        const char *text, *host;
        int port;
    } good[] = {
        {"srt://0.0.0.0:10081?mode=listener", "0.0.0.0", 10081},
        {"srt://example.com:1", "example.com", 1},
        {"srt://host:65535", "host", 65535},
        {"srt://my_host-1.example.com:10081", "my_host-1.example.com", 10081},
        {"srt://host:10081?streamid=a:b", "host", 10081}, /* not the last ":" of all */
        {"srt://:10081", "", 10081},
        {"srt://*:10081", "*", 10081},
    };
    for (size_t i = 0; i < sizeof good / sizeof good[0]; ++i) {
        uri_t u;
        char err[512];
        CHECK(read_uri(good[i].text, &u, err) == 0);
        CHECK_STR(u.host, good[i].host);
        CHECK(u.port == good[i].port);
    }
    static const char *const bad[] = {
        "srt://host",
        "srt://host:",
        "srt://host:0",
        "srt://host:65536",
        "srt://host:-5",
        "srt://host:+5",
        "srt://host:10081abc",
        "srt://host:1.5",
        "srt://host:notaport",
        "srt://host:99999999999999999999",
        "srt://host?latency=1:1",
        "verylongscheme://host:1",
        "not a uri",
        "",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i)
        check_text_refused(bad[i], NOT_A_URI);
}

/* A host that does not fit is refused, not cut to another host. */
static void test_a_host_that_does_not_fit_is_refused(void) {
    char host[8], err[512];
    int port;
    srt_settings_t s = {0};
    CHECK(read_srt_uri("srt://0123456:1", "input", host, sizeof host, &port, &s, err, sizeof err) ==
          0);
    CHECK_STR(host, "0123456");
    CHECK(read_srt_uri("srt://01234567:1", "input", host, sizeof host, &port, &s, err,
                       sizeof err) == -1);
    CHECK_STR(err, "Bad input URI: " NOT_A_URI);
    /* the reason is optional */
    CHECK(read_srt_uri("", "input", host, sizeof host, &port, &s, NULL, 0) == -1);
}

static void test_the_scheme_must_be_srt(void) {
    static const char *const bad[] = {"udp://0.0.0.0:1", "http://0.0.0.0:1", "SRT://0.0.0.0:1",
                                      "://0.0.0.0:1"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        uri_t u;
        char err[512];
        CHECK(read_as("input", bad[i], &u, err) == -1);
        CHECK_STR(err, "Input URI must use srt://");
        CHECK(read_as("output", bad[i], &u, err) == -1);
        CHECK_STR(err, "Output URI must use srt://");
    }
}

static void test_every_option_is_read(void) {
    uri_t u;
    char err[512];
    CHECK(read_uri("srt://h:1?groupconnect=0&latency=0&pbkeylen=0&passphrase=", &u, err) == 0);
    /* 0 and "" are given */
    CHECK(is(u.srt.groupconnect, 0) && is(u.srt.latency_ms, 0) && is(u.srt.pbkeylen, 0));
    CHECK(u.srt.passphrase_given);
    CHECK_STR(u.srt.passphrase, "");
    CHECK(u.srt.transtype == TRANSTYPE_NOT_GIVEN && !u.srt.rcvlatency_ms.given);

    CHECK(read_uri("srt://h:1?transtype=file&latency=%3240&rcvlatency=65535&groupconnect=1"
                   "&pbkeylen=24&passphrase=p%40ss+w%26rd=12&streamid=a%2Fb",
                   &u, err) == 0);
    CHECK(u.srt.transtype == TRANSTYPE_FILE && is(u.srt.groupconnect, 1));
    CHECK(is(u.srt.latency_ms, 240)); /* decoded */
    CHECK(is(u.srt.rcvlatency_ms, 65535) && is(u.srt.pbkeylen, 24));
    CHECK_STR(u.srt.passphrase, "p@ss+w&rd=12");
    CHECK_STR(u.srt.default_streamid, "a/b");

    CHECK(read_uri("srt://h:1?transtype=live", &u, err) == 0);
    CHECK(u.srt.transtype == TRANSTYPE_LIVE);
    CHECK(!u.srt.groupconnect.given && !u.srt.latency_ms.given && !u.srt.pbkeylen.given);
    CHECK(!u.srt.passphrase_given);
    CHECK_STR(u.srt.default_streamid, "");
}

static void test_a_value_is_decoded(void) {
    static const struct {
        const char *text, *decoded;
    } cases[] = {
        {"abc", "abc"},
        {"", ""},
        {"a%2Fb", "a/b"},
        {"a%2fb%20c", "a/b c"},
        {"a%2526b", "a%26b"}, /* once */
        {"a=b", "a=b"},
        {"passphrase=x", "passphrase=x"},
        /* a malformed escape is kept as typed */
        {"a%ZZb", "a%ZZb"},
        {"ab%", "ab%"},
        {"ab%4", "ab%4"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        uri_t u;
        char err[512], text[128];
        snprintf(text, sizeof text, "srt://h:1?streamid=%s&latency=1", cases[i].text);
        CHECK(read_uri(text, &u, err) == 0);
        CHECK_STR(u.srt.default_streamid, cases[i].decoded);
        snprintf(text, sizeof text, "srt://h:1?latency=1&streamid=%s", cases[i].text);
        CHECK(read_uri(text, &u, err) == 0);
        CHECK_STR(u.srt.default_streamid, cases[i].decoded);
    }
}

/* A passphrase libsrt would refuse used to leave the relay running unencrypted. */
static void test_a_passphrase_of_the_wrong_length_is_refused_and_not_shown(void) {
    check_uri_refused("passphrase=short",
                      "\"passphrase\" must be 10 to 79 characters (got 5); use \"\" to disable "
                      "encryption");
    check_uri_accepted("passphrase=abcdefghij");
}

/* The host is logged when it does not resolve, and what was typed wrong around it can be a
 * passphrase. */
static void test_a_host_that_cannot_be_one_is_refused_and_not_shown(void) {
    static const char *const refused[] = {
        "srt://127.0.0.1:10080&passphrase=placeholder:5000",
        "srt://127.0.0.1:10080/passphrase=placeholder:5000",
        "srt://127.0.0.1;passphrase=placeholder:5000",
        "srt://user:placeholder@127.0.0.1:10080",
        "srt://placeholder@127.0.0.1:10080",
        "srt://127.0.0.1/passphrase=placeholder",
        "srt://0.0.0.0:0?passphrase=placeholder&TAILTAIL",
        "srt://0.0.0.0:99999999999?passphrase=placeholder",
        "srt://[::1]:10080", /* IPv6 never resolved here */
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; ++i)
        check_text_refused(refused[i], NOT_A_URI);
}

/* The first of two counted, so an empty passphrase in front of the real one turned encryption
 * off, and nothing checked the second. */
static void test_a_repeated_option_is_refused(void) {
    check_uri_refused("passphrase=&passphrase=placeholder-0123", "\"passphrase\" is given twice");
    check_uri_refused("latency=200&mode=caller&latency=abc", "\"latency\" is given twice");
    check_uri_refused("streamid=a&streamid=a", "\"streamid\" is given twice");
    check_uri_accepted("latency=200&rcvlatency=200");
}

/* mode was the one option whose value nobody looked at, so with a ";" for the "&" after it the
 * relay ran without the passphrase, and logged it. */
static void test_a_mode_that_is_not_one_is_refused(void) {
    static const char expected[] = "\"mode\" must be caller or listener";
    check_uri_refused("mode=caller;passphrase=placeholder-0123", expected);
    check_uri_refused("mode=rendezvous", expected);
    check_uri_refused("mode=", expected);
    check_uri_accepted("mode=caller");
    check_uri_accepted("mode=listener");
}

/* A ";" typed for the "&" made the passphrase a part of the streamid: no encryption, and the
 * passphrase in the log. */
static void test_a_passphrase_after_a_semicolon_is_refused_and_not_shown(void) {
    static const char expected[] =
        "options are separated by \"&\", but \"passphrase\" follows a \";\" (write a \";\" in a "
        "value as %3B)";
    check_uri_refused("streamid=a;passphrase=placeholder-0123", expected);
    check_uri_refused("streamid=;passphrase=", expected);
    check_uri_refused("streamid=a;latency=200;passphrase=placeholder-0123&latency=200", expected);
    check_uri_refused("passphrase=placeholder-0123&streamid=a;passphrase=b", expected);
    check_uri_refused("passphrase=placeholder-0123;passphrase=b", expected);
    /* a ";" is legal in a value */
    check_uri_accepted("streamid=a;b;c=d");
    check_uri_accepted("streamid=a;b&passphrase=placeholder;0123");
    check_uri_accepted("streamid=a;passphrases=b");
    check_uri_accepted("streamid=a%3Bpassphrase=b");
}

/* It ends the value where it is decoded: a passphrase that starts with one was empty, which
 * means no encryption. */
static void test_an_option_with_a_nul_byte_is_refused(void) {
    static const char *const refused[] = {"passphrase=%00placeholder-0123",
                                          "passphrase=placeholder-0123%00456", "streamid=a%00b"};
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; ++i)
        check_uri_refused(refused[i], "an option must not contain %00");
    check_uri_accepted("passphrase=placeholder%2500"); /* a "%" and two zeros */
}

static void test_an_option_with_a_bad_value_is_refused(void) {
    static const char *const bad_ms[] = {
        "abc", "240ms", "", "-1", "+240", "%20240", "2.5", "65536", "99999999999999999999"};
    for (size_t i = 0; i < sizeof bad_ms / sizeof bad_ms[0]; ++i) {
        char query[64];
        snprintf(query, sizeof query, "mode=caller&latency=%s", bad_ms[i]);
        check_uri_refused(query, "\"latency\" must be a whole number of milliseconds, 0 to 65535");
        snprintf(query, sizeof query, "rcvlatency=%s&transtype=live", bad_ms[i]);
        check_uri_refused(query,
                          "\"rcvlatency\" must be a whole number of milliseconds, 0 to 65535");
    }
    check_uri_refused("groupconnect=yes", "\"groupconnect\" must be 0 or 1");
    check_uri_refused("groupconnect=2", "\"groupconnect\" must be 0 or 1");
    check_uri_refused("pbkeylen=abc", "\"pbkeylen\" must be 0, 16, 24 or 32");
    check_uri_refused("pbkeylen=128", "\"pbkeylen\" must be 0, 16, 24 or 32");
    check_uri_refused("transtype=Live", "\"transtype\" must be live or file");
    check_uri_refused("transtype=", "\"transtype\" must be live or file");

    check_uri_accepted("latency=0&rcvlatency=65535&groupconnect=0&pbkeylen=0&transtype=file");
    check_uri_accepted("groupconnect=1&pbkeylen=16&transtype=live");
    check_uri_accepted("pbkeylen=24");
    check_uri_accepted("pbkeylen=32");
    check_uri_accepted("latency=%3240"); /* decoded first, as it is when applied */
}

/* A value was cut to 511 bytes before it was checked. */
static void test_a_long_value_is_checked_whole(void) {
    uri_t u;
    char err[512], text[1024];
    snprintf(text, sizeof text, "srt://127.0.0.1:10080?latency=%0600d", 240);
    CHECK(read_uri(text, &u, err) == 0);
    CHECK(is(u.srt.latency_ms, 240));
    snprintf(text, sizeof text, "srt://127.0.0.1:10080?latency=%0600dms", 240);
    CHECK(read_uri(text, &u, err) == -1);
}

/* A "&" that a passphrase should have had as %26 cuts it short, and what follows looks like an
 * option name: so an unknown name is refused, and is not shown. */
static void test_an_option_goryu_does_not_know_is_refused(void) {
    static const char expected[] =
        "every option must be name=value, with a name from: mode, transtype, groupconnect, "
        "latency, rcvlatency, passphrase, pbkeylen, streamid (write a \"&\" in a value as %26)";
    check_uri_refused("latencey=200", expected);
    check_uri_refused("mode=caller&Latency=200", expected);
    check_uri_refused("latency", expected);
    check_uri_refused("=200", expected);
    check_uri_refused("passphrase=abcdefghij&klmnop", expected);
    check_uri_refused("passphrase=abc&defghij=k", expected); /* said before the length */

    check_uri_accepted("");
    check_uri_accepted("&latency=200&&mode=caller&");
    check_uri_accepted("passphrase=abcdefghij%26klmnop&streamid=#!::r=camera1/main,m=publish");
}

/* A query that was cut to fit could lose its passphrase, or the end of it, and the relay
 * would run without encryption or with another key. */
static void test_too_long_a_query_is_refused(void) {
    uri_t u;
    char err[512], name[1100], text[1200];
    for (int len = 1; len < (int)sizeof name; ++len) {
        memset(name, 'x', (size_t)len);
        name[len] = '\0';
        int query_len = snprintf(text, sizeof text, "srt://h:1?streamid=%s&passphrase=%s", name,
                                 "placeholder-0123456789") -
                        (int)strlen("srt://h:1?");
        if (query_len > 1023) {
            check_text_refused(text, "its options are longer than 1023 bytes");
            continue;
        }
        CHECK(read_uri(text, &u, err) == 0);
        CHECK_STR(u.srt.passphrase, "placeholder-0123456789");
        CHECK_STR(u.srt.default_streamid, name);
    }
}

static void test_redact_srt_uri(void) {
    char out[256];
    redact_srt_uri("srt://h:1?mode=caller&passphrase=secretvalue12&pbkeylen=16", out, sizeof out);
    CHECK_STR(out, "srt://h:1?mode=caller&passphrase=<redacted>&pbkeylen=16");
    redact_srt_uri("srt://h:1?passphrase=secretvalue12", out, sizeof out);
    CHECK_STR(out, "srt://h:1?passphrase=<redacted>");
    redact_srt_uri("srt://h:1?a=1&passphrase=p%40ss%26w", out, sizeof out);
    CHECK_STR(out, "srt://h:1?a=1&passphrase=<redacted>");
    redact_srt_uri("srt://h:1?mode=caller", out, sizeof out);
    CHECK_STR(out, "srt://h:1?mode=caller");
    redact_srt_uri("", out, sizeof out);
    CHECK_STR(out, "");
    /* only a parameter with exactly this name is redacted */
    redact_srt_uri("srt://h:1?xpassphrase=1&passphrasex=2", out, sizeof out);
    CHECK_STR(out, "srt://h:1?xpassphrase=1&passphrasex=2");
    /* an empty value is masked too (it is still a passphrase parameter) */
    redact_srt_uri("srt://h:1?passphrase=&a=1", out, sizeof out);
    CHECK_STR(out, "srt://h:1?passphrase=<redacted>&a=1");
    /* two of them */
    redact_srt_uri("srt://h:1?passphrase=aaaaaaaaaa&passphrase=bbbbbbbbbb", out, sizeof out);
    CHECK_STR(out, "srt://h:1?passphrase=<redacted>&passphrase=<redacted>");
    /* a small buffer truncates and terminates, and the secret still cannot leak */
    char small[24];
    redact_srt_uri("srt://h:1?passphrase=secretvalue12", small, sizeof small);
    CHECK(strlen(small) < sizeof small);
    CHECK(strstr(small, "secret") == NULL);
    char one[1] = {'x'};
    redact_srt_uri("srt://h:1", one, sizeof one);
    CHECK(one[0] == '\0');
    redact_srt_uri("srt://h:1", NULL, 0); /* must not crash */
}

static void scrub(const char *uri, const char *expected) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s", uri);
    scrub_uri_passphrase(buf);
    CHECK_STR(buf, expected);
}

/* The command line keeps its length, so the value is overwritten, not removed. */
static void test_scrubbing_the_passphrase_from_a_command_line_uri(void) {
    scrub("srt://0.0.0.0:10081?mode=listener&passphrase=secret-value-1&pbkeylen=16",
          "srt://0.0.0.0:10081?mode=listener&passphrase=**************&pbkeylen=16");
    scrub("srt://h:1?passphrase=secret-value-1", "srt://h:1?passphrase=**************");
    scrub("srt://h:1?passphrase=a%26b&passphrase=c", "srt://h:1?passphrase=*****&passphrase=*");
    scrub("srt://h:1?passphrase=", "srt://h:1?passphrase=");
    scrub("srt://h:1?mode=caller&latency=120", "srt://h:1?mode=caller&latency=120");
    /* only a parameter named passphrase */
    scrub("srt://h:1?xpassphrase=abc&streamid=passphrase=abc",
          "srt://h:1?xpassphrase=abc&streamid=passphrase=abc");
}

int main(void) {
    test_the_host_and_the_port();
    test_a_host_that_does_not_fit_is_refused();
    test_the_scheme_must_be_srt();
    test_every_option_is_read();
    test_a_value_is_decoded();
    test_a_passphrase_of_the_wrong_length_is_refused_and_not_shown();
    test_a_host_that_cannot_be_one_is_refused_and_not_shown();
    test_a_repeated_option_is_refused();
    test_a_mode_that_is_not_one_is_refused();
    test_a_passphrase_after_a_semicolon_is_refused_and_not_shown();
    test_an_option_with_a_nul_byte_is_refused();
    test_an_option_with_a_bad_value_is_refused();
    test_a_long_value_is_checked_whole();
    test_an_option_goryu_does_not_know_is_refused();
    test_too_long_a_query_is_refused();
    test_redact_srt_uri();
    test_scrubbing_the_passphrase_from_a_command_line_uri();
    TEST_SUMMARY("srt_uri");
}
