#!/bin/bash
# The Linux x64 release: one entry point from the compat build to the checksums.
#
#   scripts/release-linux.sh [--skip-build] [--smoke]
#
# Produces under out/linux-old (or RFL_OUT) — see docs/RELEASE-LINUX.md for what
# each artifact carries and why the floor exists:
#   PvZ2-Reflourished-<game>-Linux-x64.tar.gz (+ .sha256sums)
#   PvZ2-Reflourished-<game>-Linux-x64-x86_64.AppImage
#   PvZ2-Reflourished-<game>-Linux-x64.flatpak
#   SHA256SUMS (the three above)
#
# Flags:
#   --skip-build   package the binaries already in RFL_OUT; no compat build
#   --smoke        after packaging, boot the game headlessly from the packaged
#                  tarball. Needs RFL_SMOKE_APK (the player's APK) plus either
#                  RFL_SMOKE_DATA (a data dir holding a verified OBB) or
#                  RFL_SMOKE_OBB (the OBB itself, hardlinked into a fresh dir).
#
# The release carries no game code: the OBB downloads and verifies itself on
# first launch (husk-obb-linux.c) and the APK comes from the player. This script
# reads no game files beyond the optional smoke run.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/scripts/app-version.sh"
# RFL_OUT must be absolute before anything consumes it: the compat build and the
# AppImage step run in a container with its own cwd, and a relative value resolved
# there once wrote a stray runtime/linux/out/ while the gates here checked stale
# binaries. realpath -m because the directory may not exist yet.
if [ -n "${RFL_OUT:-}" ]; then
    RFL_OUT="$(realpath -m "$RFL_OUT")"
    export RFL_OUT
    echo "release: RFL_OUT=$RFL_OUT (absolute)"
fi
OUT="${RFL_OUT:-$ROOT/out/linux-old}"
NAME="PvZ2-Reflourished-${GAME_VERSION}-Linux-x64"
IMG="${RFL_COMPAT_IMAGE:-localhost/pvz2-compat-bookworm:1}"
CF="$ROOT/runtime/linux/compat/bookworm.Containerfile"
FLOOR=2.36   # the release floor: no GLIBC symbol newer than this (docs/RELEASE-LINUX.md)

SKIP=0; SMOKE=0
for a in "$@"; do
    case "$a" in
        --skip-build) SKIP=1 ;;
        --smoke)      SMOKE=1 ;;
        *) echo "usage: $0 [--skip-build] [--smoke]" >&2; exit 2 ;;
    esac
done

# The floor gate: the highest GLIBC version tag a file references must be <= FLOOR.
# An empty ceiling (no GLIBC symbols at all) passes; anything above fails the release.
ceiling() { objdump -T "$1" | grep -oE 'GLIBC_[0-9.]+' | sed 's/GLIBC_//' | sort -Vu | tail -1 || true; }
gate() {
    local c; c="$(ceiling "$1")"
    if [ -n "$c" ] && [ "$(printf '%s\n%s\n' "$FLOOR" "$c" | sort -V | tail -1)" != "$FLOOR" ]; then
        echo "release: FAIL $1 ceiling GLIBC_$c > floor $FLOOR" >&2; exit 1
    fi
    echo "release: gate OK $(basename "$1")${c:+ ceiling GLIBC_$c <= $FLOOR}"
}

# 1. The compat build: bookworm (glibc 2.36) + clang-19 in podman, into RFL_OUT.
[ "$SKIP" = 1 ] || "$ROOT/scripts/build-linux-compat.sh"
gate "$OUT/rfl-linux-window"; gate "$OUT/rfl-linux-driver"

# 2. The tarball.
RFL_OUT="$OUT" "$ROOT/scripts/package-linux.sh" "$OUT"

# 3. The AppImage, packaged inside the compat container: the bundled libSDL2 must
#    be the bookworm one — a host SDL2 can carry a glibc ceiling above the floor
#    (the main box's does), and bookworm ships the real SDL2, not sdl2-compat.
podman image exists "$IMG" || podman build -t "$IMG" -f "$CF" "$(dirname "$CF")"
podman run --rm -v "$ROOT:$ROOT" -w "$ROOT" -e RFL_OUT="$OUT" "$IMG" \
    bash scripts/package-appimage.sh "$OUT"
# A rootful podman run would leave root-owned appdir/tool output behind, blocking
# the host-side extract/checksum steps below; rootless maps to the invoking user
# and this never fires (same guard as build-linux-compat.sh).
foreign="$(find "$OUT" ! -user "$(id -un)" -print -quit)"
if [ -n "$foreign" ]; then
    echo "release: fixing ownership ($foreign)" >&2
    sudo chown -R "$(id -u):$(id -g)" "$OUT"
fi
EX="$(mktemp -d)"
( cd "$EX" && "$OUT/$NAME-x86_64.AppImage" --appimage-extract > /dev/null )
gate "$EX/squashfs-root/usr/lib/libSDL2-2.0.so.0"
gate "$EX/squashfs-root/usr/bin/rfl-linux-window"
rm -rf "$EX"

# 4. The Flatpak bundle (flatpak-builder; the manifest stages flatpak/_src from RFL_OUT).
RFL_OUT="$OUT" "$ROOT/scripts/package-flatpak.sh" "$OUT"

# 5. Checksums for the three artifacts.
( cd "$OUT" && sha256sum "$NAME.tar.gz" "$NAME-x86_64.AppImage" "$NAME.flatpak" > SHA256SUMS )

echo
echo "release: $NAME"
( cd "$OUT" && ls -l "$NAME.tar.gz" "$NAME-x86_64.AppImage" "$NAME.flatpak" SHA256SUMS | awk '{printf "  %10s  %s\n", $5, $9}' )
( cd "$OUT" && cat SHA256SUMS | sed 's/  /  /' )

# 6. Optional smoke: the packaged tarball's driver boots the game from the given
#    data (started=1 is the gate; the driver exits 0 only then).
if [ "$SMOKE" = 1 ]; then
    APK="${RFL_SMOKE_APK:-}"; DATA="${RFL_SMOKE_DATA:-}"; OBB="${RFL_SMOKE_OBB:-}"
    [ -n "$APK" ] || { echo "release: --smoke needs RFL_SMOKE_APK" >&2; exit 2; }
    SMOKE_DIR="$OUT/smoke"; rm -rf "$SMOKE_DIR"; mkdir -p "$SMOKE_DIR/frames"
    tar -xzf "$OUT/$NAME.tar.gz" -C "$SMOKE_DIR"
    if [ -n "$DATA" ]; then
        SD="$DATA"
    else
        [ -n "$OBB" ] || { echo "release: --smoke needs RFL_SMOKE_DATA or RFL_SMOKE_OBB" >&2; exit 2; }
        SD="$SMOKE_DIR/data"; mkdir -p "$SD/sdcard/Android/obb/com.ea.game.pvz2_rfl"
        ln -f "$OBB" "$SD/sdcard/Android/obb/com.ea.game.pvz2_rfl/" 2>/dev/null \
            || cp "$OBB" "$SD/sdcard/Android/obb/com.ea.game.pvz2_rfl/"
    fi
    timeout 400 "$SMOKE_DIR/$NAME/rfl-linux-driver" "$APK" "$SD" "$SMOKE_DIR/frames" \
        > "$SMOKE_DIR/smoke.log" 2>&1
    tail -2 "$SMOKE_DIR/smoke.log"
    grep -q 'done. started=1' "$SMOKE_DIR/smoke.log" \
        || { echo "release: FAIL smoke did not reach started=1 ($SMOKE_DIR/smoke.log)" >&2; exit 1; }
    echo "release: smoke OK (started=1, log $SMOKE_DIR/smoke.log)"
fi