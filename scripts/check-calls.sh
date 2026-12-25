#!/usr/bin/env bash
# Calls that CODING_STANDARDS.md bans from src/: the atoi family (it reads "abc" as 0), and
# perror or a direct write to stderr (use relay_logf). log.c writes the log to stderr, and
# the usage text goes there too. A line that starts as a comment is skipped.
#
# check-calls.sh [dir]   dir defaults to src/
set -euo pipefail
cd "${1:-"$(dirname "$0")/../src"}"

shopt -s nullglob
files=(*.c *.h)
((${#files[@]})) || { echo "ERROR: no C files in $PWD" >&2; exit 2; }

awk '
    function report(what) { printf "ERROR: %s: %s\n", what, where; bad = 1 }
    # A write to stderr is judged with the line after it, where the usage text starts.
    function settle(next_line) {
        if (pending && next_line !~ /"Usage: /) report("writes to stderr, use relay_logf")
        pending = 0
    }
    FNR == 1 { settle("") }
    { settle($0) }
    # "* text" goes on with a comment; "*port = ..." is code.
    /^[ \t]*(\/\*|\*[ \t\/]|\*$|\/\/)/ { next }
    { where = FILENAME ":" FNR ": " $0 }
    /(^|[^A-Za-z0-9_])(atoi|atol|atoll|atof)[ \t]*\(/ { report("reads \"abc\" as 0, use a checked parser") }
    /(^|[^A-Za-z0-9_])perror[ \t]*\(/ { report("use relay_logf") }
    FILENAME != "log.c" && /(^|[^A-Za-z0-9_])(stderr|STDERR_FILENO)([^A-Za-z0-9_]|$)/ { pending = 1 }
    END { settle(""); exit bad }
' "${files[@]}" >&2
