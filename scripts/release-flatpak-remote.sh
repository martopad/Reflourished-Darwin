#!/bin/bash
# Publish the flatpak remote for the current build: the same flatpak package-flatpak.sh
# makes, exported to a durable repo instead of tmp, GPG-signed, and pushed into the
# checkout of martopad/flatpak-remote — GitHub Pages serves that root, so the push is
# the release. The remote stays generic on purpose: one OSTree repo can carry many
# apps and `flatpak update` refreshes everything installed from it (docs/RELEASE-LINUX.md).
#
#   scripts/release-flatpak-remote.sh <checkout-dir>
#
# Env:
#   RFL_OUT            release tree with the built binaries (default out/linux-old)
#   RFL_FP_REMOTE_WORK durable scratch for the build + exported repo (default out/flatpak-remote)
#   RFL_FP_REMOTE_KEY  GPG key id/fpr for the summary signature (default: the local key
#                      named "Reflourished Linux Flatpak Remote"). Signing happens here
#                      only — the private half never leaves this machine's keyring.
#   RFL_FP_REMOTE_URL  public remote URL (default the Pages URL of martopad/flatpak-remote)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/scripts/app-version.sh"
[ "$#" = 1 ] || { echo "usage: $0 <checkout-dir>" >&2; exit 2; }
CHECKOUT="$1"
# RFL_OUT must be absolute before it is used (a relative value resolves against
# whatever cwd the script ran from — see release-linux.sh's note).
if [ -n "${RFL_OUT:-}" ]; then
    RFL_OUT="$(realpath -m "$RFL_OUT")"
    export RFL_OUT
fi
OUT="${RFL_OUT:-$ROOT/out/linux-old}"
NAME="PvZ2-Reflourished-${GAME_VERSION}-Linux-x64"
WORK="${RFL_FP_REMOTE_WORK:-$ROOT/out/flatpak-remote}"
URL="${RFL_FP_REMOTE_URL:-https://martopad.github.io/flatpak-remote/}"
KEY="${RFL_FP_REMOTE_KEY:-$(gpg --list-keys --with-colons "Reflourished Linux Flatpak Remote" 2>/dev/null | awk -F: '/^pub/{print $5; exit}')}"
[ -n "$KEY" ] || { echo "release-flatpak-remote: no key named 'Reflourished Linux Flatpak Remote' in the keyring (set RFL_FP_REMOTE_KEY)" >&2; exit 2; }
# Signing needs the private half; a public-only keyring would fail halfway through.
gpg --list-secret-keys "$KEY" >/dev/null 2>&1 \
    || { echo "release-flatpak-remote: $KEY has no private half in this keyring" >&2; exit 2; }

# 1. The build, exported durably and commit-signed: package-flatpak.sh's RFL_FP_BUILD/
#    RFL_FP_REPO keep the build tree and the exported repo past the run (and re-cut the
#    bundle too). RFL_FP_GPG_SIGN signs the commit — flatpak's gpg-verify refuses
#    unsigned commits, so the commit and the summary must both carry the signature.
RFL_OUT="$OUT" RFL_FP_BUILD="$WORK/build" RFL_FP_REPO="$WORK/repo" RFL_FP_GPG_SIGN="$KEY" \
    "$ROOT/scripts/package-flatpak.sh" "$OUT"

# The re-cut above replaced the .flatpak that release-linux.sh's SHA256SUMS describes,
# so regenerate the sums right here — same files, same order, same format as
# release-linux.sh — and they describe the final artifacts whenever the release is
# uploaded. Siblings that are not there (a flatpak-only run against a bare compat
# tree) are left out rather than failing the run.
SUMFILES=()
for f in "$NAME.tar.gz" "$NAME-x86_64.AppImage" "$NAME.flatpak"; do
    if [ -f "$OUT/$f" ]; then SUMFILES+=("$f"); fi
done
if [ "${#SUMFILES[@]}" -gt 0 ]; then
    ( cd "$OUT" && sha256sum "${SUMFILES[@]}" > SHA256SUMS )
    echo "release-flatpak-remote: SHA256SUMS regenerated in $OUT (${#SUMFILES[@]} artifacts)"
fi

# 2. Sign the summary. Static deltas on: the remote serves plain HTTP, and deltas are
#    what make updates small. summary.sig must exist — an unsigned push would make
#    every gpg-verifying client reject the remote.
flatpak build-update-repo --generate-static-deltas --gpg-sign="$KEY" "$WORK/repo"
[ -f "$WORK/repo/summary.sig" ] \
    || { echo "release-flatpak-remote: FAIL no summary.sig after signing" >&2; exit 1; }

# 3. Sync into the checkout. --delete keeps stale deltas and refs out of the served
#    tree; the excludes protect .git and the repo's local-only dirs (state/, tmp/)
#    from it — rsync's --delete does not touch excluded paths — and .lock, ostree's
#    transient lock, which is never part of the published tree.
rsync -a --delete --exclude '.git/' --exclude 'state/' --exclude 'tmp/' --exclude '.lock' "$WORK/repo/" "$CHECKOUT/"

# 4. The file-based add: the .flatpakrepo at the repo root carries the public key
#    (GPGKey=) so `remote-add --from` verifies without a separate key import. The
#    value is base64 of the BINARY export, unquoted, exactly as Flathub's own
#    .flatpakrepo carries it: flatpak base64-decodes the field straight into the
#    keyring, so an ASCII-armored block -- even with newlines escaped -- decodes to
#    nothing importable and the add dies with "GPG: Unable to export keys:
#    GPGME: No data". Verified against dl.flathub.org's file on the same box.
KEY_B64="$(gpg --export "$KEY" | base64 -w0)"
{
    echo "[Flatpak Repo]"
    echo "Title=PvZ2 Reflourished (Linux x64)"
    echo "Url=$URL"
    echo "Description=PvZ2: Reflourished running natively on Linux x64. Self-hosted OSTree remote for the fork's flatpak; the release carries no game data (the APK comes from the player, the 1.3 GB OBB downloads on first launch)."
    echo "Homepage=https://github.com/martopad/Reflourished-Darwin"
    printf 'GPGKey=%s\n' "$KEY_B64"
} > "$CHECKOUT/flatpak-remote.flatpakrepo"

# The standalone armored key next to it: the docs' --gpg-import fallback needs a
# file a player can point at, and the GPGKey= field inside the .flatpakrepo is
# base64 of the binary export -- not something gpg or flatpak --gpg-import reads.
gpg --armor --export "$KEY" > "$CHECKOUT/rfl-pubkey.asc"

# 5. Commit and push. Never force: this repo's history is the audit trail of what
#    the remote served, and Pages serves whatever main says the moment it lands.
REFS="$(ostree --repo="$WORK/repo" refs)"
REF_NAME="$(printf '%s\n' "$REFS" | awk '/^app\//{print $1; exit}')"
[ -n "$REF_NAME" ] || { echo "release-flatpak-remote: FAIL no app ref in $WORK/repo" >&2; exit 1; }
REF_COMMIT="$(ostree --repo="$WORK/repo" rev-parse "$REF_NAME")"
cd "$CHECKOUT"
git add -A
if git diff --cached --quiet; then
    echo "release-flatpak-remote: nothing to commit ($REF_NAME already served)"
    exit 0
fi
git commit -q -m "sync: $REF_NAME @ ${REF_COMMIT:0:8}"
git push
echo "release-flatpak-remote: pushed $(git rev-parse --short HEAD) — $URL"