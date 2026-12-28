#!/usr/bin/env bash
# Build nx2-caps-hid-probe.nso with the shared ounce-devkit Docker image.
set -euo pipefail

PROJ="$(cd "$(dirname "$0")" && pwd)"
WS="$(cd "$PROJ/.." && pwd)"
IMAGE="${OUNCE_DEVKIT_IMAGE:-ounce-devkit}"
DOCKERFILE_DIR="${WS}/vendor/ounce-devkit"

if ! command -v docker >/dev/null 2>&1; then
  echo "build.sh: docker is required (official ounce-devkit path)." >&2
  exit 1
fi

DOCKER_BUILD_NETWORK="${DOCKER_BUILD_NETWORK:-host}"

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
  echo "Building Docker image '$IMAGE' from $DOCKERFILE_DIR ..."
  docker build --network="$DOCKER_BUILD_NETWORK" -t "$IMAGE" "$DOCKERFILE_DIR"
fi

echo "Building nx2-caps-hid-probe with $IMAGE ..."
docker run --rm \
  -v "$PROJ:/build/nx2-caps-hid-probe" \
  -w /build/nx2-caps-hid-probe \
  "$IMAGE" \
  make dist

echo
echo "Artifact: $PROJ/dist/nx2-caps-hid-probe.nso"
if [[ -f "$PROJ/dist/nx2-caps-hid-probe.nso" ]]; then
  ls -la "$PROJ/dist/nx2-caps-hid-probe.nso"
  sha256sum "$PROJ/dist/nx2-caps-hid-probe.nso"
fi
