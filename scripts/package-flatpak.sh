#!/bin/bash
# Package the Flatpak: stage the built binaries and launcher, build against the freedesktop
# runtime, then bundle a .flatpak the player installs with `flatpak install --user`.
#   scripts/package-flatpak.sh <out-dir>
# The manifest's sources are a staged dir on purpose: this is the self-hosted path (a
# bundle on GitHub Releases, installable on the Deck and visible in Discover once added as
# a remote or installed by file). A Flathub submission needs the same app built from
# source modules instead -- a later step, not this one.
set -euo pipefail
[ "$#" = 1 ] || { echo "usage: $0 <out-dir>" >&2; exit 2; }
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/scripts/app-version.sh"
OUT="$1"; mkdir -p "$OUT"
SRC="$ROOT/flatpak/_src"
# RFL_OUT must be absolute before it is used (a relative value once resolved inside
# a container's cwd and wrote a stray tree — see release-linux.sh's note).
if [ -n "${RFL_OUT:-}" ]; then
    RFL_OUT="$(realpath -m "$RFL_OUT")"
    export RFL_OUT
fi
COMPAT="${RFL_OUT:-$ROOT/out/linux-old}"
rm -rf "$SRC"
mkdir -p "$SRC"
cp "$COMPAT/rfl-linux-window" "$COMPAT/rfl-linux-driver" "$SRC/"
cp "$ROOT/scripts/rfl-launch.sh" "$SRC/"
cp "$ROOT/scripts/rfl-linux.desktop" "$SRC/"
cp "$ROOT/docs/banner/icon.png" "$SRC/icon.png"
# Staged beside the desktop file and icon: the manifest's dir source picks it up and
# installs it to /app/share/metainfo, where appstream-compose reads it to fill the
# remote's appstream branch -- without it the store catalogue stays empty.
cp "$ROOT/flatpak/io.github.martopad.reflourished-darwin.metainfo.xml" "$SRC/"

# The scratch build tree goes to tmp, not next to the bundle: flatpak-builder's bwrap
# refused the bind-mounted /home path on the container build (the repo and the bundle
# below stay under out/). RFL_FP_BUILD/RFL_FP_REPO override both with durable dirs:
# scripts/release-flatpak-remote.sh needs the exported repo to outlive this run so it
# can sign and push it -- the remote release is the same build, exported on purpose.
BUILD="${RFL_FP_BUILD:-$(mktemp -d "${TMPDIR:-/tmp}/flatpak-build-XXXXXX")}"
REPO="${RFL_FP_REPO:-$(mktemp -d "${TMPDIR:-/tmp}/flatpak-repo-XXXXXX")}"
mkdir -p "$BUILD" "$REPO"
# RFL_FP_GPG_SIGN signs the exported commit: flatpak's gpg-verify refuses unsigned
# commits, so a signed remote needs the commit signed here and the summary signed
# after (release-flatpak-remote.sh does both; the bundle-only path leaves it empty).
SIGN_ARGS=()
[ -n "${RFL_FP_GPG_SIGN:-}" ] && SIGN_ARGS=(--gpg-sign="$RFL_FP_GPG_SIGN")
# --disable-rofiles-fuse: the read-only overlay flatpak-builder likes to use is bindfs,
# which needs /dev/fuse; the container build has none.
# Run from the build dir's parent: flatpak-builder keeps its state dir in the CWD and
# insists it shares a filesystem with the build dir -- true for the tmp default (as
# before) and for a durable RFL_FP_BUILD under out/. On the pvz2-build container, run
# the script itself with HOME on tmp (HOME=/tmp/fphome): bwrap inside flatpak-builder
# refuses every source under the bind-mounted /home, the flatpak cache among them.
( cd "$(dirname "$BUILD")" && flatpak-builder "${SIGN_ARGS[@]}" --repo="$REPO" --force-clean --disable-rofiles-fuse "$BUILD" \
    "$ROOT/flatpak/io.github.martopad.reflourished-darwin.yml" )
# The bundle's name must be the manifest's app-id: a bundle names the app it carries,
# and `flatpak install` refuses a mismatch. The martopad namespace is this fork's own
# (see the manifest's why-comment: changing it later would orphan players' saves).
flatpak build-bundle "$REPO" "$OUT/PvZ2-Reflourished-${GAME_VERSION}-Linux-x64.flatpak" \
    io.github.martopad.reflourished-darwin
echo "packaged $OUT/PvZ2-Reflourished-${GAME_VERSION}-Linux-x64.flatpak"