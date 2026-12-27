#!/usr/bin/env bash
# Lints src/ with the compiler that builds the release: more warnings than the build turns on, and
# gcc's static analyzer (leaks, use after free, null pointers), all of them errors. Runs in the
# image that scripts/build-local.sh makes, which has libsrt's headers. Takes about 3 s.
# Exits 2 if that image is missing.
set -euo pipefail

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="goryu-dev:${SRT_TAG:-$(sed -n 's/^ARG SRT_TAG=//p' "$REPO_DIR/scripts/goryu.Dockerfile")}"
docker image inspect "$IMAGE" >/dev/null 2>&1 ||
    { echo "ERROR: image $IMAGE is missing: run scripts/build-local.sh" >&2; exit 2; }

docker run --rm --network none -v "$REPO_DIR/src:/lint/src:ro" -w /lint "$IMAGE" sh -c '
    printf "%s\n" src/*.c | xargs -P "$(nproc)" -I{} \
        gcc -O2 -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 \
        -Wno-format-nonliteral -Wundef -Wpointer-arith -Wwrite-strings -Wvla -fanalyzer -Werror \
        -DRELAY_VERSION=\"lint\" $(pkg-config --cflags srt) -c {} -o /dev/null'
