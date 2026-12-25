#ifndef UTF8_H
#define UTF8_H

/* The length of the UTF-8 character that `s` begins with, or 0 when its bytes are not one: a
 * stray or missing continuation byte, an overlong form, a surrogate or a value above U+10FFFF.
 * Reads no further than a terminating NUL. */
static inline int utf8_char_len(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    if (p[0] < 0x80) return 1;
    int len = p[0] >= 0xc2 && p[0] <= 0xdf ? 2 : (p[0] & 0xf0) == 0xe0 ? 3 : 4;
    if (p[0] < 0xc2 || p[0] > 0xf4) return 0;
    for (int i = 1; i < len; ++i)
        if ((p[i] & 0xc0) != 0x80) return 0;
    if ((p[0] == 0xe0 && p[1] < 0xa0) || (p[0] == 0xed && p[1] > 0x9f) ||
        (p[0] == 0xf0 && p[1] < 0x90) || (p[0] == 0xf4 && p[1] > 0x8f))
        return 0;
    return len;
}

#endif
