#include "json_out.h"

#include "utf8.h"

static void write_escaped(FILE *f, const char *s, int keep_invalid) {
    while (*s) {
        unsigned char c = (unsigned char)*s;
        int len = utf8_char_len(s);
        switch (c) {
        case '\\':
            fputs("\\\\", f);
            break;
        case '"':
            fputs("\\\"", f);
            break;
        case '\n':
            fputs("\\n", f);
            break;
        case '\r':
            fputs("\\r", f);
            break;
        case '\t':
            fputs("\\t", f);
            break;
        default:
            if (c < 0x20) {
                fprintf(f, "\\u%04x", c);
            } else if (len == 0 && !keep_invalid) {
                fputs("\\ufffd", f);
            } else {
                fwrite(s, 1, len > 0 ? (size_t)len : 1, f);
            }
            break;
        }
        s += len > 0 ? len : 1;
    }
}

void json_write_escaped(FILE *f, const char *s) {
    write_escaped(f, s, 0);
}

/* Writes ,"<key>": (no leading comma for the first field in an object),
 * advancing *first. Callers write the value immediately after. Output is
 * compact (no pretty-printing) since nothing requires this JSON to be
 * human-formatted. */
void json_key(FILE *f, int *first, const char *key) {
    fprintf(f, "%s\"%s\":", *first ? "" : ",", key);
    *first = 0;
}

void json_bool(FILE *f, int *first, const char *key, int val) {
    json_key(f, first, key);
    fputs(val ? "true" : "false", f);
}

void json_str(FILE *f, int *first, const char *key, const char *val) {
    json_key(f, first, key);
    if (!val) {
        fputs("null", f);
        return;
    }
    fputc('"', f);
    json_write_escaped(f, val);
    fputc('"', f);
}

void json_str_bytes(FILE *f, int *first, const char *key, const char *val) {
    json_key(f, first, key);
    fputc('"', f);
    write_escaped(f, val, 1);
    fputc('"', f);
}

void json_ll(FILE *f, int *first, const char *key, long long val) {
    json_key(f, first, key);
    fprintf(f, "%lld", val);
}

void json_int(FILE *f, int *first, const char *key, int val) {
    json_key(f, first, key);
    fprintf(f, "%d", val);
}

void json_ll_opt(FILE *f, int *first, const char *key, int valid, long long val) {
    json_key(f, first, key);
    if (valid)
        fprintf(f, "%lld", val);
    else
        fputs("null", f);
}

void json_int_opt(FILE *f, int *first, const char *key, int valid, int val) {
    json_key(f, first, key);
    if (valid)
        fprintf(f, "%d", val);
    else
        fputs("null", f);
}

void json_dbl_opt(FILE *f, int *first, const char *key, int valid, double val) {
    json_key(f, first, key);
    if (valid)
        fprintf(f, "%.3f", val);
    else
        fputs("null", f);
}
