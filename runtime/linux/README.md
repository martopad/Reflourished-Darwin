# runtime/linux — the Linux host phase

The Linux half of the port: the same guest (the converted PvZ2 libraries, aarch64 Android ELF)
running under the same runtime on a Linux x86-64 host, the way `runtime/win/` does it for
Windows. Nothing in here changes what the Mac, iOS or Windows builds do.

## The model

The Windows build does not convert the guest's `.so` files ahead of time either: the guest stays
ARM64 ELF, and ScarletNX's recompiler translates it at load time onto the host. Linux is the
same, with ScarletNX's **GNUABI mode** (`SNX_BUILD_GNUABI=ON`): the recompiler's host is the
Linux kernel's own ELF loader and `dlopen`, and the guest's calls cross through the stub page
the same way Windows' do (`runtime/win/x64/` is the shape; the Linux glue is a later phase).

## Files

- `sources-linux.sh` — the one list of runtime sources a Linux build compiles, in link order:
  the shared translation-layer set (`$LAYER`), the next-generation set (`$NEXT`) with the
  Windows-only files dropped (`husk-tl-bionic-win*.c`, `husk-tl-pvz2-level-win.c`), and the
  Linux files below. `runtime/tools/regress/pvz2-sources.sh` stays the Mac's list; the two
  lists are deliberately separate.
- `cc.sh` — the Linux compile command: clang, `-std=gnu11`, `-D_GNU_SOURCE`, the compat layer
  force-included, the shared include paths, and ScarletNX's headers from the checkout below.
- `build-scarletnx.sh <folder>` — fetches ScarletNX at the commit the Windows build pins
  (`c2057750a376efca3f983cdadb2c5ad6b060ab1f`), applies `runtime/win/x64/scarletnx/scarletnx.patch`,
  and builds `scarletnx-recompiler` natively. The libraries land in
  `<folder>/build/lib/src/gnuabi/gnuabi-recompiler/`.
- `build-linux.sh` — the phase entry point, no arguments: builds the runtime sources first
  (so a compile failure shows before the network is touched), ScarletNX last. Later phases add
  the loader and the host glue here.
- `husk-tl-linux-standins.c` — the Android framework pieces PvZ2 does not use and the
  code-write emulation, answering "not here" the way `runtime/win/husk-tl-win-standins.c` does
  for Windows (Linux's loader gives one RWX view, so the guest's stores need no emulation).
  The aot stand-in comes with the loader phase.
- `tl-linux-compat.c` — the Linux implementations of the Darwin calls the runtime makes that
  Linux answers differently (the role `runtime/win/tl-win-compat.c` plays for Windows).
- `compat/` — the headers the runtime includes that Linux does not carry, in the same shape as
  `runtime/win/compat/`: `linux-compat.h` (force-included by `cc.sh`; the thread-name,
  thread-id, condvar, stack and clock shims), `crt_externs.h`, `sys/sysctl.h`,
  `mach/mach.h` (the one unguarded Mach call the driver makes, from `/proc/self/statm`),
  `libkern/OSCacheControl.h`, `TargetConditionals.h`, `xlocale.h`, `malloc/malloc.h`.

## Decisions worth knowing

- **The guest's memory is this process's memory.** On Linux a guest address is a host address,
  so the driver's `guest_read`/`guest_write`/`safe_read` are the memory itself; the app-object
  search the Mac runs through `mach_vm` can read the heap directly. The search itself is stubbed
  to 0 for now — whether the driver finds the LawnApp this way is for a running game to show.
- **epoll passes straight through.** The guest's `struct epoll_event` and `EPOLL*` flags are the
  kernel's own (16 bytes: events, pad, data), so on Linux the shim's epoll calls go to the real
  `epoll_*`; the kqueue translation stays Darwin-only. Same for `eventfd` (a pipe already, as
  Darwin) and `statfs` (Linux's `sys/vfs.h`).
- **ScarletNX builds at -O2, not -O3.** clang 23's backend crashes (`Cannot select: any_extend`)
  on the recompiler's `*_arm.c` files at -O3; -O2 is clean. The Windows cross path is untouched.
- **Every source change is a `#ifdef __linux__` branch or a guarded include.** The Mac, iOS and
  Windows code paths are byte-for-byte what they were; the compat headers answer the Darwin
  names on Linux the way `runtime/win/compat/` answers them on Windows.

## Status

Phase 1 of the Linux port: the source list, the compile command, the compat layer, the
stand-ins, and ScarletNX at the pinned commit — all 44 sources in the list compile clean
(`-fsyntax-only`), and `build-scarletnx.sh` produces `libscarletnx-recompiler.a` and
`libsnx_recompiler_core.a`. Known gaps: the guest's own `setsockopt(SO_NOSIGPIPE)` reaches the
Linux kernel as an unknown option and answers EINVAL (callers ignore the result; the runtime
check belongs to the host phase). Not yet: the host glue (the `husk-tl-aot-linux.c` equivalent
and the aot stand-in), the loader, the link line, and anything a running game has to show.