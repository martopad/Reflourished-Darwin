#!/bin/sh
# Compile one runtime file for Linux x86-64 the way the Linux build does: cc.sh <file> [-fsyntax-only|-c -o out.o]
# The system clang. The compat header carries the Darwin names Linux does not (thread name,
# sysctl, funopen, the Mach call the driver makes); there is no cross toolchain to point at.
H="$(cd "$(dirname "$0")" && pwd)"
f="$1"; shift
exec "${TL_LINUX_CC:-clang}" -std=gnu11 -g -O1 \
    -D_GNU_SOURCE -Wno-unused-function \
    -include "$H/compat/linux-compat.h" -I"$H/compat" \
    -I"$H/../src/translation-layer" -I"$H/../src/translation-layer-next" \
    -I"$H/../win/x64" \
    -I"${RFL_OUT:-$H/../../out/linux}/scarletnx/src" \
    -I"$H/../tools" "$f" "$@"