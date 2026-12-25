#!/usr/bin/env bash
set -euo pipefail

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${OUT_DIR:-$REPO_DIR/build}"
OUT_TGZ="$OUT_DIR/goryu-linux-x86_64.tar.gz"
STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT

VERSION_FILE="$REPO_DIR/VERSION"
if [[ ! -f "$VERSION_FILE" ]]; then
    echo "ERROR: VERSION file not found: $VERSION_FILE" >&2
    exit 1
fi
RELAY_VERSION="$(tr -d '\r\n' < "$VERSION_FILE")"
if [[ -z "$RELAY_VERSION" ]]; then
    echo "ERROR: VERSION file is empty: $VERSION_FILE" >&2
    exit 1
fi

mkdir -p "$OUT_DIR"

echo "Building relay release version: $RELAY_VERSION"
GORYU_PATH="$STAGE/bin/goryu" \
GORYU_LIB_DIR="$STAGE/lib" \
    bash "$REPO_DIR/scripts/build-local.sh"

rm -f "$STAGE/bin/goryu.sha" # build-local.sh's own note of what it built
tar -C "$STAGE" -czf "$OUT_TGZ" bin lib

# Relative file name, so users can run `sha256sum --check checksums.sha256`.
(cd "$OUT_DIR" && sha256sum "$(basename "$OUT_TGZ")" > checksums.sha256)

echo "Asset: $OUT_TGZ"
echo "SHA256:"
cat "$OUT_DIR/checksums.sha256"
