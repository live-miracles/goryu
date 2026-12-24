#ifndef LOG_H
#define LOG_H

/* Prefixes the line with a local-time, millisecond timestamp and writes it to
 * stderr in one write, with every control character but the final newline written
 * as '?', so a value a caller chose (a streamid) cannot forge a line. Logs are private
 * and unredacted, but never pass a passphrase: use redact_srt_uri() for any URI. */
void relay_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
