#!/bin/sh
# Fetch ScarletNX at the pinned commit, apply the repository's scarletnx.patch (runtime/linux/scarletnx.patch: the
# Windows patch minus its two Windows-only hunks -- the cache-key change and the MXCSR guard -- so the per-entry
# STMXCSR stays, which SysV's caller-saved MXCSR needs) and build
# its recompiler library natively on Linux:
#
#   runtime/linux/build-scarletnx.sh <folder>
#
# <folder> becomes the checkout (a nested repository with only that commit); the libraries land
# in <folder>/build/lib, where build-linux.sh links them from. Run again, it keeps the checkout
# and lets the build rebuild only what changed. Linux is ScarletNX's first-class platform, so
# the configuration is its own: SNX_BUILD_GNUABI=ON (the Windows-cross script hardcodes it
# OFF), the recompiler library as the target, no other front ends, no tests.
set -e
H="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$H/../.." && pwd)"
DIR="${1:?usage: build-scarletnx.sh <folder>}"
PIN=c2057750a376efca3f983cdadb2c5ad6b060ab1f
URL=https://github.com/scarletnx/ScarletNX.git
PATCH="$REPO/runtime/linux/scarletnx.patch"

if [ ! -d "$DIR/.git" ] || [ "$(git -C "$DIR" rev-parse HEAD 2>/dev/null)" != "$PIN" ]; then
    rm -rf "$DIR"
    mkdir -p "$DIR"
    git -C "$DIR" init -q
    git -C "$DIR" remote add origin "$URL"
    git -C "$DIR" fetch -q --depth 1 origin "$PIN"
    git -C "$DIR" checkout -q FETCH_HEAD
fi
got="$(git -C "$DIR" rev-parse HEAD)"
[ "$got" = "$PIN" ] || { echo "build-scarletnx: HEAD is $got, expected $PIN" >&2; exit 1; }
if git -C "$DIR" apply --check "$PATCH" 2>/dev/null; then
    git -C "$DIR" apply "$PATCH"
elif ! git -C "$DIR" apply --check --reverse "$PATCH" 2>/dev/null; then
    echo "build-scarletnx: $PATCH does not apply to $PIN" >&2
    exit 1
fi

# shellcheck disable=SC2086
cmake -S "$DIR" -B "$DIR/build/lib" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG" -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG" \
    -DCMAKE_C_COMPILER="${TL_SNX_CC:-clang}" -DCMAKE_CXX_COMPILER="${TL_SNX_CXX:-clang++}" \
    -DSNX_TOOLS_ONLY=ON -DBUILD_TESTING=OFF -DSNX_BUILD_TESTING=OFF \
    -DSNX_BUILD_NX=OFF -DSNX_BUILD_GUI=OFF -DSNX_BUILD_ANDROID=OFF -DSNX_BUILD_3DS=OFF \
    -DSNX_BUILD_VITA=OFF -DSNX_BUILD_AGB=OFF -DSNX_BUILD_NDS=OFF -DSNX_BUILD_GNUABI=ON
cmake --build "$DIR/build/lib" --target scarletnx-recompiler
echo "build-scarletnx: $PIN with scarletnx.patch in $DIR/build/lib/src/gnuabi/gnuabi-recompiler"