#include "parse_number.h"

int parse_number(const char *text, size_t len, int max) {
    if (len == 0) return -1;
    long long v = 0;
    for (size_t i = 0; i < len; ++i) {
        if (text[i] < '0' || text[i] > '9') return -1;
        v = v * 10 + (text[i] - '0');
        if (v > max) return -1;
    }
    return (int)v;
}
