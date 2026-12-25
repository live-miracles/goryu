#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "utf8.h"

/* The longest line written; a longer one is cut and still ends with its newline. The
 * longest streamid Goryu keeps is 1023 bytes, so no line it writes comes near it. */
#define LOG_LINE_MAX 4096

/* Prefixes every log line with a local-time, millisecond-precision timestamp
 * (matching SRS's "[2014-05-27 19:21:27.276]" convention) so log output can
 * be correlated during troubleshooting without relying on the process
 * supervisor to stamp it.
 *
 * A line can carry text the caller of the relay chose: the streamid, from anyone who
 * can connect. A newline in it would end the line and start one that looks like the
 * relay's own, and an escape sequence would reach whoever reads the log on a terminal,
 * so every control character except the final newline is written as '?', and so is a byte that
 * is not UTF-8: journalctl shows a line with either as "[NNB blob data]", which would hide the
 * peer of a refused caller. The line goes
 * out in one write, so lines from two threads do not interleave. */
void relay_logf(const char *fmt, ...) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm_buf;
    localtime_r(&ts.tv_sec, &tm_buf);
    char time_buf[32];
    strftime(time_buf, sizeof time_buf, "%Y-%m-%d %H:%M:%S", &tm_buf);

    char line[LOG_LINE_MAX];
    int prefix = snprintf(line, sizeof line, "[%s.%03ld] ", time_buf, ts.tv_nsec / 1000000);
    va_list ap;
    va_start(ap, fmt);
    int body = vsnprintf(line + prefix, sizeof line - (size_t)prefix, fmt, ap);
    va_end(ap);

    size_t len = (size_t)prefix + (body > 0 ? (size_t)body : 0);
    if (len > sizeof line - 1) {
        len = sizeof line - 1;
        line[len - 1] = '\n';
    }
    line[len] = '\0';
    for (size_t i = 0; i < len;) {
        const unsigned char *c = (const unsigned char *)&line[i];
        int char_len = utf8_char_len(&line[i]);
        int control = (c[0] < 0x20 && !(c[0] == '\n' && i == len - 1)) || c[0] == 0x7f ||
                      (char_len == 2 && c[0] == 0xc2 && c[1] < 0xa0); /* U+0080 to U+009F */
        size_t step = char_len > 0 ? (size_t)char_len : 1;
        if (control || char_len == 0) memset(&line[i], '?', step);
        i += step;
    }
    fwrite(line, 1, len, stderr);
}
