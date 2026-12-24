/* Turning the command line into what the relay runs with (src/relay_options.c): the
 * config file form, the two-URI form, the status port override and every way they can
 * be refused. No libsrt and no logging: a problem is a message, so it can be checked. */

#include "../../src/relay_config.h"
#include "../../src/relay_options.h"
#include "test.h"

#include <stdlib.h>
#include <unistd.h>

#define SIX_KEYS                                                                                   \
    "\"input_host\":\"0.0.0.0\",\"input_port\":10081,\"output_host\":\"10.0.1.5\","                \
    "\"output_port\":10080,\"status_port\":9000"

static char g_config_path[64];

/* Writes a goryu.json with the given passphrase fields and returns its path. */
static const char *write_config(const char *passphrase_part, const char *extra) {
    snprintf(g_config_path, sizeof g_config_path, "/tmp/goryu-options-XXXXXX");
    int fd = mkstemp(g_config_path);
    FILE *f = fdopen(fd, "w");
    fprintf(f, "{" SIX_KEYS ",%s%s}\n", passphrase_part, extra);
    fclose(f);
    return g_config_path;
}

static int parse(int argc, char **argv, const char *env, relay_options_t *o, char *err) {
    err[0] = '\0';
    return parse_relay_options(argc, argv, env, o, err, 512);
}

static int parse_file(const char *path, const char *env, relay_options_t *o, char *err) {
    char *argv[] = {"goryu", (char *)path};
    return parse(2, argv, env, o, err);
}

static int parse_uris(const char *in, const char *out, const char *env, relay_options_t *o,
                      char *err) {
    char *argv[] = {"goryu", (char *)in, (char *)out};
    return parse(3, argv, env, o, err);
}

static int is(opt_int_t n, int value) {
    return n.given && n.value == value;
}

static void test_a_config_file_gives_the_listener_and_the_downstream(void) {
    relay_options_t o;
    char err[512];
    const char *path = write_config("\"passphrase\":\"\"", "");
    CHECK(parse_file(path, NULL, &o, err) == 0);
    CHECK_STR(o.in_host, "0.0.0.0");
    CHECK(o.in_port == 10081);
    CHECK_STR(o.out_host, "10.0.1.5");
    CHECK(o.out_port == 10080);
    CHECK(o.status_port == 9000);
    /* the input is a listener that accepts groups, the output a caller */
    CHECK(is(o.in_srt.groupconnect, 1) && !o.out_srt.groupconnect.given);
    CHECK(is(o.in_srt.latency_ms, 240) && is(o.out_srt.latency_ms, 200));
    CHECK(o.in_srt.transtype == TRANSTYPE_LIVE && o.out_srt.transtype == TRANSTYPE_LIVE);
    /* what the file does not say is not set, which is not the same as 0 */
    CHECK(!o.in_srt.passphrase_given && !o.out_srt.passphrase_given);
    CHECK(!o.in_srt.pbkeylen.given && !o.out_srt.pbkeylen.given);
    CHECK(!o.in_srt.rcvlatency_ms.given && !o.out_srt.rcvlatency_ms.given);
    CHECK_STR(o.out_uri_redacted, "srt://10.0.1.5:10080?mode=caller&transtype=live&latency=200");
    CHECK(o.unknown_key_count == 0 && !o.status_port_env_ignored);
    remove(path);
}

static void test_the_passphrases_reach_their_own_side_only(void) {
    relay_options_t o;
    char err[512];
    const char *path = write_config("\"passphrase\":\"input-pass-123\"",
                                    ",\"output_passphrase\":\"output-pass-456\"");
    CHECK(parse_file(path, NULL, &o, err) == 0);
    CHECK_STR(o.in_srt.passphrase, "input-pass-123");
    CHECK_STR(o.out_srt.passphrase, "output-pass-456");
    CHECK(is(o.in_srt.pbkeylen, 16) && is(o.out_srt.pbkeylen, 16));
    /* what is logged at startup has neither */
    CHECK_STR(o.out_uri_redacted, "srt://10.0.1.5:10080?mode=caller&transtype=live&latency=200"
                                  "&passphrase=<redacted>&pbkeylen=16");
    remove(path);

    /* the output uses the input's passphrase unless output_passphrase says otherwise */
    path = write_config("\"passphrase\":\"input-pass-123\"", "");
    CHECK(parse_file(path, NULL, &o, err) == 0);
    CHECK_STR(o.out_srt.passphrase, "input-pass-123");
    remove(path);
    path = write_config("\"passphrase\":\"input-pass-123\"", ",\"output_passphrase\":\"\"");
    CHECK(parse_file(path, NULL, &o, err) == 0);
    CHECK_STR(o.in_srt.passphrase, "input-pass-123");
    CHECK(!o.out_srt.passphrase_given && !o.out_srt.pbkeylen.given);
    remove(path);
}

static void test_unknown_keys_are_passed_on_for_a_warning(void) {
    relay_options_t o;
    char err[512];
    const char *path = write_config("\"passphrase\":\"\"", ",\"outpt_passphrase\":\"\",\"x\":1");
    CHECK(parse_file(path, NULL, &o, err) == 0);
    CHECK(o.unknown_key_count == 2);
    CHECK_STR(o.unknown_key, "outpt_passphrase");
    remove(path);
}

static void test_a_bad_config_file_is_refused_with_its_path_and_the_key(void) {
    relay_options_t o;
    char err[512];
    CHECK(parse_file("/nonexistent/goryu.json", NULL, &o, err) == -1);
    CHECK(strstr(err, "Bad config file /nonexistent/goryu.json: "));
    CHECK(strstr(err, "cannot read"));

    const char *path = write_config("\"passphrase\":\"short\"", "");
    CHECK(parse_file(path, NULL, &o, err) == -1);
    CHECK(strstr(err, "Bad config file "));
    CHECK(strstr(err, "\"passphrase\" must be"));
    CHECK(!strstr(err, "short")); /* the value itself is never in the message */
    remove(path);
}

static void test_two_uris(void) {
    relay_options_t o;
    char err[512];
    CHECK(parse_uris("srt://0.0.0.0:10081?mode=listener&groupconnect=1",
                     "srt://127.0.0.1:10080?mode=caller&latency=120", NULL, &o, err) == 0);
    CHECK_STR(o.in_host, "0.0.0.0");
    CHECK(o.in_port == 10081);
    CHECK(is(o.in_srt.groupconnect, 1) && !o.in_srt.latency_ms.given);
    CHECK_STR(o.out_host, "127.0.0.1");
    CHECK(o.out_port == 10080);
    CHECK(is(o.out_srt.latency_ms, 120) && !o.out_srt.groupconnect.given);
    CHECK(o.out_srt.transtype == TRANSTYPE_NOT_GIVEN && !o.out_srt.passphrase_given);
    CHECK(o.status_port == RELAY_DEFAULT_STATUS_PORT);
    CHECK_STR(o.out_uri_redacted, "srt://127.0.0.1:10080?mode=caller&latency=120");
}

static void test_every_uri_option_is_read(void) {
    relay_options_t o;
    char err[512];
    CHECK(parse_uris("srt://0.0.0.0:10081?groupconnect=0&latency=0&pbkeylen=0&passphrase=",
                     "srt://127.0.0.1:10080?transtype=file&latency=%3240&rcvlatency=65535"
                     "&pbkeylen=24&passphrase=p%40ss+w%26rd=12&streamid=a%2Fb",
                     NULL, &o, err) == 0);
    /* 0 and "" are given */
    CHECK(is(o.in_srt.groupconnect, 0) && is(o.in_srt.latency_ms, 0) && is(o.in_srt.pbkeylen, 0));
    CHECK(o.in_srt.passphrase_given);
    CHECK_STR(o.in_srt.passphrase, "");
    CHECK(o.out_srt.transtype == TRANSTYPE_FILE);
    CHECK(is(o.out_srt.latency_ms, 240)); /* decoded */
    CHECK(is(o.out_srt.rcvlatency_ms, 65535) && is(o.out_srt.pbkeylen, 24));
    CHECK_STR(o.out_srt.passphrase, "p@ss+w&rd=12");
    CHECK_STR(o.out_srt.default_streamid, "a/b");
}

static void test_a_uri_must_be_srt_and_well_formed(void) {
    relay_options_t o;
    char err[512];
    CHECK(parse_uris("udp://0.0.0.0:10081", "srt://127.0.0.1:10080", NULL, &o, err) == -1);
    CHECK_STR(err, "Input URI must use srt://");
    CHECK(parse_uris("srt://0.0.0.0:10081", "http://127.0.0.1:10080", NULL, &o, err) == -1);
    CHECK_STR(err, "Output URI must use srt://");
    CHECK(parse_uris("not a uri", "srt://127.0.0.1:10080", NULL, &o, err) == -1);
    CHECK(strstr(err, "Bad input URI: "));
    CHECK(parse_uris("srt://0.0.0.0:10081", "srt://127.0.0.1:notaport", NULL, &o, err) == -1);
    CHECK(strstr(err, "Bad output URI: "));
}

/* A passphrase libsrt would refuse used to leave the relay running unencrypted. A URI
 * that fails to parse may carry one, so it is never echoed back. */
static void test_a_refused_uri_never_echoes_its_passphrase(void) {
    relay_options_t o;
    char err[512];
    CHECK(parse_uris("srt://0.0.0.0:10081?passphrase=short", "srt://127.0.0.1:10080", NULL, &o,
                     err) == -1);
    CHECK(strstr(err, "Bad input URI: "));
    CHECK(strstr(err, "\"passphrase\" must be"));
    CHECK(!strstr(err, "passphrase=short"));
    CHECK(parse_uris("srt://0.0.0.0:10081", "srt://127.0.0.1:10080?passphrase=tiny", NULL, &o,
                     err) == -1);
    CHECK(strstr(err, "Bad output URI: "));
    /* the URI that fails to parse carries a passphrase of its own */
    CHECK(parse_uris("srt://0.0.0.0:99999999999?passphrase=abcdefghij", "srt://127.0.0.1:10080",
                     NULL, &o, err) == -1);
    CHECK(strstr(err, "Bad input URI: "));
    CHECK(!strstr(err, "abcdefghij"));
    /* nor what follows a bare "&" in it, or one that is not where an option belongs */
    CHECK(parse_uris("srt://0.0.0.0:0?passphrase=placeholder&TAILTAIL", "srt://127.0.0.1:10080",
                     NULL, &o, err) == -1);
    CHECK(strstr(err, "Bad input URI: ") && !strstr(err, "TAILTAIL"));
    CHECK(parse_uris("srt://0.0.0.0:10081", "srt://127.0.0.1/passphrase=placeholder", NULL, &o,
                     err) == -1);
    CHECK(strstr(err, "Bad output URI: ") && !strstr(err, "placeholder"));
    CHECK(parse_uris("srt://0.0.0.0:10081", "srt://127.0.0.1:99999999999?passphrase=0123456789",
                     NULL, &o, err) == -1);
    CHECK(strstr(err, "Bad output URI: "));
    CHECK(!strstr(err, "0123456789"));
    CHECK(parse_uris("srt://0.0.0.0:10081", "srt://127.0.0.1:10080?passphrase=0123456789", NULL, &o,
                     err) == 0);
    CHECK(strstr(o.out_uri_redacted, "passphrase=<redacted>"));
    CHECK(!strstr(o.out_uri_redacted, "0123456789"));
}

/* A value that is not a number used to be read as 0, which libsrt takes as a latency, and
 * anything but "live" was file mode. The message names the option, never the value. */
static void check_uri_refused(const char *query, const char *expected) {
    relay_options_t o;
    char err[512], in[256], out[256], want[512];
    snprintf(in, sizeof in, "srt://0.0.0.0:10081?%s", query);
    snprintf(out, sizeof out, "srt://127.0.0.1:10080?%s", query);
    CHECK(parse_uris(in, "srt://127.0.0.1:10080", NULL, &o, err) == -1);
    snprintf(want, sizeof want, "Bad input URI: %s", expected);
    CHECK_STR(err, want);
    CHECK(parse_uris("srt://0.0.0.0:10081", out, NULL, &o, err) == -1);
    snprintf(want, sizeof want, "Bad output URI: %s", expected);
    CHECK_STR(err, want);
}

static void check_uri_accepted(const char *query) {
    relay_options_t o;
    char err[512], in[256], out[256];
    snprintf(in, sizeof in, "srt://0.0.0.0:10081?%s", query);
    snprintf(out, sizeof out, "srt://127.0.0.1:10080?%s", query);
    CHECK(parse_uris(in, out, NULL, &o, err) == 0);
    CHECK_STR(err, "");
}

/* A URI in the place of the config file was named in the "cannot read" line, passphrase and
 * all. An unquoted "&" or a forgotten second URI gives one. */
static void test_one_uri_alone_is_refused_and_not_shown(void) {
    relay_options_t o;
    char err[512];
    CHECK(parse_file("srt://127.0.0.1:10080?passphrase=placeholder-0123", NULL, &o, err) == -1);
    CHECK_STR(err, "Expected a config file, or an input and an output URI, but got one URI");
}

/* The host is logged when it does not resolve, and what was typed wrong around it can be a
 * passphrase. */
static void test_a_uri_host_that_cannot_be_one_is_refused_and_not_shown(void) {
    static const char *const refused[] = {
        "srt://127.0.0.1:10080&passphrase=placeholder:5000",
        "srt://127.0.0.1:10080/passphrase=placeholder:5000",
        "srt://127.0.0.1;passphrase=placeholder:5000",
        "srt://user:placeholder@127.0.0.1:10080",
        "srt://placeholder@127.0.0.1:10080",
        "srt://[::1]:10080", /* IPv6 never resolved here */
    };
    relay_options_t o;
    char err[512];
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; ++i) {
        CHECK(parse_uris(refused[i], "srt://127.0.0.1:10080", NULL, &o, err) == -1);
        CHECK_STR(err, "Bad input URI: expected srt://host:port, then ?options");
        CHECK(parse_uris("srt://0.0.0.0:10081", refused[i], NULL, &o, err) == -1);
        CHECK_STR(err, "Bad output URI: expected srt://host:port, then ?options");
    }
    static const char *const accepted[] = {"srt://:10081", "srt://*:10081", "srt://0.0.0.0:10081",
                                           "srt://my_host-1.example.com:10081"};
    for (size_t i = 0; i < sizeof accepted / sizeof accepted[0]; ++i)
        CHECK(parse_uris(accepted[i], "srt://127.0.0.1:10080", NULL, &o, err) == 0);
}

/* The first of two counted, so an empty passphrase in front of the real one turned encryption
 * off, and nothing checked the second. */
static void test_a_repeated_uri_option_is_refused(void) {
    check_uri_refused("passphrase=&passphrase=placeholder-0123", "\"passphrase\" is given twice");
    check_uri_refused("latency=200&mode=caller&latency=abc", "\"latency\" is given twice");
    check_uri_refused("streamid=a&streamid=a", "\"streamid\" is given twice");
    check_uri_accepted("latency=200&rcvlatency=200");
}

/* mode was the one option whose value nobody looked at, so with a ";" for the "&" after it the
 * relay ran without the passphrase, and logged it. */
static void test_a_uri_mode_that_is_not_one_is_refused(void) {
    static const char expected[] = "\"mode\" must be caller or listener";
    check_uri_refused("mode=caller;passphrase=placeholder-0123", expected);
    check_uri_refused("mode=rendezvous", expected);
    check_uri_refused("mode=", expected);
    check_uri_accepted("mode=caller");
    check_uri_accepted("mode=listener");
}

/* It ends the value where it is decoded: a passphrase that starts with one was empty, which
 * means no encryption. */
static void test_a_uri_option_with_a_nul_byte_is_refused(void) {
    static const char *const refused[] = {"passphrase=%00placeholder-0123",
                                          "passphrase=placeholder-0123%00456", "streamid=a%00b"};
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; ++i)
        check_uri_refused(refused[i], "an option must not contain %00");
    check_uri_accepted("passphrase=placeholder%2500"); /* a "%" and two zeros */
}

static void test_a_uri_option_with_a_bad_value_is_refused(void) {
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
static void test_a_long_uri_value_is_checked_whole(void) {
    relay_options_t o;
    char err[512], uri[1024];
    snprintf(uri, sizeof uri, "srt://127.0.0.1:10080?latency=%0600d", 240);
    CHECK(parse_uris("srt://0.0.0.0:10081", uri, NULL, &o, err) == 0);
    CHECK(is(o.out_srt.latency_ms, 240));
    snprintf(uri, sizeof uri, "srt://127.0.0.1:10080?latency=%0600dms", 240);
    CHECK(parse_uris("srt://0.0.0.0:10081", uri, NULL, &o, err) == -1);
}

/* A "&" that a passphrase should have had as %26 cuts it short, and what follows looks like an
 * option name: so an unknown name is refused, and is not shown. */
static void test_a_uri_option_goryu_does_not_know_is_refused(void) {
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

/* SRT_BONDING_STATUS_PORT is the only way to move the status port in the two-URI form,
 * and it overrides the file's status_port too. A value that is not a port is ignored,
 * and the caller is told, instead of the port silently staying where it was. */
/* A query that was cut to fit could lose its passphrase, or the end of it, and the relay
 * would run without encryption or with another key. */
static void test_a_uri_with_too_long_a_query_is_refused(void) {
    relay_options_t o;
    char err[512];
    char name[1100], uri[1200];
    for (int len = 1; len < (int)sizeof name; ++len) {
        memset(name, 'x', (size_t)len);
        name[len] = '\0';
        int query_len = snprintf(uri, sizeof uri, "srt://127.0.0.1:10081?streamid=%s&passphrase=%s",
                                 name, "placeholder-0123456789") -
                        (int)strlen("srt://127.0.0.1:10081?");
        int fits = query_len <= 1023;
        CHECK(parse_uris(uri, "srt://127.0.0.1:10080", NULL, &o, err) == (fits ? 0 : -1));
        if (fits) {
            CHECK_STR(o.in_srt.passphrase, "placeholder-0123456789");
        } else {
            CHECK(strstr(err, "Bad input URI") && strstr(err, "1023") &&
                  !strstr(err, "0123456789"));
        }
        CHECK(parse_uris("srt://0.0.0.0:10081", uri, NULL, &o, err) == (fits ? 0 : -1));
        if (!fits) CHECK(strstr(err, "Bad output URI") && strstr(err, "1023"));
    }
}

static void test_the_status_port_override(void) {
    relay_options_t o;
    char err[512];
    const char *in = "srt://0.0.0.0:10081";
    const char *out = "srt://127.0.0.1:10080";

    CHECK(parse_uris(in, out, "9090", &o, err) == 0);
    CHECK(o.status_port == 9090 && !o.status_port_env_ignored);
    CHECK(parse_uris(in, out, "65535", &o, err) == 0 && o.status_port == 65535);
    CHECK(parse_uris(in, out, "1", &o, err) == 0 && o.status_port == 1);

    CHECK(parse_uris(in, out, NULL, &o, err) == 0);
    CHECK(o.status_port == RELAY_DEFAULT_STATUS_PORT && !o.status_port_env_ignored);
    CHECK(parse_uris(in, out, "", &o, err) == 0); /* set but empty is "not set" */
    CHECK(o.status_port == RELAY_DEFAULT_STATUS_PORT && !o.status_port_env_ignored);

    const char *bad[] = {"abc", "0", "65536", "-1", "9090x", " 9090", "99999999999", "1.5"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        CHECK(parse_uris(in, out, bad[i], &o, err) == 0);
        CHECK(o.status_port == RELAY_DEFAULT_STATUS_PORT);
        CHECK(o.status_port_env_ignored);
    }

    /* it overrides the config file's own port, and a bad value leaves that one alone */
    const char *path = write_config("\"passphrase\":\"\"", "");
    CHECK(parse_file(path, "9100", &o, err) == 0 && o.status_port == 9100);
    CHECK(parse_file(path, "nope", &o, err) == 0);
    CHECK(o.status_port == 9000 && o.status_port_env_ignored);
    remove(path);
}

static void test_the_wrong_number_of_arguments(void) {
    relay_options_t o;
    char err[512];
    char *none[] = {"goryu"};
    CHECK(parse(1, none, NULL, &o, err) == -1);
    CHECK(err[0] != '\0');
    char *many[] = {"goryu", "a", "b", "c"};
    CHECK(parse(4, many, NULL, &o, err) == -1);
}

static void test_the_publish_hook_comes_from_the_config_file_only(void) {
    relay_options_t o;
    char err[512];
    const char *path = write_config(
        "\"passphrase\":\"\"", ",\"publish_hook\":\"http://10.0.1.9:9000/publish?token=sekret\"");
    CHECK(parse_file(path, NULL, &o, err) == 0);
    CHECK_STR(o.hook_host, "10.0.1.9");
    CHECK(o.hook_port == 9000);
    CHECK_STR(o.hook_path, "/publish?token=sekret");
    remove(path);

    path = write_config("\"passphrase\":\"\"", ",\"publish_hook\":\"\"");
    CHECK(parse_file(path, NULL, &o, err) == 0);
    CHECK_STR(o.hook_host, "");
    remove(path);
    CHECK(parse_uris("srt://0.0.0.0:10081?publish_hook=http://10.0.1.9/", "srt://127.0.0.1:10080",
                     NULL, &o, err) == -1);

    path = write_config("\"passphrase\":\"\"",
                        ",\"publish_hook\":\"https://10.0.1.9/publish?token=sekret\"");
    CHECK(parse_file(path, NULL, &o, err) == -1);
    CHECK(strstr(err, "\"publish_hook\"") && !strstr(err, "sekret"));
    remove(path);
}

static void test_reader_port_serves_and_has_no_downstream(void) {
    relay_options_t o;
    char err[512];
    char path[] = "/tmp/goryu-options-XXXXXX";
    FILE *f = fdopen(mkstemp(path), "w");
    fprintf(f, "{\"input_host\":\"0.0.0.0\",\"input_port\":10081,\"status_port\":9000,"
               "\"passphrase\":\"input-pass-123\",\"reader_port\":10008,"
               "\"publish_hook\":\"http://10.0.1.9/ask\"}");
    fclose(f);
    CHECK(parse_file(path, NULL, &o, err) == 0);
    CHECK_STR(err, "");
    CHECK(o.reader_port == 10008);
    CHECK_STR(o.out_host, "");
    CHECK(o.out_port == 0);
    CHECK(!o.out_srt.latency_ms.given && !o.out_srt.passphrase_given);
    /* the rest of the config still counts */
    CHECK(o.in_port == 10081 && o.status_port == 9000);
    CHECK_STR(o.in_srt.passphrase, "input-pass-123");
    CHECK_STR(o.hook_host, "10.0.1.9");
    remove(path);

    const char *forward = write_config("\"passphrase\":\"\"", "");
    CHECK(parse_file(forward, NULL, &o, err) == 0);
    CHECK(o.reader_port == 0);
    remove(forward);
    /* the two-URI form only forwards */
    CHECK(parse_uris("srt://0.0.0.0:10081?reader_port=10008", "srt://127.0.0.1:10080", NULL, &o,
                     err) == -1);
}

int main(void) {
    test_reader_port_serves_and_has_no_downstream();
    test_a_config_file_gives_the_listener_and_the_downstream();
    test_the_passphrases_reach_their_own_side_only();
    test_unknown_keys_are_passed_on_for_a_warning();
    test_a_bad_config_file_is_refused_with_its_path_and_the_key();
    test_two_uris();
    test_every_uri_option_is_read();
    test_a_uri_must_be_srt_and_well_formed();
    test_a_refused_uri_never_echoes_its_passphrase();
    test_one_uri_alone_is_refused_and_not_shown();
    test_a_uri_host_that_cannot_be_one_is_refused_and_not_shown();
    test_a_repeated_uri_option_is_refused();
    test_a_uri_mode_that_is_not_one_is_refused();
    test_a_long_uri_value_is_checked_whole();
    test_a_uri_option_with_a_nul_byte_is_refused();
    test_a_uri_option_with_a_bad_value_is_refused();
    test_a_uri_option_goryu_does_not_know_is_refused();
    test_a_uri_with_too_long_a_query_is_refused();
    test_the_status_port_override();
    test_the_wrong_number_of_arguments();
    test_the_publish_hook_comes_from_the_config_file_only();
    TEST_SUMMARY("relay_options");
}
