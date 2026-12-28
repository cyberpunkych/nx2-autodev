#!/usr/bin/env bash
# Remove build outputs for nx2-caps-hid-probe.
set -euo pipefail

PROJ="$(cd "$(dirname "$0")" && pwd)"
IMAGE="${OUNCE_DEVKIT_IMAGE:-ounce-devkit}"

if command -v docker >/dev/null 2>&1 && docker image inspect "$IMAGE" >/dev/null 2>&1; then
  docker run --rm \
    -v "$PROJ:/build/nx2-caps-hid-probe" \
    -w /build/nx2-caps-hid-probe \
    "$IMAGE" \
    make clean
else
  rm -rf "$PROJ/build" "$PROJ/nx2-caps-hid-probe.nso" "$PROJ/nx2-caps-hid-probe.elf"
fi

rm -f "$PROJ/dist/nx2-caps-hid-probe.nso"
rm -rf "$PROJ/dist/sdcard"
echo "Clean complete."
