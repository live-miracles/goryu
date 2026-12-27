#!/usr/bin/env bash
set -euo pipefail

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
# The libsrt tag is pinned once, in the Dockerfile; SRT_TAG overrides it for one build.
SRT_TAG="${SRT_TAG:-$(sed -n 's/^ARG SRT_TAG=//p' "$REPO_DIR/scripts/goryu.Dockerfile")}"
IMAGE_TAG="goryu-dev:${SRT_TAG}"
# IMAGE_TAG is shared by every checkout on this machine, so a build in another worktree can
# move it before the binary is copied out (seen: one worktree tested another's binary). The
# binary is extracted through a tag only this run uses; IMAGE_TAG is for the test tools,
# which need just its libsrt. An image ID would not do: with Docker's containerd store an
# image is gone once its last tag moves.
BUILD_TAG="goryu-dev:build-$$"
CONTAINER_NAME="goryu-dev-$$"
OUT_BIN="${GORYU_PATH:-$REPO_DIR/objs/goryu}"
OUT_LIB_DIR="${GORYU_LIB_DIR:-$REPO_DIR/objs/lib}"
SOURCE_SHA="$(bash "$REPO_DIR/scripts/source-sha.sh" src scripts/goryu.Dockerfile)"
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

if ! command -v docker >/dev/null 2>&1; then
    echo "ERROR: Docker is required to build goryu locally." >&2
    exit 1
fi

mkdir -p "$(dirname "$OUT_BIN")" "$OUT_LIB_DIR"

STAGE="$(mktemp -d)"
cleanup() {
    rm -rf "$STAGE"
    docker rm -f "$CONTAINER_NAME" >/dev/null 2>&1 || true
    docker image rm "$BUILD_TAG" >/dev/null 2>&1 || true
}
trap cleanup EXIT

echo "[relay-build] building Docker image $IMAGE_TAG version=$RELAY_VERSION"
# SRT_COMMIT defaults to the pin in the Dockerfile; set it together with SRT_TAG
# to build another libsrt version.
srt_commit_args=()
if [[ -n "${SRT_COMMIT:-}" ]]; then
    srt_commit_args=(--build-arg "SRT_COMMIT=$SRT_COMMIT")
fi
docker build \
    --build-arg "SRT_TAG=$SRT_TAG" \
    "${srt_commit_args[@]}" \
    --build-arg "RELAY_VERSION=$RELAY_VERSION" \
    --build-arg "RELAY_SOURCE_SHA=$SOURCE_SHA" \
    --label "goryu.dockerfile=$(bash "$REPO_DIR/scripts/source-sha.sh" scripts/goryu.Dockerfile)" \
    -t "$IMAGE_TAG" \
    -t "$BUILD_TAG" \
    -f "$REPO_DIR/scripts/goryu.Dockerfile" \
    "$REPO_DIR"

echo "[relay-build] extracting relay package"
docker create --name "$CONTAINER_NAME" "$BUILD_TAG" >/dev/null
docker cp "$CONTAINER_NAME:/package/." - | tar -C "$STAGE" -x

install -m 755 "$STAGE/bin/goryu" "$OUT_BIN"
install -d -m 755 "$OUT_LIB_DIR"
if [[ -d "$STAGE/lib" ]]; then
    install -m 755 "$STAGE"/lib/* "$OUT_LIB_DIR"/
fi

echo "$SOURCE_SHA" >"$OUT_BIN.sha" # scripts/test-e2e.sh warns when it is out of date

echo "Built relay: $OUT_BIN"
