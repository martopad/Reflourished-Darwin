#!/bin/bash
# Package the Linux x64 release: one tarball with the two binaries, the launcher, the
# desktop entry and the icon. No game code ships: the 1.3 GB OBB downloads and verifies
# itself on first launch (husk-obb-linux.c), and the APK comes from the player, the way
# the iOS/Mac/Windows slim builds take theirs.
#   scripts/package-linux.sh <out-dir>
set -euo pipefail
[ "$#" = 1 ] || { echo "usage: $0 <out-dir>" >&2; exit 2; }
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/scripts/app-version.sh"
# RFL_OUT must be absolute before it is used: a relative value resolves against
# whatever cwd the packager happens to run from, not the release tree.
if [ -n "${RFL_OUT:-}" ]; then
    RFL_OUT="$(realpath -m "$RFL_OUT")"
    export RFL_OUT
fi
OUT="${RFL_OUT:-$ROOT/out/linux-old}"
BIN="$OUT/rfl-linux-window"
[ -f "$BIN" ] || { echo "no binary: build first (runtime/linux/build-linux.sh window)" >&2; exit 2; }
NAME="PvZ2-Reflourished-${GAME_VERSION}-Linux-x64"
PKG="$OUT/$NAME"

rm -rf "$PKG"
mkdir -p "$PKG"
cp "$BIN" "$OUT/rfl-linux-driver" "$PKG/"
cp "$ROOT/scripts/rfl-launch.sh" "$PKG/"
cp "$ROOT/scripts/rfl-linux.desktop" "$PKG/rfl-linux.desktop"
cp "$ROOT/docs/banner/icon.png" "$PKG/rfl.png"
chmod +x "$PKG/rfl-launch.sh" "$PKG/rfl-linux-window" "$PKG/rfl-linux-driver"

cat > "$PKG/README-linux.txt" <<EOF
PvZ2 Reflourished, Linux x64 ($APP_VERSION, game $GAME_VERSION)

Run:  ./rfl-launch.sh /path/to/PvZ2-Reflourished-<version>.apk
      (or set TL_APK; the desktop entry and the Steam non-Steam shortcut can
      pass it the same way). The release carries no game code: on first
      launch the 1.3 GB OBB downloads from the mod's link and is checked
      (size + sha256) before the game starts.

Data: \${XDG_DATA_HOME:-~/.local/share}/pvz2-reflourished-linux

Libraries: libSDL2-2.0.so.0, libwayland-egl.so.1, libwayland-client.so.0,
libz, libm, libc, libffi, libcurl (SteamOS and current distros have them;
EGL/GLESv2 are dlopened at runtime).

Deck: TL_GAMESCOPE=1 ./rfl-launch.sh <apk> wraps the window in gamescope
(1280x800, fullscreen) for the handheld panel.

Overrides: TL_PVZ2_OBB_URLS (space-separated links) points the OBB download
elsewhere; TL_JNI_TRACE=1 traces the guest's Java calls.
EOF

mkdir -p "$OUT"
tar -czf "$OUT/$NAME.tar.gz" -C "$OUT" "$NAME"
( cd "$OUT" && sha256sum "$NAME.tar.gz" > "$NAME.tar.gz.sha256sums" )
rm -rf "$PKG"
echo "packaged $OUT/$NAME.tar.gz (+ .sha256sums)"