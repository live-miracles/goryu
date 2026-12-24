#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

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
 * so every control character except the final newline is written as '?'. The line goes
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
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)line[i];
        if ((c < 0x20 && !(c == '\n' && i == len - 1)) || c == 0x7f) line[i] = '?';
    }
    fwrite(line, 1, len, stderr);
}
