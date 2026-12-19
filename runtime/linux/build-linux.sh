#!/bin/sh
# Build the Linux x86-64 port's artifacts under out/linux. Phase 0 of the port
# (runtime/linux/README.md): everything compiles; nothing runs yet. Phase 1 adds the
# `starttest` target: the objects plus the boot harness, linked (runtime/linux/README.md).
#
#   ./build-linux.sh              # compile the runtime's objects
#   ./build-linux.sh starttest    # compile, then link out/linux/rfl-linux-starttest
#   ./build-linux.sh driver       # ... and the headless frame-dump driver
#   ./build-linux.sh window       # ... and the visible SDL2 host (rfl-linux-window)
#
# The shared runtime's objects go to out/linux/obj, ScarletNX's checkout and its recompiler
# libraries to out/linux/scarletnx (runtime/linux/build-scarletnx.sh). Objects are reused when
# their source is older than the object; delete out/linux/obj for a from-scratch build.
set -e
H="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$H/../.." && pwd)"
# RFL_OUT redirects the artifacts (the bookworm container builds to out/linux-old for the
# older-glibc floor the release artifacts need; docs/TARGET_STEAM_DECK.md).
OUT="${RFL_OUT:-$REPO/out/linux}"; OBJ="$OUT/obj"
N="$H/../src/translation-layer-next"; T="$H/../src/translation-layer"
mkdir -p "$OBJ"
. "$H/sources-linux.sh"

target="${1:-objects}"
case "$target" in
    objects) ;;
    starttest) SRCS="$LINUX_CORE $LINUX_GAME $H/linux-starttest.c" ;;
    driver) SRCS="$LINUX_CORE $LINUX_GAME $H/linux-driver.c" ;;
    window) SRCS="$LINUX_CORE $LINUX_GAME $H/pvz2-linux.c" ;;
    *) echo "unknown target '$target' (want: objects, starttest, driver, window)" >&2; exit 2 ;;
esac

# This find has no -nt (unknown predicate), so the mtimes are compared as numbers.
newer_src() { [ "$(stat -c %Y "$1")" -gt "$(stat -c %Y "$2")" ]; }

# ScarletNX first: the runtime's objects include its headers (cc.sh -I.../scarletnx/src).
"$H/build-scarletnx.sh" "$OUT/scarletnx"

n=0; OBJS=""
for f in ${SRCS:-$LINUX_CORE $LINUX_GAME}; do
    o="$OBJ/$(basename "$f" | sed 's/\.c$//').o"
    if [ ! -f "$o" ] || newer_src "$f" "$o"; then
        echo "  cc $(basename "$f")"
        "$H/cc.sh" "$f" -c -o "$o"
    fi
    OBJS="$OBJS $o"
    n=$((n + 1))
done

if [ "$target" = starttest ] || [ "$target" = driver ] || [ "$target" = window ]; then
    # The link line: the runtime's objects, then ScarletNX's recompiler libraries. The archive
    # order is the one the Windows x64 build uses (runtime/win/x64/build-x64.sh), inside one
    # group so the libraries' mutual references resolve. -lz -lpthread -ldl -lm are the host's own,
    # for the runtime's zip handling, threads and dlopen path, and -lcurl for the OBB downloader
    # (husk-obb-linux.c; the runtime has no HTTP client of its own). The window host adds SDL2 and
    # the Wayland client libraries (wl_egl_window_create; SDL itself is the window's backend).
    BIN="$OUT/rfl-linux-$target"
    SNX="$OUT/scarletnx/build/lib"
    HOST_LIBS=""
    if [ "$target" = window ]; then HOST_LIBS="$(pkg-config --libs sdl2 wayland-egl wayland-client)"; fi
    "$H/cc.sh" $OBJS \
        -Wl,--start-group \
        "$SNX/src/gnuabi/gnuabi-recompiler/libscarletnx-recompiler.a" \
        "$SNX/src/gnuabi/gnuabi-recompiler/libsnx_recompiler_core.a" \
        "$SNX/src/gnuabi/gnuabi-recompiler/libsnx_recompiler_jit.a" \
        "$SNX/src/common/libsnx_recompiler_base.a" \
        "$SNX/src/gnuabi/gnuabi-arm-backend/libsnx_arm_rt.a" \
        "$SNX/src/gnuabi/gnuabi-arm-backend/libsnx_arm_decode.a" \
        -Wl,--end-group -lz -lpthread -ldl -lm -lcurl $HOST_LIBS \
        -o "$BIN"
    echo "linked $BIN ($n objects)"
else
    echo "built $n runtime objects in $OBJ and the ScarletNX recompiler in $OUT/scarletnx/build/lib"
fi