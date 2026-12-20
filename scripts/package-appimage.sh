#!/bin/bash
# Package the AppImage: one file for the distros outside SteamOS. The bundle carries the
# two binaries, the launcher, the desktop entry, the icon and libSDL2-2.0.so.0 (the one
# soname not guaranteed on every desktop); wayland, EGL and glibc stay the system's, the
# way a bundling that crosses them would break the glibc floor.
#   scripts/package-appimage.sh <out-dir>
# appimagetool itself is an AppImage, and neither this machine's bare SteamOS nor the
# build container has FUSE, so it runs as --appimage-extract-and-run.
set -euo pipefail
[ "$#" = 1 ] || { echo "usage: $0 <out-dir>" >&2; exit 2; }
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/scripts/app-version.sh"
OUT="$1"; mkdir -p "$OUT"
# RFL_OUT must be absolute before it is used (this script runs inside the compat
# container, whose cwd is the repo root — see release-linux.sh's note).
if [ -n "${RFL_OUT:-}" ]; then
    RFL_OUT="$(realpath -m "$RFL_OUT")"
    export RFL_OUT
fi
COMPAT="${RFL_OUT:-$ROOT/out/linux-old}"
TOOL="$COMPAT/tools/appimagetool-x86_64.AppImage"
if [ ! -x "$TOOL" ]; then
    mkdir -p "$(dirname "$TOOL")"
    curl -sL -o "$TOOL" https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage
    chmod +x "$TOOL"
fi

NAME="PvZ2-Reflourished-${GAME_VERSION}-Linux-x64"
APPDIR="$OUT/appdir"
rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin" "$APPDIR/usr/lib"
cp "$COMPAT/rfl-linux-window" "$COMPAT/rfl-linux-driver" "$APPDIR/usr/bin/"
cp "$ROOT/scripts/rfl-launch.sh" "$APPDIR/usr/bin/"
chmod +x "$APPDIR/usr/bin/"*
cp "$ROOT/scripts/rfl-linux.desktop" "$APPDIR/rfl-linux.desktop"
cp "$ROOT/docs/banner/icon.png" "$APPDIR/rfl.png"
cp /usr/lib/libSDL2-2.0.so.0* "$APPDIR/usr/lib/" 2>/dev/null || \
    cp "$(pkg-config --variable=libdir sdl2)/libSDL2-2.0.so.0"* "$APPDIR/usr/lib/"

cat > "$APPDIR/AppRun" <<'EOF'
#!/bin/sh
# The AppImage's entry: the bundled SDL2 first on the library path, then the launcher.
set -eu
DIR="$(cd "$(dirname "$0")" && pwd)"
LD_LIBRARY_PATH="$DIR/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export LD_LIBRARY_PATH
exec "$DIR/usr/bin/rfl-launch.sh" "$@"
EOF
chmod +x "$APPDIR/AppRun"

ARCH=x86_64 "$TOOL" --appimage-extract-and-run "$APPDIR" "$OUT/$NAME-x86_64.AppImage"
echo "packaged $OUT/$NAME-x86_64.AppImage"