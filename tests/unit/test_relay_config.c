/* What goryu.json comes to, and how a bad one is refused (src/relay_config.c). */

#include "../../src/relay_config.h"
#include "test.h"

#include <stdlib.h>
#include <unistd.h>

#define CFG_FMT                                                                                    \
    "{\"input_host\":\"0.0.0.0\",\"input_port\":%s,\"output_host\":\"127.0.0.1\","                 \
    "\"output_port\":10080,\"status_port\":8081,\"passphrase\":\"%s\"}"

static int parse_with(const char *input_port, const char *passphrase, relay_config_t *cfg,
                      char *err, size_t err_sz) {
    char json[1024];
    snprintf(json, sizeof json, CFG_FMT, input_port, passphrase);
    return relay_config_parse(json, cfg, err, err_sz);
}

static void repeat(char *out, char c, int n) {
    memset(out, c, (size_t)n);
    out[n] = '\0';
}

static void test_valid_config(void) {
    relay_config_t cfg;
    char err[256] = "";
    CHECK(parse_with("10081", "", &cfg, err, sizeof err) == 0);
    CHECK_STR(cfg.in_host, "0.0.0.0");
    CHECK(cfg.in_port == 10081);
    CHECK_STR(cfg.out_host, "127.0.0.1");
    CHECK(cfg.out_port == 10080);
    CHECK(cfg.status_port == 8081);
    CHECK_STR(cfg.in_srt.passphrase, "");
}

/* The shape Bunryu writes: JSON.stringify(config, null, 4) plus a newline. */
static void test_pretty_printed_config(void) {
    const char *json = "{\n"
                       "    \"input_host\": \"0.0.0.0\",\n"
                       "    \"input_port\": 10081,\n"
                       "    \"output_host\": \"127.0.0.1\",\n"
                       "    \"output_port\": 10080,\n"
                       "    \"status_port\": 8081,\n"
                       "    \"passphrase\": \"abcdefghij0123456789\"\n"
                       "}\n";
    relay_config_t cfg;
    CHECK(relay_config_parse(json, &cfg, NULL, 0) == 0);
    CHECK(cfg.in_port == 10081 && cfg.status_port == 8081);
    CHECK_STR(cfg.in_srt.passphrase, "abcdefghij0123456789");
}

static void test_key_order_and_whitespace_do_not_matter(void) {
    const char *json = "{ \"passphrase\" : \"\" ,\"status_port\"\t:\n8081,\"output_port\":2,"
                       "\"output_host\":\"h\",\"input_port\":1,\"input_host\":\"i\" }";
    relay_config_t cfg;
    CHECK(relay_config_parse(json, &cfg, NULL, 0) == 0);
    CHECK(cfg.in_port == 1 && cfg.out_port == 2 && cfg.status_port == 8081);
}

static void test_missing_keys_are_named(void) {
    static const char *keys[] = {"input_host",  "input_port",  "output_host",
                                 "output_port", "status_port", "passphrase"};
    char json[1024];
    for (int skip = 0; skip < 6; ++skip) {
        json[0] = '\0';
        strcat(json, "{");
        for (int k = 0; k < 6; ++k) {
            if (k == skip) continue;
            char part[128];
            int is_str = k == 0 || k == 2 || k == 5;
            snprintf(part, sizeof part, is_str ? "\"%s\":\"x\"," : "\"%s\":1,", keys[k]);
            strcat(json, part);
        }
        strcat(json, "\"extra\":0}");
        relay_config_t cfg;
        char err[256] = "";
        CHECK(relay_config_parse(json, &cfg, err, sizeof err) == -1);
        CHECK(strstr(err, keys[skip]) != NULL);
    }
}

static void test_wrong_value_types(void) {
    relay_config_t cfg;
    CHECK(parse_with("\"10081\"", "", &cfg, NULL, 0) == -1); /* port as a string */
    CHECK(parse_with("null", "", &cfg, NULL, 0) == -1);
    CHECK(parse_with("true", "", &cfg, NULL, 0) == -1);
    CHECK(parse_with("", "", &cfg, NULL, 0) == -1); /* empty value */
    const char *no_pass = "{\"input_host\":\"a\",\"input_port\":1,\"output_host\":\"a\","
                          "\"output_port\":1,\"status_port\":1,\"passphrase\":null}";
    CHECK(relay_config_parse(no_pass, &cfg, NULL, 0) == -1);
    const char *num_host = "{\"input_host\":5,\"input_port\":1,\"output_host\":\"a\","
                           "\"output_port\":1,\"status_port\":1,\"passphrase\":\"\"}";
    CHECK(relay_config_parse(num_host, &cfg, NULL, 0) == -1);
}

static void test_port_range_and_format(void) {
    relay_config_t cfg;
    CHECK(parse_with("1", "", &cfg, NULL, 0) == 0);
    CHECK(parse_with("65535", "", &cfg, NULL, 0) == 0);
    CHECK(parse_with("0", "", &cfg, NULL, 0) == -1);
    CHECK(parse_with("-1", "", &cfg, NULL, 0) == -1);
    CHECK(parse_with("65536", "", &cfg, NULL, 0) == -1);
    /* these used to be read as 10081 (the long was cast to int, or the tail ignored) */
    CHECK(parse_with("4294977377", "", &cfg, NULL, 0) == -1);
    CHECK(parse_with("99999999999999999999", "", &cfg, NULL, 0) == -1);
    CHECK(parse_with("10081.9", "", &cfg, NULL, 0) == -1);
    CHECK(parse_with("1e3", "", &cfg, NULL, 0) == -1);
    CHECK(parse_with("10081abc", "", &cfg, NULL, 0) == -1);
}

static void test_all_three_ports_are_checked(void) {
    relay_config_t cfg;
    const char *bad_out = "{\"input_host\":\"a\",\"input_port\":1,\"output_host\":\"a\","
                          "\"output_port\":70000,\"status_port\":1,\"passphrase\":\"\"}";
    const char *bad_status = "{\"input_host\":\"a\",\"input_port\":1,\"output_host\":\"a\","
                             "\"output_port\":1,\"status_port\":0,\"passphrase\":\"\"}";
    CHECK(relay_config_parse(bad_out, &cfg, NULL, 0) == -1);
    CHECK(relay_config_parse(bad_status, &cfg, NULL, 0) == -1);
}

static void test_passphrase_length_boundaries(void) {
    relay_config_t cfg;
    char pass[300];
    char err[256];
    for (int len = 0; len <= 100; ++len) {
        repeat(pass, 'Q', len);
        err[0] = '\0';
        int rc = parse_with("1", pass, &cfg, err, sizeof err);
        int allowed = len == 0 || (len >= PASSPHRASE_MIN_LEN && len <= PASSPHRASE_MAX_LEN);
        CHECK((rc == 0) == allowed);
        if (!allowed) {
            CHECK(strstr(err, "passphrase") != NULL);
            CHECK(strstr(err, pass) == NULL || len == 0); /* never echoes the secret */
        }
    }
    repeat(pass, 'Q', 255);
    CHECK(parse_with("1", pass, &cfg, NULL, 0) == -1);
    repeat(pass, 'Q', 256); /* longer than the buffer */
    CHECK(parse_with("1", pass, &cfg, NULL, 0) == -1);
}

static void test_passphrase_error_message(void) {
    relay_config_t cfg;
    char err[256] = "";
    CHECK(parse_with("1", "short", &cfg, err, sizeof err) == -1);
    CHECK(strstr(err, "10 to 79") != NULL);
    CHECK(strstr(err, "got 5") != NULL);
    CHECK(strstr(err, "short") == NULL);
}

static void test_passphrase_escapes(void) {
    relay_config_t cfg;
    CHECK(parse_with("1", "ab\\\"cd\\\\ef\\/gh01", &cfg, NULL, 0) == 0);
    CHECK_STR(cfg.in_srt.passphrase, "ab\"cd\\ef/gh01");
    /* other escapes are refused instead of silently becoming a different string */
    CHECK(parse_with("1", "abcdefgh\\n12", &cfg, NULL, 0) == -1);
    CHECK(parse_with("1", "abcdefgh\\u004112", &cfg, NULL, 0) == -1);
    CHECK(parse_with("1", "abcdefgh\\t012", &cfg, NULL, 0) == -1);
}

static void test_unterminated_string(void) {
    relay_config_t cfg;
    const char *json = "{\"input_host\":\"a\",\"input_port\":1,\"output_host\":\"a\","
                       "\"output_port\":1,\"status_port\":1,\"passphrase\":\"abcdefghijkl";
    CHECK(relay_config_parse(json, &cfg, NULL, 0) == -1);
}

static void test_host_length(void) {
    relay_config_t cfg;
    char host[400];
    char json[1024];
    repeat(host, 'h', 255);
    snprintf(json, sizeof json,
             "{\"input_host\":\"%s\",\"input_port\":1,\"output_host\":\"a\",\"output_port\":1,"
             "\"status_port\":1,\"passphrase\":\"\"}",
             host);
    CHECK(relay_config_parse(json, &cfg, NULL, 0) == 0);
    repeat(host, 'h', 256);
    snprintf(json, sizeof json,
             "{\"input_host\":\"%s\",\"input_port\":1,\"output_host\":\"a\",\"output_port\":1,"
             "\"status_port\":1,\"passphrase\":\"\"}",
             host);
    CHECK(relay_config_parse(json, &cfg, NULL, 0) == -1);
}

static void test_empty_and_garbage(void) {
    relay_config_t cfg;
    CHECK(relay_config_parse("", &cfg, NULL, 0) == -1);
    CHECK(relay_config_parse("not json", &cfg, NULL, 0) == -1);
    CHECK(relay_config_parse("{}", &cfg, NULL, 0) == -1);
}

/* libsrt counts a passphrase in bytes: 5 x 2-byte characters = 10. */
static void test_passphrase_length_is_in_bytes(void) {
    relay_config_t cfg;
    CHECK(parse_with("1", "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", &cfg, NULL, 0) == 0);
    CHECK(parse_with("1", "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", &cfg, NULL, 0) == -1);
}

static void test_cfg_is_cleared_on_failure(void) {
    relay_config_t cfg;
    memset(&cfg, 0xAB, sizeof cfg);
    CHECK(relay_config_parse("{}", &cfg, NULL, 0) == -1);
    CHECK(cfg.in_port == 0 && cfg.in_srt.passphrase[0] == '\0');
    memset(&cfg, 0xAB, sizeof cfg);
    CHECK(relay_config_load("/nonexistent/goryu.json", &cfg, NULL, 0) == -1);
    CHECK(cfg.in_port == 0 && cfg.in_srt.passphrase[0] == '\0');
}

/* The six required keys with valid values, for tests that add or break something else. */
#define SIX_KEYS                                                                                   \
    "\"input_host\":\"a\",\"input_port\":1,\"output_host\":\"b\",\"output_port\":2,"               \
    "\"status_port\":3,\"passphrase\":\"\""

/* A value that happens to be a key's name is a value, not that key. */
static void test_a_value_can_be_a_key_name(void) {
    const char *json = "{\"input_host\":\"passphrase\",\"input_port\":1,"
                       "\"output_host\":\"status_port\",\"output_port\":2,\"status_port\":3,"
                       "\"passphrase\":\"\"}";
    relay_config_t cfg;
    char err[256] = "";
    CHECK(relay_config_parse(json, &cfg, err, sizeof err) == 0);
    CHECK_STR(cfg.in_host, "passphrase");
    CHECK_STR(cfg.out_host, "status_port");
    CHECK(cfg.status_port == 3);
}

static void test_duplicate_keys_are_refused(void) {
    relay_config_t cfg;
    char err[256] = "";
    CHECK(relay_config_parse("{" SIX_KEYS ",\"input_host\":\"c\"}", &cfg, err, sizeof err) == -1);
    CHECK(strstr(err, "input_host") != NULL);
    err[0] = '\0';
    CHECK(relay_config_parse("{" SIX_KEYS ",\"output_passphrase\":\"\",\"output_passphrase\":\"\"}",
                             &cfg, err, sizeof err) == -1);
    CHECK(strstr(err, "output_passphrase") != NULL);
}

/* The file is a flat object: a nested value is refused, not searched for keys. */
static void test_nested_values_are_refused(void) {
    relay_config_t cfg;
    CHECK(relay_config_parse("{" SIX_KEYS ",\"extra\":{\"output_passphrase\":\"\"}}", &cfg, NULL,
                             0) == -1);
    CHECK(relay_config_parse("{" SIX_KEYS ",\"extra\":[1,2]}", &cfg, NULL, 0) == -1);
    CHECK(relay_config_parse("{\"extra\":{" SIX_KEYS "}}", &cfg, NULL, 0) == -1);
}

static void test_text_after_the_object_is_refused(void) {
    relay_config_t cfg;
    CHECK(relay_config_parse("{" SIX_KEYS "}", &cfg, NULL, 0) == 0);
    CHECK(relay_config_parse("{" SIX_KEYS "}\n  \n", &cfg, NULL, 0) == 0);
    CHECK(relay_config_parse("{" SIX_KEYS "} garbage", &cfg, NULL, 0) == -1);
    CHECK(relay_config_parse("{" SIX_KEYS "}{" SIX_KEYS "}", &cfg, NULL, 0) == -1);
}

static void test_syntax_errors_are_refused(void) {
    relay_config_t cfg;
    CHECK(relay_config_parse("{" SIX_KEYS ",}", &cfg, NULL, 0) == -1);        /* trailing comma */
    CHECK(relay_config_parse("{" SIX_KEYS "\"x\":1}", &cfg, NULL, 0) == -1);  /* missing comma */
    CHECK(relay_config_parse("{" SIX_KEYS ",\"x\" 1}", &cfg, NULL, 0) == -1); /* missing colon */
    CHECK(relay_config_parse("{" SIX_KEYS ",x:1}", &cfg, NULL, 0) == -1);     /* key not a string */
    CHECK(relay_config_parse("{" SIX_KEYS, &cfg, NULL, 0) == -1);             /* no closing brace */
    CHECK(relay_config_parse("[" SIX_KEYS "]", &cfg, NULL, 0) == -1);         /* not an object */
    CHECK(relay_config_parse("  {" SIX_KEYS "}", &cfg, NULL, 0) == 0); /* leading space is fine */
    /* the old text search read a file that starts with a UTF-8 byte order mark */
    CHECK(relay_config_parse("\xEF\xBB\xBF{" SIX_KEYS "}", &cfg, NULL, 0) == 0);
    CHECK(relay_config_parse("{\xEF\xBB\xBF" SIX_KEYS "}", &cfg, NULL, 0) == -1);
}

/* An optional key with a typo is ignored, but it must be visible to the caller. */
static void test_unknown_keys_are_counted(void) {
    relay_config_t cfg;
    char err[256] = "";
    CHECK(relay_config_parse("{" SIX_KEYS "}", &cfg, err, sizeof err) == 0);
    CHECK(cfg.unknown_key_count == 0 && cfg.unknown_key[0] == '\0');

    CHECK(relay_config_parse("{" SIX_KEYS
                             ",\"outpt_passphrase\":\"\",\"b\":true,\"c\":null,\"d\":1.5}",
                             &cfg, err, sizeof err) == 0);
    CHECK(cfg.unknown_key_count == 4);
    CHECK_STR(cfg.unknown_key, "outpt_passphrase");

    /* the name is logged, so a newline or a non-ASCII byte in it cannot reach the log as itself */
    CHECK(relay_config_parse("{" SIX_KEYS ",\"a\nb\xc3\xa9\\\"c\":1}", &cfg, err, sizeof err) == 0);
    CHECK_STR(cfg.unknown_key, "a?b??\"c");

    /* a very long name is cut to fit, not an error */
    char json[512], name[200];
    repeat(name, 'k', 150);
    snprintf(json, sizeof json, "{%s,\"%s\":1}", SIX_KEYS, name);
    CHECK(relay_config_parse(json, &cfg, err, sizeof err) == 0);
    CHECK(cfg.unknown_key_count == 1 && strlen(cfg.unknown_key) == sizeof cfg.unknown_key - 1);
}

/* Errors name the key or a byte offset, never anything the file contained. */
static void test_syntax_errors_do_not_echo_the_file(void) {
    relay_config_t cfg;
    char err[256] = "";
    const char *bad[] = {
        "{\"passphrase\":\"supersecret0123\" \"x\":1}",
        "{\"passphrase\":\"supersecret0123\",\"passphrase\":\"supersecret0123\"}",
        "{\"supersecret0123\":{}}",
        "supersecret0123",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        err[0] = '\0';
        CHECK(relay_config_parse(bad[i], &cfg, err, sizeof err) == -1);
        CHECK(err[0] != '\0');
        CHECK(strstr(err, "supersecret") == NULL);
    }
}

static void test_relay_config_load(void) {
    relay_config_t cfg;
    char err[256] = "";
    CHECK(relay_config_load("/nonexistent/goryu.json", &cfg, err, sizeof err) == -1);
    CHECK(strstr(err, "cannot read") != NULL);

    char path[] = "/tmp/goryu-unit-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    if (fd < 0) return;
    FILE *f = fdopen(fd, "w");
    fprintf(f, CFG_FMT, "10081", "abcdefghij12");
    fclose(f);
    CHECK(relay_config_load(path, &cfg, err, sizeof err) == 0);
    CHECK(cfg.in_port == 10081);
    CHECK_STR(cfg.in_srt.passphrase, "abcdefghij12");

    f = fopen(path, "w"); /* now empty */
    fclose(f);
    CHECK(relay_config_load(path, &cfg, err, sizeof err) == -1);
    remove(path);
    /* Not regular files: a directory (ftell reports LONG_MAX on some filesystems,
     * which used to become a huge allocation), a device that never ends, a pipe. */
    CHECK(relay_config_load("/tmp", &cfg, err, sizeof err) == -1);
    CHECK(relay_config_load(".", &cfg, err, sizeof err) == -1);
    CHECK(relay_config_load("/dev/zero", &cfg, err, sizeof err) == -1);
    CHECK(strstr(err, "cannot read") != NULL);

    /* A config is a few hundred bytes; an oversized file is refused, not slurped. */
    char big_path[] = "/tmp/goryu-unit-big-XXXXXX";
    fd = mkstemp(big_path);
    CHECK(fd >= 0);
    if (fd < 0) return;
    f = fdopen(fd, "w");
    fprintf(f, CFG_FMT, "10081", "");
    for (int i = 0; i < 70000; ++i)
        fputc(' ', f);
    fclose(f);
    CHECK(relay_config_load(big_path, &cfg, err, sizeof err) == -1);
    remove(big_path);
}

/* ---- output_passphrase ---- */

#define OUT_FMT                                                                                    \
    "{\"input_host\":\"0.0.0.0\",\"input_port\":10081,\"output_host\":\"127.0.0.1\","              \
    "\"output_port\":10080,\"status_port\":8081,\"passphrase\":\"%s\"%s}"

static int parse_out(const char *passphrase, const char *extra, relay_config_t *cfg, char *err,
                     size_t err_sz) {
    char json[1024];
    snprintf(json, sizeof json, OUT_FMT, passphrase, extra);
    return relay_config_parse(json, cfg, err, err_sz);
}

static void test_output_passphrase_defaults_to_the_input_passphrase(void) {
    relay_config_t cfg;
    CHECK(parse_out("abcdefghij12", "", &cfg, NULL, 0) == 0);
    CHECK_STR(cfg.out_srt.passphrase, "abcdefghij12");
    /* no encryption on the input means none on the output either */
    CHECK(parse_out("", "", &cfg, NULL, 0) == 0);
    CHECK_STR(cfg.out_srt.passphrase, "");
}

static void test_output_passphrase_can_be_empty_or_different(void) {
    relay_config_t cfg;
    /* encrypted input, plain downstream */
    CHECK(parse_out("abcdefghij12", ",\"output_passphrase\":\"\"", &cfg, NULL, 0) == 0);
    CHECK_STR(cfg.in_srt.passphrase, "abcdefghij12");
    CHECK_STR(cfg.out_srt.passphrase, "");
    /* a different downstream passphrase */
    CHECK(parse_out("abcdefghij12", ",\"output_passphrase\":\"zyxwvutsrq99\"", &cfg, NULL, 0) == 0);
    CHECK_STR(cfg.in_srt.passphrase, "abcdefghij12");
    CHECK_STR(cfg.out_srt.passphrase, "zyxwvutsrq99");
    /* plain input, encrypted downstream */
    CHECK(parse_out("", ",\"output_passphrase\":\"zyxwvutsrq99\"", &cfg, NULL, 0) == 0);
    CHECK_STR(cfg.in_srt.passphrase, "");
    CHECK_STR(cfg.out_srt.passphrase, "zyxwvutsrq99");
}

static void test_output_passphrase_is_not_confused_with_passphrase(void) {
    relay_config_t cfg;
    /* the key written first, and in the middle of the object */
    const char *first = "{\"output_passphrase\":\"\",\"input_host\":\"a\",\"input_port\":1,"
                        "\"output_host\":\"a\",\"output_port\":1,\"status_port\":1,"
                        "\"passphrase\":\"abcdefghij12\"}";
    CHECK(relay_config_parse(first, &cfg, NULL, 0) == 0);
    CHECK_STR(cfg.in_srt.passphrase, "abcdefghij12");
    CHECK_STR(cfg.out_srt.passphrase, "");
    /* only output_passphrase present: passphrase is still required */
    const char *only = "{\"output_passphrase\":\"abcdefghij12\",\"input_host\":\"a\","
                       "\"input_port\":1,\"output_host\":\"a\",\"output_port\":1,"
                       "\"status_port\":1}";
    char err[256] = "";
    CHECK(relay_config_parse(only, &cfg, err, sizeof err) == -1);
    CHECK(strstr(err, "\"passphrase\"") != NULL);
}

static void test_output_passphrase_is_validated(void) {
    relay_config_t cfg;
    char err[256];
    for (int len = 0; len <= 100; ++len) {
        char pass[128], extra[256];
        repeat(pass, 'Q', len);
        snprintf(extra, sizeof extra, ",\"output_passphrase\":\"%s\"", pass);
        err[0] = '\0';
        int rc = parse_out("abcdefghij12", extra, &cfg, err, sizeof err);
        int allowed = len == 0 || (len >= PASSPHRASE_MIN_LEN && len <= PASSPHRASE_MAX_LEN);
        CHECK((rc == 0) == allowed);
        if (!allowed) {
            CHECK(strstr(err, "\"output_passphrase\"") != NULL); /* names the right key */
            CHECK(strstr(err, pass) == NULL);                    /* and never the value */
        }
    }
    /* the input passphrase is still checked when the output one is fine */
    CHECK(parse_out("short", ",\"output_passphrase\":\"zyxwvutsrq99\"", &cfg, err, sizeof err) ==
          -1);
    CHECK(strstr(err, "\"passphrase\" must be") != NULL);
    /* a short value is not echoed, and not the other key's name */
    CHECK(parse_out("abcdefghij12", ",\"output_passphrase\":\"tiny\"", &cfg, err, sizeof err) ==
          -1);
    CHECK(strstr(err, "tiny") == NULL);
    CHECK(strstr(err, "got 4") != NULL);
}

static void test_output_passphrase_wrong_types_are_errors(void) {
    relay_config_t cfg;
    char err[256] = "";
    CHECK(parse_out("abcdefghij12", ",\"output_passphrase\":null", &cfg, err, sizeof err) == -1);
    CHECK(strstr(err, "output_passphrase") != NULL);
    CHECK(parse_out("abcdefghij12", ",\"output_passphrase\":12345678901", &cfg, NULL, 0) == -1);
    CHECK(parse_out("abcdefghij12", ",\"output_passphrase\":true", &cfg, NULL, 0) == -1);
    CHECK(parse_out("abcdefghij12", ",\"output_passphrase\":\"unterminated", &cfg, NULL, 0) == -1);
    /* unsupported escapes are refused here too, not read as a different string */
    CHECK(parse_out("abcdefghij12", ",\"output_passphrase\":\"abcdefgh\\n12\"", &cfg, NULL, 0) ==
          -1);
    /* ...while an escaped backslash is a valid character of the passphrase */
    CHECK(parse_out("abcdefghij12", ",\"output_passphrase\":\"abcdefgh\\\\n12\"", &cfg, NULL, 0) ==
          0);
    CHECK_STR(cfg.out_srt.passphrase, "abcdefgh\\n12");
}

/* ---- publish_hook ---- */

static void test_publish_hook_is_optional_and_can_be_empty(void) {
    relay_config_t cfg;
    CHECK(parse_out("", "", &cfg, NULL, 0) == 0);
    CHECK_STR(cfg.hook_host, "");
    CHECK(parse_out("", ",\"publish_hook\":\"\"", &cfg, NULL, 0) == 0);
    CHECK_STR(cfg.hook_host, "");
    CHECK(cfg.unknown_key_count == 0);
    /* it does not disturb the other optional key's default */
    CHECK(parse_out("abcdefghij12", ",\"publish_hook\":\"http://127.0.0.1:9000/p\"", &cfg, NULL,
                    0) == 0);
    CHECK_STR(cfg.hook_host, "127.0.0.1");
    CHECK_STR(cfg.out_srt.passphrase, "abcdefghij12");
}

/* A bad hook stops the relay, and its value may hold a token: only the key is named. */
static void test_a_bad_publish_hook_names_the_key_and_never_the_value(void) {
    const char *bad[] = {
        "\"https://hook.example:9000/sekret\"",
        "\"srt://hook.example:9000/sekret\"",
        "\"hook.example:9000/sekret\"",
        "\"http://hook.example:0/sekret\"",
        "\"http://hook.example:65536/sekret\"",
        "\"http://sekret:sekret@hook.example/\"",
        "\"http:///sekret\"",
        "\"http://hook.example/sek\\nret\"", /* an escape the scanner refuses */
        "\"http://hook.example/sekret",      /* never ends */
        "12345",
        "true",
        "null",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        relay_config_t cfg;
        char extra[256], err[256] = "";
        snprintf(extra, sizeof extra, ",\"publish_hook\":%s", bad[i]);
        CHECK(parse_out("", extra, &cfg, err, sizeof err) == -1);
        CHECK(strstr(err, "sekret") == NULL && strstr(err, "hook.example") == NULL);
        if (i != 8) CHECK(strstr(err, "\"publish_hook\"") != NULL);
    }
}

static void test_a_publish_hook_that_is_too_long_is_refused(void) {
    relay_config_t cfg;
    char json[4096], path[2048], err[256] = "";
    repeat(path, 'q', 1100);
    snprintf(json, sizeof json, "{%s,\"publish_hook\":\"http://127.0.0.1/%s\"}", SIX_KEYS, path);
    CHECK(relay_config_parse(json, &cfg, err, sizeof err) == -1);
    CHECK(strstr(err, "\"publish_hook\"") != NULL);
    CHECK(strstr(err, "qqq") == NULL);
}

static int parse_hook(const char *url, relay_config_t *cfg) {
    char json[4096];
    snprintf(json, sizeof json, "{%s,\"publish_hook\":\"%s\"}", SIX_KEYS, url);
    return relay_config_parse(json, cfg, NULL, 0);
}

static void test_the_publish_hook_url(void) {
    relay_config_t cfg;
    const struct {
        const char *url, *host;
        int port;
        const char *path;
    } good[] = {
        {"http://127.0.0.1:9000/goryu/publish", "127.0.0.1", 9000, "/goryu/publish"},
        {"http://hook-1.my_net:65535/p?token=a:b@c", "hook-1.my_net", 65535, "/p?token=a:b@c"},
        {"http://hook/p", "hook", 80, "/p"},
        {"http://hook", "hook", 80, "/"},
        {"http://hook:9000", "hook", 9000, "/"},
        {"http://hook:0080/p", "hook", 80, "/p"},
        {"http://hook:9000?a=b", "hook", 9000, "/?a=b"},
    };
    for (size_t i = 0; i < sizeof good / sizeof good[0]; ++i) {
        CHECK(parse_hook(good[i].url, &cfg) == 0);
        CHECK_STR(cfg.hook_host, good[i].host);
        CHECK(cfg.hook_port == good[i].port);
        CHECK_STR(cfg.hook_path, good[i].path);
    }
    const char *bad[] = {
        "http://",
        "http://:9000/p",
        "https://hook/p",
        "hook:9000/p",
        "http://user@hook/p",
        "http://user:pw@hook:9000/p",
        "http://[::1]:9000/p",
        "http://hook:/p",
        "http://hook:0/p",
        "http://hook:65536/p",
        "http://hook:99999999999/p",
        "http://hook:80x/p",
        "http://hook:abc/p",
        "http://hook:1.5/p",
        "http://hook:-1/p",
        "http://hook:+80/p",
        "http://ho ok/p",
        /* anything that would end the request line early or start a header */
        "http://hook/p HTTP/1.1",
        "http://hook/p\r\nX-Evil: 1",
        "http://hook/p\tq",
        "http://hook/\xc3\xa9",
        "http://hook/p#fragment",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        CHECK(parse_hook(bad[i], &cfg) == -1);
    }
}

/* What does not fit is refused, not cut. */
static void test_the_publish_hook_url_length(void) {
    relay_config_t cfg;
    char url[1100] = "http://";
    repeat(url + 7, 'h', 255);
    CHECK(parse_hook(url, &cfg) == 0);
    CHECK_STR(cfg.hook_host, url + 7);
    repeat(url + 7, 'h', 256);
    CHECK(parse_hook(url, &cfg) == -1);

    /* the longest URL that is read, and the "/" it gets */
    snprintf(url, sizeof url, "http://hook?");
    repeat(url + 12, 'q', 1023 - 12);
    CHECK(parse_hook(url, &cfg) == 0);
    CHECK(cfg.hook_path[0] == '/');
    CHECK_STR(cfg.hook_path + 1, url + 11);
    repeat(url + 12, 'q', 1024 - 12);
    CHECK(parse_hook(url, &cfg) == -1);
}

/* ---- reader_port: serve instead of forward ---- */

#define SERVE_KEYS "\"input_host\":\"a\",\"input_port\":1,\"status_port\":3,\"passphrase\":\"\""

static void test_reader_port_replaces_the_output_keys(void) {
    relay_config_t cfg;
    char err[256] = "";
    CHECK(relay_config_parse("{" SERVE_KEYS ",\"reader_port\":10008}", &cfg, err, sizeof err) == 0);
    CHECK(cfg.reader_port == 10008);
    CHECK_STR(cfg.out_host, "");
    CHECK(cfg.out_port == 0);

    /* without it the relay forwards, as before */
    CHECK(parse_with("10081", "", &cfg, err, sizeof err) == 0);
    CHECK(cfg.reader_port == 0);
}

static void test_a_config_for_both_modes_or_neither_is_refused(void) {
    static const struct {
        const char *extra, *named, *also_named;
    } cases[] = {
        {",\"reader_port\":2,\"output_host\":\"b\",\"output_port\":4", "\"reader_port\"",
         "\"output_host\""},
        {",\"reader_port\":2,\"output_host\":\"b\"", "\"reader_port\"", "\"output_host\""},
        {",\"reader_port\":2,\"output_port\":4", "\"reader_port\"", "\"output_port\""},
        {",\"output_passphrase\":\"\",\"reader_port\":2", "\"reader_port\"",
         "\"output_passphrase\""},
        {"", "\"reader_port\"", "\"output_host\""},
        {",\"output_passphrase\":\"\"", "\"reader_port\"", "\"output_host\""},
        /* half of the forwarding keys: the other half is what is missing */
        {",\"output_host\":\"b\"", "\"output_port\"", ""},
        {",\"output_port\":4", "\"output_host\"", ""},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        char json[512], err[256] = "";
        relay_config_t cfg;
        snprintf(json, sizeof json, "{" SERVE_KEYS "%s}", cases[i].extra);
        CHECK(relay_config_parse(json, &cfg, err, sizeof err) == -1);
        CHECK(strstr(err, cases[i].named) != NULL);
        CHECK(strstr(err, cases[i].also_named) != NULL);
    }
}

static void test_reader_port_is_a_port_of_its_own(void) {
    static const char *bad[] = {"0",    "65536",   "-1", "\"10008\"",
                                "null", "10008.5", "1" /* the input's: both would bind it */};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        char json[512], err[256] = "";
        relay_config_t cfg;
        snprintf(json, sizeof json, "{" SERVE_KEYS ",\"reader_port\":%s}", bad[i]);
        CHECK(relay_config_parse(json, &cfg, err, sizeof err) == -1);
        CHECK(strstr(err, "\"reader_port\"") != NULL);
    }
}

/* ---- the file, and each side of the relay ---- */

#define FILE_KEYS                                                                                  \
    "\"input_host\":\"0.0.0.0\",\"input_port\":10081,\"output_host\":\"10.0.1.5\","                \
    "\"output_port\":10080,\"status_port\":9000"

static char g_config_path[64];

/* Writes a goryu.json with the given passphrase fields and returns its path. */
static const char *write_config(const char *passphrase_part, const char *extra) {
    snprintf(g_config_path, sizeof g_config_path, "/tmp/goryu-config-XXXXXX");
    int fd = mkstemp(g_config_path);
    FILE *f = fdopen(fd, "w");
    fprintf(f, "{" FILE_KEYS ",%s%s}\n", passphrase_part, extra);
    fclose(f);
    return g_config_path;
}

static int parse_file(const char *path, relay_config_t *o, char *err) {
    err[0] = '\0';
    return relay_config_load(path, o, err, 512);
}

static void test_a_config_file_gives_the_listener_and_the_downstream(void) {
    relay_config_t o;
    char err[512];
    const char *path = write_config("\"passphrase\":\"\"", "");
    CHECK(parse_file(path, &o, err) == 0);
    CHECK_STR(o.in_host, "0.0.0.0");
    CHECK(o.in_port == 10081);
    CHECK_STR(o.out_host, "10.0.1.5");
    CHECK(o.out_port == 10080);
    CHECK(o.status_port == 9000);
    /* the input is a listener that accepts groups, the output a caller */
    CHECK(o.in_srt.groupconnect && !o.out_srt.groupconnect);
    CHECK(o.in_srt.latency_ms == 240 && o.out_srt.latency_ms == 200);
    CHECK_STR(o.in_srt.passphrase, "");
    CHECK_STR(o.out_srt.passphrase, "");
    CHECK_STR(o.out_uri_redacted, "srt://10.0.1.5:10080?mode=caller&transtype=live&latency=200");
    CHECK(o.unknown_key_count == 0);
    remove(path);
}

static void test_the_passphrases_reach_their_own_side_only(void) {
    relay_config_t o;
    char err[512];
    const char *path = write_config("\"passphrase\":\"input-pass-123\"",
                                    ",\"output_passphrase\":\"output-pass-456\"");
    CHECK(parse_file(path, &o, err) == 0);
    CHECK_STR(o.in_srt.passphrase, "input-pass-123");
    CHECK_STR(o.out_srt.passphrase, "output-pass-456");
    /* what is logged at startup has neither */
    CHECK_STR(o.out_uri_redacted, "srt://10.0.1.5:10080?mode=caller&transtype=live&latency=200"
                                  "&passphrase=<redacted>&pbkeylen=16");
    remove(path);

    /* the output uses the input's passphrase unless output_passphrase says otherwise */
    path = write_config("\"passphrase\":\"input-pass-123\"", "");
    CHECK(parse_file(path, &o, err) == 0);
    CHECK_STR(o.out_srt.passphrase, "input-pass-123");
    remove(path);
    path = write_config("\"passphrase\":\"input-pass-123\"", ",\"output_passphrase\":\"\"");
    CHECK(parse_file(path, &o, err) == 0);
    CHECK_STR(o.in_srt.passphrase, "input-pass-123");
    CHECK_STR(o.out_srt.passphrase, "");
    remove(path);
}

static void test_unknown_keys_are_passed_on_for_a_warning(void) {
    relay_config_t o;
    char err[512];
    const char *path = write_config("\"passphrase\":\"\"", ",\"outpt_passphrase\":\"\",\"x\":1");
    CHECK(parse_file(path, &o, err) == 0);
    CHECK(o.unknown_key_count == 2);
    CHECK_STR(o.unknown_key, "outpt_passphrase");
    remove(path);
}

static void test_a_bad_config_file_is_refused_with_its_path_and_the_key(void) {
    relay_config_t o;
    char err[512];
    CHECK(parse_file("/nonexistent/goryu.json", &o, err) == -1);
    CHECK(strstr(err, "Bad config file /nonexistent/goryu.json: "));
    CHECK(strstr(err, "cannot read"));

    const char *path = write_config("\"passphrase\":\"short\"", "");
    CHECK(parse_file(path, &o, err) == -1);
    CHECK(strstr(err, "Bad config file "));
    CHECK(strstr(err, "\"passphrase\" must be"));
    CHECK(!strstr(err, "short")); /* the value itself is never in the message */
    remove(path);
}

/* A URI in the place of the config file was named in the "cannot read" line, passphrase and
 * all. */
static void test_a_uri_as_the_config_file_is_refused_and_not_shown(void) {
    relay_config_t o;
    char err[512];
    CHECK(parse_file("srt://127.0.0.1:10080?passphrase=placeholder-0123", &o, err) == -1);
    CHECK_STR(err, "Expected a config file, but got a URI");
}

static void test_the_publish_hook(void) {
    relay_config_t o;
    char err[512];
    const char *path = write_config(
        "\"passphrase\":\"\"", ",\"publish_hook\":\"http://10.0.1.9:9000/publish?token=sekret\"");
    CHECK(parse_file(path, &o, err) == 0);
    CHECK_STR(o.hook_host, "10.0.1.9");
    CHECK(o.hook_port == 9000);
    CHECK_STR(o.hook_path, "/publish?token=sekret");
    remove(path);

    path = write_config("\"passphrase\":\"\"", ",\"publish_hook\":\"\"");
    CHECK(parse_file(path, &o, err) == 0);
    CHECK_STR(o.hook_host, "");
    remove(path);

    path = write_config("\"passphrase\":\"\"",
                        ",\"publish_hook\":\"https://10.0.1.9/publish?token=sekret\"");
    CHECK(parse_file(path, &o, err) == -1);
    CHECK(strstr(err, "\"publish_hook\"") && !strstr(err, "sekret"));
    remove(path);
}

static void test_reader_port_serves_and_has_no_downstream(void) {
    relay_config_t o;
    char err[512];
    char path[] = "/tmp/goryu-config-XXXXXX";
    FILE *f = fdopen(mkstemp(path), "w");
    fprintf(f, "{\"input_host\":\"0.0.0.0\",\"input_port\":10081,\"status_port\":9000,"
               "\"passphrase\":\"input-pass-123\",\"reader_port\":10008,"
               "\"publish_hook\":\"http://10.0.1.9/ask\"}");
    fclose(f);
    CHECK(parse_file(path, &o, err) == 0);
    CHECK_STR(err, "");
    CHECK(o.reader_port == 10008);
    CHECK_STR(o.out_host, "");
    CHECK(o.out_port == 0);
    CHECK_STR(o.out_srt.passphrase, "");
    /* the rest of the config still counts */
    CHECK(o.in_port == 10081 && o.status_port == 9000);
    CHECK_STR(o.in_srt.passphrase, "input-pass-123");
    CHECK_STR(o.hook_host, "10.0.1.9");
    remove(path);

    const char *forward = write_config("\"passphrase\":\"\"", "");
    CHECK(parse_file(forward, &o, err) == 0);
    CHECK(o.reader_port == 0);
    remove(forward);
}

int main(void) {
    test_reader_port_replaces_the_output_keys();
    test_a_config_for_both_modes_or_neither_is_refused();
    test_reader_port_is_a_port_of_its_own();
    test_valid_config();
    test_pretty_printed_config();
    test_key_order_and_whitespace_do_not_matter();
    test_missing_keys_are_named();
    test_wrong_value_types();
    test_port_range_and_format();
    test_all_three_ports_are_checked();
    test_passphrase_length_boundaries();
    test_passphrase_error_message();
    test_passphrase_escapes();
    test_unterminated_string();
    test_host_length();
    test_empty_and_garbage();
    test_cfg_is_cleared_on_failure();
    test_a_value_can_be_a_key_name();
    test_duplicate_keys_are_refused();
    test_nested_values_are_refused();
    test_text_after_the_object_is_refused();
    test_syntax_errors_are_refused();
    test_unknown_keys_are_counted();
    test_syntax_errors_do_not_echo_the_file();
    test_relay_config_load();
    test_output_passphrase_defaults_to_the_input_passphrase();
    test_output_passphrase_can_be_empty_or_different();
    test_output_passphrase_is_not_confused_with_passphrase();
    test_output_passphrase_is_validated();
    test_output_passphrase_wrong_types_are_errors();
    test_publish_hook_is_optional_and_can_be_empty();
    test_a_bad_publish_hook_names_the_key_and_never_the_value();
    test_a_publish_hook_that_is_too_long_is_refused();
    test_the_publish_hook_url();
    test_the_publish_hook_url_length();
    test_passphrase_length_is_in_bytes();
    test_reader_port_serves_and_has_no_downstream();
    test_a_config_file_gives_the_listener_and_the_downstream();
    test_the_passphrases_reach_their_own_side_only();
    test_unknown_keys_are_passed_on_for_a_warning();
    test_a_bad_config_file_is_refused_with_its_path_and_the_key();
    test_a_uri_as_the_config_file_is_refused_and_not_shown();
    test_the_publish_hook();
    TEST_SUMMARY("relay_config");
}
