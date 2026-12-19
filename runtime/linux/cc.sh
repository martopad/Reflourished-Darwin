#!/bin/sh
# Compile one runtime file for Linux x86-64 the way the Linux build does: cc.sh <file> [-fsyntax-only|-c -o out.o]
# The system clang. Linux has the POSIX the runtime is written against, so unlike the Windows
# build there is no compat header to force in and no cross toolchain to point at.
H="$(cd "$(dirname "$0")" && pwd)"
f="$1"; shift
exec "${TL_LINUX_CC:-clang}" -std=gnu11 -g -O1 \
    -D_GNU_SOURCE -Wno-unused-function \
    -include "$H/compat/linux-compat.h" -I"$H/compat" \
    -I"$H/../src/translation-layer" -I"$H/../src/translation-layer-next" \
    -I"$H/../../out/linux/scarletnx/src" \
    -I"$H/../tools" "$f" "$@"