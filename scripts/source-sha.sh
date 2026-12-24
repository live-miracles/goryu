#!/usr/bin/env bash
# Prints one checksum over files or directories of this repo (paths relative to its root), to
# tell what a program in objs/ was built from. File times cannot: `cp -r` gives an old binary
# a new one, and a copied checkout then tested with an old bonded caller.
set -euo pipefail
cd "$(dirname "$0")/.."
find "$@" -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | cut -d' ' -f1
