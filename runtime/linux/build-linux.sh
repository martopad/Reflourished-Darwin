#!/bin/sh
# Build the Linux x86-64 port's artifacts under out/linux. Phase 0 of the port
# (runtime/linux/README.md): everything compiles; nothing runs yet.
#
#   ./build-linux.sh
#
# The shared runtime's objects go to out/linux/obj, ScarletNX's checkout and its recompiler
# libraries to out/linux/scarletnx (runtime/linux/build-scarletnx.sh). Objects are reused when
# their source is older than the object; delete out/linux/obj for a from-scratch build. The
# link of a program comes with the Linux host in a later phase.
set -e
H="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$H/../.." && pwd)"
OUT="$REPO/out/linux"; OBJ="$OUT/obj"
N="$H/../src/translation-layer-next"; T="$H/../src/translation-layer"
mkdir -p "$OBJ"
. "$H/sources-linux.sh"

# This find has no -nt (unknown predicate), so the mtimes are compared as numbers.
newer_src() { [ "$(stat -c %Y "$1")" -gt "$(stat -c %Y "$2")" ]; }

n=0
for f in $LINUX_CORE $LINUX_GAME; do
    o="$OBJ/$(basename "$f" | sed 's/\.c$//').o"
    if [ ! -f "$o" ] || newer_src "$f" "$o"; then
        echo "  cc $(basename "$f")"
        "$H/cc.sh" "$f" -c -o "$o"
    fi
    n=$((n + 1))
done

# ScarletNX last, so a network failure still leaves the runtime's compile status visible.
"$H/build-scarletnx.sh" "$OUT/scarletnx"

echo "built $n runtime objects in $OBJ and the ScarletNX recompiler in $OUT/scarletnx/build/lib"