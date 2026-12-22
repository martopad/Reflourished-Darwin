# Releasing Linux x64

The Linux x64 release is cut by hand on the build machine — the GitHub Actions flow in
[RELEASING.md](RELEASING.md) covers iPhone, iPad, Mac and Windows, not Linux — and
`scripts/release-linux.sh` is its single entry point: compat build, the three
artifacts, the floor gates, the checksums. This note is the process: what ships,
the glibc floor and why, the commands, the verification gates and the publishing
path. The Deck's hardware profile lives in [TARGET_STEAM_DECK.md](TARGET_STEAM_DECK.md).

## The artifacts

All under `out/linux-old` (or `$RFL_OUT`), named after the game version
(`data/game-1.5.0.json`), plus `SHA256SUMS` covering the three:

| File | What it is |
|---|---|
| `PvZ2-Reflourished-<game>-Linux-x64.tar.gz` (+ `.sha256sums`) | `rfl-linux-window`, `rfl-linux-driver`, `rfl-launch.sh`, desktop entry, icon, `README-linux.txt` |
| `PvZ2-Reflourished-<game>-Linux-x64-x86_64.AppImage` | the two binaries, the launcher, the desktop entry, the icon and `libSDL2-2.0.so.0` bundled from the compat environment (AppRun puts it first on the library path); no README |
| `PvZ2-Reflourished-<game>-Linux-x64.flatpak` | the two binaries, the launcher, the desktop entry and the icon over `org.freedesktop.Platform` 26.08 — no README, no bundled SDL2 (the runtime's); `flatpak/io.github.martopad.reflourished-darwin.yml` |

**No game code ships.** The 1.3 GB OBB downloads from the mod's link on first
launch and is checked (size + sha256 from `data/game-1.5.0.json`) before the game
starts (`husk-obb-linux.c`); the APK comes from the player, passed to the launcher
as argv, `TL_APK`, `reflourished.apk` in the data dir (the flatpak way — a flatpak
app gets no argv), or the download the launcher refuses without. Wayland, EGL and
glibc stay the system's in the AppImage: bundling them is what would cross the
floor below.

## The glibc floor and the compat builder

Release binaries must reference **no GLIBC symbol newer than 2.36** — the oldest
glibc the supported targets carry (the Deck generation; see the floor note in
TARGET_STEAM_DECK.md). A binary built on a newer distro can happen to avoid newer
symbols and happen to run; that luck is not a release. So the release binaries are
built against Debian bookworm (glibc 2.36) in a container the main box rebuilds
reproducibly:

- `runtime/linux/compat/bookworm.Containerfile` — `debian:bookworm-slim` +
  `clang-19` (bookworm's own repo; the default clang-14 cannot compile ScarletNX's
  C++23) + the `-dev` packages the link line and includes need + `patch` and `make`
  (ScarletNX's bundled yyjson/OpenSSL builds) + `file` and `squashfs-tools`
  (appimagetool). cmake 3.31.6 comes from the version-pinned official tarball:
  bookworm main has only 3.25.1, bookworm-backports' 3.31.6 currently drags in a
  trixie-built `libcurl4` that collides with bookworm's curl, and apt.kitware.com
  publishes no bookworm dist.
- `scripts/build-linux-compat.sh` — builds/reuses the image (`localhost/pvz2-compat-bookworm:1`),
  `podman run --rm` with the repo bind-mounted, `RFL_OUT=out/linux-old`,
  `TL_LINUX_CC`/`TL_SNX_CC`/`TL_SNX_CXX` = clang-19/clang++-19, builds both hosts;
  `--fresh` for from-scratch. Rootless podman maps the outputs to the invoking
  user; the script chowns anything foreign-owned anyway.

The binaries that come out of it are the ones all three artifacts package.

## Cutting a release

    scripts/release-linux.sh              # build + package + gate + checksum
    scripts/release-linux.sh --skip-build # package what is already in RFL_OUT
    RFL_SMOKE_APK=<apk> RFL_SMOKE_DATA=<data-dir> scripts/release-linux.sh --smoke

The individual steps, for when one of them is the thing being fixed (the packagers
default to the release tree `out/linux-old`, like the compat builder; for the dev
tree pass `RFL_OUT=out/linux` explicitly):

    scripts/build-linux-compat.sh                                   # compat build
    RFL_OUT=$PWD/out/linux-old scripts/package-linux.sh out/linux-old
    podman run --rm -v "$PWD:$PWD" -w "$PWD" -e RFL_OUT="$PWD/out/linux-old" \
        localhost/pvz2-compat-bookworm:1 bash scripts/package-appimage.sh "$PWD/out/linux-old"
    RFL_OUT=$PWD/out/linux-old scripts/package-flatpak.sh out/linux-old

Every script coerces `RFL_OUT` to an absolute path at entry — a relative value once
resolved against the compat container's cwd and wrote a stray `runtime/linux/out/`
while the gates checked the real tree.

The AppImage step runs **inside the compat container** on purpose: `package-appimage.sh`
takes `libSDL2-2.0.so.0` from the system (via `pkg-config`'s libdir), and the
build machine's own SDL2 carries that machine's glibc ceiling, not the floor's.
Inside the container it bundles bookworm's real SDL2 (2.26.x) — not `sdl2-compat`,
which would drag `libxkbcommon`/`libdecor` requirements along (the Arch trap in
TARGET_STEAM_DECK.md). appimagetool runs as the container's root with
`--appimage-extract-and-run` (no FUSE needed).

## Verification gates

A release is not cut until all of these pass. `release-linux.sh` runs the ceilings
gate (1) automatically for every release and the boot gate (2) only under
`--smoke`; the flatpak boot check (3) is manual:

1. **Ceilings** — `objdump -T <bin> | grep -oE 'GLIBC_[0-9.]+' | sort -Vu | tail -1`
   is ≤ `2.36` for `rfl-linux-window`, `rfl-linux-driver` and the AppImage's
   bundled `libSDL2-2.0.so.0`.
2. **Boot** — the headless driver from the packaged tree, fresh data dir with the
   verified OBB hardlinked under `sdcard/Android/obb/com.ea.game.pvz2_rfl/`,
   reaches `driver: done. started=1` with frames on disk:

        ./rfl-linux-driver "<apk>" <fresh-data-dir> <frames-dir>

   (a display is not needed; `TL_FRAME_DIR` dumps frames for the window host).
3. **Flatpak** — `flatpak install --user <bundle>`, the APK and OBB placed in
   `~/.var/app/io.github.martopad.reflourished-darwin/data/pvz2-reflourished-linux/`,
   `flatpak run io.github.martopad.reflourished-darwin` boots (the manifest's
   `--share=network` is what lets the OBB verify inside the sandbox).

Checksums: `out/linux-old/SHA256SUMS` (the tarball also carries its own
`.sha256sums`).

## Publishing

Self-hosted for now: a GitHub Release on the fork (tag `v<VERSION>-linux-x64` —
the bare `v<VERSION>` belongs to upstream's releases, so the Linux tag carries
the suffix) with the three artifacts, `SHA256SUMS` and the release notes in the
style of RELEASING.md. The Flatpak bundle is installed from the release page
(`flatpak install --user <file>`), or added once as the remote below and
installed/updated from it; a Flathub submission would need the app rebuilt from
source modules instead of the staged-binary manifest — a later step, deferred by
the maintainer, as is the self-hosted-vs-Flathub decision itself.

**The flatpak app-id is `io.github.martopad.reflourished-darwin`, and it is frozen.**
The sandbox keeps player data under `~/.var/app/<app-id>/data/pvz2-reflourished-linux`,
so changing the app-id after a release would orphan every save — the id is only
free to change while nothing has shipped under the old one, which is why the rename
from `io.github.oenderg.*` (upstream's, matching the iOS/Mac bundle ids) happened
before the first release. The martopad namespace is this fork's own: a Flathub
submission may never happen, and upstream may not want to own the Linux id. The
iOS/Mac ids are governed by AGENTS.md and are not touched by any of this.

## The flatpak remote

The fork's own OSTree remote: the `martopad/flatpak-remote` GitHub repo, its
main-branch root served by GitHub Pages at
`https://martopad.github.io/flatpak-remote/`. The remote is generic on
purpose — one OSTree repo can carry many apps, and `flatpak update`
refreshes everything installed from it — so it is kept like an overlay repo,
not tied to this one app. The players' side — the `.flatpakrepo` file at the
repo root carries the public key, so the add verifies from the file (a bare
URL add has no key to verify with):

    curl -Lso /tmp/rfl.flatpakrepo https://martopad.github.io/flatpak-remote/flatpak-remote.flatpakrepo
    flatpak --user remote-add --if-not-exists rfl --from /tmp/rfl.flatpakrepo
    flatpak --user install -y rfl io.github.martopad.reflourished-darwin

On a machine whose flatpak keyring import misbehaves, the standalone armored
key at the repo root is the alternative:

    curl -Lso /tmp/rfl-pubkey.asc https://martopad.github.io/flatpak-remote/rfl-pubkey.asc
    flatpak --user remote-add --if-not-exists rfl --gpg-import=/tmp/rfl-pubkey.asc https://martopad.github.io/flatpak-remote/

Both the commit and the summary are GPG-signed (ed25519, key "Reflourished
Linux Flatpak Remote"; the private half lives in the build machine's keyring
only, never in the repo) — flatpak's gpg-verify refuses unsigned commits, so
the remote cuts both signatures. The public half ships at the repo root twice:
inside `flatpak-remote.flatpakrepo` (`GPGKey=`, base64 of the binary export) for
a file-based `remote-add --from`, and standalone as `rfl-pubkey.asc` for the
`--gpg-import` fallback.

Cutting one is `scripts/release-flatpak-remote.sh <checkout-dir>`: it
packages the current `RFL_OUT` build into a durable repo under
`out/flatpak-remote/` (the same build the release bundles carry), signs the
exported commit and the summary (`--generate-static-deltas --gpg-sign` —
flatpak's gpg-verify refuses unsigned commits), rsyncs it into
a checkout of `martopad/flatpak-remote` (`.git`, `state/`, `tmp/` and ostree's
transient `.lock` are excluded from the delete), rewrites
`flatpak-remote.flatpakrepo` + `rfl-pubkey.asc`, commits and
pushes. Pages serves the new summary as it lands; installed players pick the
new commit up with `flatpak --user update`. The script re-cuts the bundle in
`RFL_OUT` on its way (a fresh export, new bytes) and regenerates `SHA256SUMS`
right after it, so the sums always describe the final artifacts — upload them
as they are; they no longer go stale the moment this script runs. The key
defaults to the one named "Reflourished Linux Flatpak Remote" in the local
keyring (`RFL_FP_REMOTE_KEY`
overrides); a public-only keyring is refused up front, because signing needs
the private half and the remote must never go out unsigned.

## Traps learned

- **appimagetool**: needs root or FUSE; in the compat container it runs as root with
  `--appimage-extract-and-run`. Slim images lack `file`, which appimagetool requires.
- **Host SDL2 ceiling**: the build machine's SDL2 is newer-glibc than the floor;
  only the container's may be bundled.
- **flatpak-builder**: wants `org.freedesktop.Sdk` *and* `org.freedesktop.Platform`
  at the manifest's `runtime-version` installed (`flatpak install --user`), and its
  bwrap refuses sources under a bind-mounted `/home` — `package-flatpak.sh` builds
  from tmp dirs for that reason (inside a container, `HOME` on tmp as well).
- **podman ownership**: rootless podman writes outputs as the invoking user; a
  rootful run leaves subuid-owned files that block `rm -rf` (the helper chowns).
- **The OBB**: a local copy is not necessarily *the* OBB — check size and sha256
  against `data/game-1.5.0.json` (the workspace copy once turned out to be a
  different build); `TL_PVZ2_OBB_URLS` overrides the download source.
- **emerge** takes no `-y`; `yes | sudo emerge --autounmask-continue <pkg>` is the
  non-interactive form (how `dev-util/flatpak-builder` got installed).

## Parked: a non-deterministic startup segfault

Parked by the maintainer, evidence kept so it is not re-derived: a layout-dependent
crash in the compat binary, first present, same instruction page offset in both
crash logs right after the first `egl: swap` line, fault addresses differing
(`nil` in the flatpak sandbox, one outside it). The same binary later ran clean
5/5 outside the sandbox, clean in the flatpak, and clean 3/3 after a rebuild;
`setarch -R` (ASLR off) ran clean too. `TL_DIRECT` is a compile-time address, so
the strlcpy-dlsym hypothesis is dead; gdb stalls the JIT; valgrind cannot read the
DWARF5 the JIT needs. Memory pressure was not confirmed. A crash-handler diagnostic
was tried and reverted. If a release ever ships a binary that crashes at startup,
this is the first thread to pull.

## What stays open

- The Flathub submission decision — the self-hosted path is now concrete: the
  bundle from the release page, plus the `martopad/flatpak-remote` remote
  (above) for updates. Flathub would still need a source-module manifest.
- Deck UX verification only: controller path, PipeWire audio ear-check,
  suspend/resume lifecycle, flatpak-under-Steam display access (gamescope socket).