# The release compat builder: debian:bookworm-slim (glibc 2.36) + clang-19 — the
# toolchain the Deck's pvz2-old container used (docs/TARGET_STEAM_DECK.md), so the
# binaries reference no GLIBC symbol newer than 2.36. clang-19 is bookworm's own
# repo (1:19.1.7-3~deb12u1); the default clang (14) cannot do ScarletNX's C++23.
#
#   podman build -t localhost/pvz2-compat-bookworm:1 -f bookworm.Containerfile .
# scripts/build-linux-compat.sh builds and runs it.
FROM docker.io/library/debian:bookworm-slim

# The packages, matched to what runtime/linux actually compiles and links:
#  - clang-19, libc6-dev, libstdc++-12-dev: the compiler and its C/C++ runtimes
#    (clang++'s standard library on Debian is libstdc++);
#  - ninja-build: ScarletNX's recompiler generator (build-scarletnx.sh);
#  - git, curl, ca-certificates: the ScarletNX fetch (build-scarletnx.sh);
#  - patch: ScarletNX's CPMUtil applies patches to its bundled packages (CPMUtil.cmake:120);
#  - make: the bundled OpenSSL (SNX_BUILD_GNUABI=ON) builds with its own Configure+make
#    (cmake/openssl.cmake:14);
#  - file, squashfs-tools: appimagetool requires `file` (and mksquashfs) when the
#    compat tree's AppImage is packaged in here (scripts/package-appimage.sh).
#  - pkg-config: the window link line (sdl2 wayland-egl wayland-client);
#  - zlib1g-dev, libcurl4-openssl-dev: -lz and -lcurl (husk-tl-zip.c, husk-obb-linux.c);
#  - libsdl2-dev, libwayland-dev, libegl-dev: the window host's headers (pvz2-linux.c;
#    EGL itself is dlopened at run time, so no libEGL link);
#  - uuid-dev: the <uuid/uuid.h> husk-tl-pvz2.c includes (the functions themselves are
#    local, tl-linux-compat.c, so no -luuid joins the link line).
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
        clang-19 libc6-dev libstdc++-12-dev \
        ninja-build pkg-config git curl ca-certificates patch make file squashfs-tools \
        zlib1g-dev libcurl4-openssl-dev libsdl2-dev libwayland-dev libegl-dev uuid-dev \
 && rm -rf /var/lib/apt/lists/*

# cmake >= 3.28 (ScarletNX's pin c205775, CMakeLists.txt:15); bookworm main only
# carries 3.25.1. bookworm-backports has 3.31.6 but currently drags in a trixie-built
# libcurl4 (8.14.1-2+deb13u2~bpo13+1) that collides with bookworm's curl, and
# apt.kitware.com publishes no bookworm dist — so the official version-pinned binary
# tarball, into /usr/local (bin, share; no apt dependency at all).
RUN curl -fsSL https://github.com/Kitware/CMake/releases/download/v3.31.6/cmake-3.31.6-linux-x86_64.tar.gz \
        | tar xz --strip-components=1 -C /usr/local