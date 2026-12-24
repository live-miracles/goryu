#ifndef PARSE_NUMBER_H
#define PARSE_NUMBER_H

#include <stddef.h>

/* The number that the first len bytes of text are, or -1 unless they are all digits, at
 * least one, and the number is at most max. For text from outside, instead of atoi, which
 * reads "abc" as 0 and "10x" as 10. */
int parse_number(const char *text, size_t len, int max);

#endif
