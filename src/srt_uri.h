#ifndef SRT_URI_H
#define SRT_URI_H

#include <stddef.h>

#include "srt_settings.h"

/* The SRT URIs of the two-URI command line: srt://host:port?options. */

/* Reads one into its host, port and options, each checked; an option that is not given is not
 * given in s, which the caller has zeroed. `which` is "input" or "output", for the message.
 *
 * Returns 0, or -1 with a one-line reason in err. The reason names an option, never its value,
 * and never shows the URI: where a passphrase ends in one that is malformed is a guess. */
int read_srt_uri(const char *uri, const char *which, char *host, size_t host_sz, int *port,
                 srt_settings_t *s, char *err, size_t err_sz);

/* The two below take any text, a URI that read_srt_uri refuses included. */

/* Copies uri to out with the value of any "passphrase" parameter replaced by
 * "<redacted>", so a URI can be logged. Truncates to out_sz like snprintf. */
void redact_srt_uri(const char *uri, char *out, size_t out_sz);

/* Overwrites, in place, every byte of the value of any "passphrase" parameter in uri
 * with '*'. For the command line: the process's arguments are readable by every local
 * user (ps, /proc/<pid>/cmdline), so the two-URI form scrubs its passphrase once it has
 * been read. */
void scrub_uri_passphrase(char *uri);

#endif
