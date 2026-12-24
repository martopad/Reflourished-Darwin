#!/bin/bash
# One test run of the Linux window build on a fresh copy of a test save, with its log and frames in a folder of its own.
#
#   runtime/linux/debug/run.sh [--show] NAME [VARIABLE=value ...]
#
#   runtime/linux/debug/run.sh events TL_EVENTS_PROBE=1 TL_PVZ2_TAP='wait:3; 44,44; wait:4; 950,35; wait:2; quit'
#
# Results: $RFL_DEBUG_RUNS/NAME with run.log, frame-*.bmp and data/ (the save as the game left it). A NAME is used once.
# The game runs in an invisible KWin, so nothing appears on the desktop and nobody's focus or clicks get in the way;
# --show uses the real desktop. The invisible one draws in software: right for logs and pictures, not for speed or for
# faults of a graphics driver.
#
#   RFL_DEBUG_SAVE   the save to copy: a data folder with sdcard/ in it (required)
#   RFL_APK          the game's APK (required)
#   RFL_OBB          the game's OBB (default: the one in the installed Flatpak's data folder)
#   RFL_DEBUG_RUNS   where the runs go (default ~/.cache/rfl-debug; not /tmp, which is small and lost on a reboot)
#   RFL_SECONDS      stop the game after this long (default 60)
set -euo pipefail
REPO="$(cd "$(dirname "$0")/../../.." && pwd)"
die() { echo "run.sh: $*" >&2; exit 2; }
[ -f "$REPO/../debug-tools/env.sh" ] && . "$REPO/../debug-tools/env.sh"   # this machine's paths, if someone wrote them down

show=
[ "${1:-}" = --show ] && { show=1; shift; }
name="${1:-}"; [ -n "$name" ] || die "which name? (see the top of this file)"
shift
case "$name" in */*|.*) die "a plain name, please, not '$name'" ;; esac
: "${RFL_DEBUG_SAVE:?the save to copy}" "${RFL_APK:?the APK}"
OBB_NAME=main.675.com.ea.game.pvz2_rfl.obb
OBB_DIR=sdcard/Android/obb/com.ea.game.pvz2_rfl
OBB="${RFL_OBB:-$HOME/.var/app/io.github.martopad.reflourished-darwin/data/pvz2-reflourished-linux/$OBB_DIR/$OBB_NAME}"
BIN="$REPO/out/linux/rfl-linux-window"
[ -x "$BIN" ] || die "no $BIN: runtime/linux/build-linux.sh window"
[ -f "$RFL_APK" ] || die "no APK at $RFL_APK"
[ -f "$OBB" ] || die "no OBB at $OBB"
[ -d "$RFL_DEBUG_SAVE/sdcard" ] || die "$RFL_DEBUG_SAVE is not a data folder"

RUN="${RFL_DEBUG_RUNS:-$HOME/.cache/rfl-debug}/$name"; DATA="$RUN/data"
[ ! -e "$RUN" ] || die "$RUN exists: take another name, so that every run starts from the same save"
mkdir -p "$DATA"
# everything but the game files, which are linked: the copy stays small and the originals are never written
tar -C "$RFL_DEBUG_SAVE" --exclude=./reflourished.apk --exclude=./translated --exclude="./$OBB_DIR/*.obb" -cf - . | tar -C "$DATA" -xf -
mkdir -p "$DATA/translated" "$DATA/$OBB_DIR"
ln -s "$(realpath "$RFL_APK")" "$DATA/reflourished.apk"
ln -s "$(realpath "$OBB")" "$DATA/$OBB_DIR/$OBB_NAME"

run=(env TL_AUDIO_MUTE=1 TL_PVZ2_CDN=live TL_PVZ2_OPEN_URL=log TL_FRAME_DIR="$RUN" TL_FRAME_EVERY=60 "$@"
     timeout -k 5 "${RFL_SECONDS:-60}" "$BIN" "$RFL_APK" "$DATA")
if [ -z "$show" ] && command -v kwin_wayland >/dev/null && command -v dbus-run-session >/dev/null; then
    # KWin takes one program without arguments, and a session bus of its own keeps it away from the desktop's KWin
    { echo '#!/bin/bash'; printf 'exec'; printf ' %q' "${run[@]}"; printf ' > %q 2>&1\n' "$RUN/run.log"; } > "$RUN/run-inside.sh"
    chmod +x "$RUN/run-inside.sh"
    env -u DISPLAY -u WAYLAND_DISPLAY SDL_AUDIODRIVER=dummy timeout -k 5 $((${RFL_SECONDS:-60} + 15)) dbus-run-session -- \
        kwin_wayland --virtual --width 1748 --height 804 --no-lockscreen --socket "rfl-debug-$$" \
        --exit-with-session "$RUN/run-inside.sh" > "$RUN/kwin.log" 2>&1 || true
else
    "${run[@]}" > "$RUN/run.log" 2>&1 || true
fi
grep -a -E 'window geometry|started=1|CRASH|quitting' "$RUN/run.log" | cut -c1-160 | awk '!seen[substr($0, 12, 40)]++' || true
[ "$(grep -a -c 'quitting' "$RUN/run.log")" -gt 0 ] || echo "run.sh: the game did not quit by itself (crash, or no 'quit' in TL_PVZ2_TAP)"
echo "$RUN"
