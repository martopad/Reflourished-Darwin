#!/bin/sh
# The main-box compat build: the release binaries (glibc ceiling 2.36) built in a
# debian:bookworm-slim container with clang-19 — the toolchain the Deck's pvz2-old
# used (docs/TARGET_STEAM_DECK.md). The repo is bind-mounted, the artifacts land in
# RFL_OUT (default out/linux-old), and nothing outside the container is touched.
#
#   scripts/build-linux-compat.sh           incremental (reuses RFL_OUT/obj)
#   scripts/build-linux-compat.sh --fresh   drop obj/, scarletnx/ and the binaries first
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# RFL_OUT must be absolute: the container runs with -w runtime/linux, so a relative
# value resolves against that cwd, not this script's. realpath -m because the
# directory may not exist yet.
if [ -n "${RFL_OUT:-}" ]; then
    RFL_OUT="$(realpath -m "$RFL_OUT")"
    export RFL_OUT
fi
OUT="${RFL_OUT:-$ROOT/out/linux-old}"
IMAGE="${RFL_COMPAT_IMAGE:-localhost/pvz2-compat-bookworm:1}"
CF="$ROOT/runtime/linux/compat/bookworm.Containerfile"

if [ "${1:-}" = --fresh ]; then
    rm -rf "$OUT/obj" "$OUT/scarletnx" "$OUT/rfl-linux-window" "$OUT/rfl-linux-driver"
fi
mkdir -p "$OUT"

podman image exists "$IMAGE" || podman build -t "$IMAGE" -f "$CF" "$(dirname "$CF")"

podman run --rm \
    -v "$ROOT:$ROOT" -w "$ROOT/runtime/linux" \
    -e HOME=/tmp -e RFL_OUT="$OUT" \
    -e TL_LINUX_CC=clang-19 -e TL_SNX_CC=clang-19 -e TL_SNX_CXX=clang++-19 \
    "$IMAGE" \
    sh -c './build-linux.sh window && ./build-linux.sh driver'

# Rootless podman maps the container's root to the invoking user, so the outputs come
# out owned by us; if anything is foreign-owned anyway (a rootful run), take it back.
foreign="$(find "$OUT" ! -user "$(id -un)" -print -quit)"
if [ -n "$foreign" ]; then
    echo "build-linux-compat: fixing ownership ($foreign)" >&2
    sudo chown -R "$(id -u):$(id -g)" "$OUT"
fi
ls -l "$OUT/rfl-linux-window" "$OUT/rfl-linux-driver"