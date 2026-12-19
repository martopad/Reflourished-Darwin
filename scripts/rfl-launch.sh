#!/bin/sh
# PvZ2 Reflourished on Linux: where the game's data lives and how the window starts.
#
#   rfl-launch.sh [apk]        the mod's APK (or TL_APK, or reflourished.apk in the data
#                              dir), then the 1.3 GB OBB is downloaded on first launch
#                              if it is not there yet
#
# The data dir is the app's own under XDG (flatpak and desktop mode agree on it); the
# APK is never carried by the release, so it comes from the player (the mod's official
# download) -- see README-linux.txt. A flatpak app has no argv at all, so the data-dir
# copy is how Discover-launched installs find it. TL_GAMESCOPE=1 wraps the window in
# gamescope for the Deck's 1280x800 panel; on a desktop it is not needed and stays off.
set -eu
DIR="$(cd "$(dirname "$0")" && pwd)"
DATA="${XDG_DATA_HOME:-$HOME/.local/share}/pvz2-reflourished-linux"
APK="${1:-${TL_APK:-}}"
if [ -z "$APK" ] && [ -f "$DATA/reflourished.apk" ]; then APK="$DATA/reflourished.apk"; fi
mkdir -p "$DATA"
if [ -z "$APK" ]; then
    echo "rfl-launch: no APK: pass the mod's APK as the first argument or set TL_APK" >&2
    echo "(the release carries no game code; see README-linux.txt)" >&2
    exit 2
fi
if [ ! -f "$APK" ]; then
    echo "rfl-launch: no such APK: $APK" >&2
    exit 2
fi
if [ "${TL_GAMESCOPE:-0}" = 1 ] && command -v gamescope >/dev/null 2>&1; then
    exec gamescope -w 1280 -h 800 -f -- "$DIR/rfl-linux-window" "$APK" "$DATA"
fi
exec "$DIR/rfl-linux-window" "$APK" "$DATA"