/* Turning the config file into what the relay runs with (src/relay_options.c), and how a bad
 * one is refused. No libsrt and no logging: a problem is a message, so it can be checked. */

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

static int parse_file(const char *path, relay_options_t *o, char *err) {
    err[0] = '\0';
    return read_relay_options(path, o, err, 512);
}

static void test_a_config_file_gives_the_listener_and_the_downstream(void) {
    relay_options_t o;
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
    relay_options_t o;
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
    relay_options_t o;
    char err[512];
    const char *path = write_config("\"passphrase\":\"\"", ",\"outpt_passphrase\":\"\",\"x\":1");
    CHECK(parse_file(path, &o, err) == 0);
    CHECK(o.unknown_key_count == 2);
    CHECK_STR(o.unknown_key, "outpt_passphrase");
    remove(path);
}

static void test_a_bad_config_file_is_refused_with_its_path_and_the_key(void) {
    relay_options_t o;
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
    relay_options_t o;
    char err[512];
    CHECK(parse_file("srt://127.0.0.1:10080?passphrase=placeholder-0123", &o, err) == -1);
    CHECK_STR(err, "Expected a config file, but got a URI");
}

static void test_the_publish_hook(void) {
    relay_options_t o;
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
    relay_options_t o;
    char err[512];
    char path[] = "/tmp/goryu-options-XXXXXX";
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
    test_reader_port_serves_and_has_no_downstream();
    test_a_config_file_gives_the_listener_and_the_downstream();
    test_the_passphrases_reach_their_own_side_only();
    test_unknown_keys_are_passed_on_for_a_warning();
    test_a_bad_config_file_is_refused_with_its_path_and_the_key();
    test_a_uri_as_the_config_file_is_refused_and_not_shown();
    test_the_publish_hook();
    TEST_SUMMARY("relay_options");
}
