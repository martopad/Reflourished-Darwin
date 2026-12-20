# Targeting the Steam Deck

The Linux port runs on the Steam Deck as it stands: the Deck is x86-64 Linux, the same ABI
every amd64 box shares, and nothing in `runtime/linux/` is Deck-specific. What the Deck adds
is a hardware and session profile the port had never met before — a Wayland-only session on
an AMD GPU — and the first place its native path could actually be exercised. This note is
the profile: the machine, the build environment that lives on it, how to build and verify,
and what a binary needs to run on bare SteamOS.

## The machine and its session

SteamOS 3.9.8 on the VanGogh APU: an AMD GPU served by Mesa (radeonsi/radv), a Wayland
session (`XDG_SESSION_TYPE=wayland`, kwin_wayland compositor) with XWayland alongside as
`DISPLAY=:0`. `/dev/dri` carries `card0` and `renderD128`.

The old development box (Gentoo, NVIDIA) could never take the native path: its log shows the
Wayland EGL probe failing and falling back to X11. On the Deck the probe succeeds and the
window is Wayland — `window is Wayland (wl_display …, native …)` in the host log — with
Mesa EGL 1.5 doing the rendering. Everything verified below runs on that path.

## The build environment

The toolchain lives in a distrobox container, `pvz2-build` (Arch image), because bare
SteamOS has runtime libraries but no compiler, no headers and no pkg-config. Enter it with

    distrobox enter pvz2-build

not with `podman exec`: distrobox forwards the session environment (`WAYLAND_DISPLAY`,
`XDG_RUNTIME_DIR`) and `/dev/dri`, which is what lets `eglInitialize` succeed inside. A bare
`podman exec` has neither, so anything that touches EGL fails there. `/home` is bind-mounted
at the same path on both sides, so the repo needs no copying. After a reboot the container
is not autostarted: `podman start pvz2-build` first.

Inside: clang 23.1.7, cmake 4.5.2, ninja 1.13.2, make 4.4.1, pkgconf 3.0.11, git 2.56.1,
python3, sdl2 2.32.76, mesa EGL 1.5 / GLESv2 3.2, libx11/libxi/libxcursor, wayland-client
1.26.0 + wayland-egl 18.1.0, alsa-lib, util-linux-libs, zlib, libcurl, libxkbcommon,
libdecor.

Two traps that cost time once and will cost it again on a fresh container:

- **Arch's `sdl2` package is sdl2-compat** — the SDL2 API over SDL3. Its Wayland video
  driver needs libxkbcommon and libdecor; without them `SDL_Init` refuses Wayland with
  "wayland not available" and the host drops to X11 (or fails). Both are installed here;
  a new container needs `pacman -S sdl2 libxkbcommon libdecor` at least.
- **Build ownership.** Builds run through `podman exec` write objects as the container's
  root, which is host subuid 100000; distrobox runs as `deck` (1000). Mix the two and
  `out/linux/obj` stops being writable (EPERM on the object files). The repair is
  `podman exec pvz2-build chown -R 1000:1000 <repo>/out/linux`.

## Building

    distrobox enter pvz2-build
    cd runtime/linux && ./build-linux.sh window    # or: objects | starttest | driver

Objects land in `out/linux/obj`, ScarletNX (pinned commit `c2057750` plus
`runtime/linux/scarletnx.patch`) in `out/linux/scarletnx`; `build-linux.sh` reuses objects
whose source is older, so delete `out/linux/obj` for a from-scratch build. The link order
and the archive grouping are the Windows x64 build's, inside one `--start-group`; the
window target adds `pkg-config --libs sdl2 wayland-egl wayland-client`.

## Running and verifying

The window host needs the session, so run it from inside `distrobox enter`:

    ./out/linux/rfl-linux-window "<apk>" out/linux/rfl-driver-data
    ./out/linux/rfl-linux-driver   "<apk>" out/linux/rfl-driver-data out/linux/rfl-frames

The headless driver also *boots* under bare `podman exec`, but produces no frames without
a display to serve EGL; frames need the session environment. Both hosts answer a tap
script from the environment — `TL_PVZ2_TAP="x,y;wait:N;quit"`, `TL_PVZ2_TAP_DELAY` — and
the gate that arms it waits for frames flowing past 600 with 20 s elapsed, not for
`started`: an early `started` is not liveness, and breaking on it made the gate skip
scripts on fast startups. Traces come from the environment: `TL_JNI_TRACE=2` (both linux
hosts read it, like the win/mac hosts), plus `TL_EGL_TRACE`, `TL_GL_TRACE`, `TL_FILE_TRACE`
and the rest of the `TL_*_TRACE` family.

Verified on the Deck, 2026-12-19: the game boots to the title screen, `started=1`, ~50 fps
(the old NVIDIA box managed ~32), the window is native Wayland, and the EULA's name field
and PLAY button are operable through the input-routing fix. The guest-side Nimble noise
that used to spam the log (a null `Set` from an unregistered `Map.entrySet`, and the
`Can't find class com.ea.nimble.*` lines after it) is gone.

## What a binary needs at run time

For a bare-SteamOS run (Phase 5's question, not a port limitation) the link-time set is
small and all present on the Deck: `libSDL2-2.0.so.0`, `libwayland-egl.so.1`,
`libwayland-client.so.0`, `libz`, `libm`, `libc`, `libffi`. EGL and GLESv2 are dlopened at
run time by the layer, so Mesa only has to be installed.

The one compatibility edge is the glibc floor: the Deck ships 2.43, the build container
2.44. The current binary happens to reference no 2.44-only symbol and runs on 2.43; build
on a newer distro and that luck is not guaranteed. Either build in a container whose glibc
is at or below the target's, or give the Linux build the sysroot treatment the iOS and Mac
paths already use when a fixed floor matters.

## Cross-building

Any x86-64 Linux box can build this for the Deck — same ABI, so it is a native build for
the same target, not a cross-compile. It becomes a true cross-compile only from another
architecture or from macOS, and then needs a Linux sysroot, which the repo already has
machinery for on the Apple targets.

## Open on this target

Phase 5 packaging (bare binary, Flatpak, desktop entry) is ahead; until then the container
rule holds — build and run inside `pvz2-build`. The gamepad path exists in the runtime but
has not been exercised on the Deck's controller, and audio initialises (the opensl player
is created and destroyed in the logs) but has not been ear-verified.

## Input: what the window host proves and what a Deck log must answer

In-level interaction is proven on a desktop session: a scripted drag from the tutorial's
seed packet onto the lawn plants a peashooter (frame diff, sun 100 -> 0, the tutorial
advancing), through the same `tl_pvz2_touch` path the mouse uses. A Deck report of dead
in-level input is therefore an environment question, not a driver one, and the host now
logs the three signatures that separate them:

- `linux: window geometry WxH (display DxH+X+Y, scale S, driver ...) vs surface WxH` at start-up --
  a compositor that scales the window (gamescope, Steam scaling) shows up here, and a screen
  smaller than the game's own size shows up as the window at the scaled bounds (the display's,
  times TL_WINDOW_SCALE, default 1.0 -- the raw bounds, so the window matches the Deck's
  screen/viewport);
- `linux: input: mouse down/up at (x,y)` for every press the session hands the host --
  no lines in-level means the events stopped arriving (focus, grab);
- `linux: input: SDL touch event ... -- unhandled by this host` for touch events on the
  backend SDL2 delivers them on (X11/XInput2, Cocoa): taps arriving in that form would
  otherwise be dropped in silence.

The guest side already logs every touch it queues (`pvz2: touch phase ...`), so one log
answers all three. Capture it on the Deck in desktop mode, reproduce, and send the file:

    flatpak run io.github.martopad.reflourished-darwin 2>&1 | tee ~/pvz2-deck-input.log

The gamepad is a second mouse on this host (`runtime/linux/pvz2-linux.c`): the sticks and
dpad walk a virtual cursor over the surface emitting touch moves, and A/B/X/Y/Start tap at
the cursor (triggers on their squeeze edges; Back/Guide unmapped -- Escape is the host's
Back). No controller, or a host whose SDL cannot open the gamecontroller subsystem, leaves
every path dormant: the host runs exactly as it did before pads existed. `pad-selftest.c`
checks the mapping maths and that dormant behaviour with synthetic events (this box has no
controller; a real one is a manual test: walk the cursor with the stick, plant with A).