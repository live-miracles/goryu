#!/usr/bin/env bash
# The part of "never commit a secret" (AGENTS.md) that a script can tell: goryu.json has no
# passphrase, and no file has an IPv4 address that is not a placeholder. It cannot recognise
# a stream key, a passphrase or a customer's hostname, so still read the diff.
#
# Looks at tracked and new files, not at ignored ones.
set -euo pipefail
cd "$(dirname "$0")/.."

status=0
if ! grep -qE '"passphrase"[[:space:]]*:[[:space:]]*""' goryu.json; then
    echo "ERROR: goryu.json must keep \"passphrase\": \"\"" >&2
    status=1
fi

# Loopback, any, 10.0.x.x, the ranges reserved for documentation (RFC 5737), and 1.2.3.4.
allowed='127\.[0-9.]+|0\.0\.0\.0|10\.0\.[0-9.]+|192\.0\.2\.[0-9]+|198\.51\.100\.[0-9]+|203\.0\.113\.[0-9]+|1\.2\.3\.4'
rc=0
found="$(git grep --untracked -nIoE '\b([0-9]{1,3}\.){3}[0-9]{1,3}\b')" || rc=$?
((rc <= 1)) || { echo "ERROR: git grep failed" >&2; exit 2; } # 1 is no match
found="$(grep -vE ":($allowed)\$" <<<"$found" || true)"
if [[ -n "$found" ]]; then
    echo "ERROR: not a placeholder address (use 10.0.1.20 or 203.0.113.5, say):" >&2
    printf '%s\n' "$found" >&2
    status=1
fi
exit $status
