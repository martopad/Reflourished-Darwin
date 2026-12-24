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
  (`c2057750a376efca3f983cdadb2c5ad6b060ab1f`), applies `runtime/linux/scarletnx.patch`,
  and builds `scarletnx-recompiler` natively. The libraries land in
  `<folder>/build/lib/src/gnuabi/gnuabi-recompiler/`.
- `build-linux.sh [objects|starttest]` — the phase entry point: builds the runtime sources
  first (so a compile failure shows before the network is touched), ScarletNX last. The
  `starttest` target links `out/linux/rfl-linux-starttest`, the boot harness, against the
  ScarletNX recompiler archives in the order the Windows x64 build uses.
- `linux-starttest.c` — the boot harness (Phase 2 gate): the Linux counterpart of
  `runtime/win/x64/x64-starttest.c`. Loads the game's four libraries from an extracted
  `lib/arm64-v8a` directory, translates them into one cached module with ScarletNX, and runs
  their constructors and `JNI_OnLoad` as translated code — the gate is `JNI_OnLoad` returning a
  version. It installs a crash handler that prints the faulting rip and a host backtrace.
- `husk-tl-aot-linux.c` — the aot stand-in, block for block `runtime/win/husk-tl-aot-win.c`:
  `tl_aot_ready` is false and the address helpers map a guest address into the library the
  loader has at run time.
- `husk-tl-x64.c` — the translation glue: the SysV AMD64 port of `runtime/win/x64/husk-tl-x64.c`
  (stub page of `svc #n; ret`, `tl_x64_invoke`/`tl_x64_reverse`, 32-byte guest-callback thunks,
  ScarletNX module cache, code-range registration). This is where arm64 code executes.
- `husk-tl-linux-standins.c` — the Android framework pieces PvZ2 does not use, the code-write
  emulation and the host services (http, EGL pool, level check), answering "not here"
  the way `runtime/win/husk-tl-win-standins.c` does for Windows (Linux's loader gives one RWX
  view, so the guest's stores need no emulation). The CDN is not here any more:
  `husk-tl-cdn-linux.c` is the live client.
- `tl-linux-compat.c` — the Linux implementations of the Darwin calls the runtime makes that
  Linux answers differently (the role `runtime/win/tl-win-compat.c` plays for Windows).
- `debug/`: tools for finding faults, not part of the build. `run.sh` (one test run on a fresh copy of a
  save, in an invisible compositor) and `rton.py` (reads the game's RTON files). How to use them:
  `docs/TROUBLESHOOTING-PLAYBOOK.md`.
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
- **The CDN is a live libcurl client, and a failed manifest is not fatal.**
  `husk-tl-cdn-linux.c` (the Windows port's `husk-tl-cdn-win.c` in POSIX) fetches the
  project's own URLs — `https://reflourished.ducnguyen.org` only, no redirects,
  `Accept-Encoding: identity`, 30 s without data and 60 s in total, the server's RFC 1123
  `Date` required, 64 MiB body cap — on a worker thread, so the content archive
  (`1.5.0.main.tar`) and the update manifests (`mc_1.5.0.json`, `AppInit.json`) download
  for real. Only `/cdn/1.5.0.main.tar` has a local copy (`<data>/No_Backup/1.5.0.main.tar`,
  or `TL_PVZ2_MAIN_TAR`): its body must inflate to a complete gzip archive (1 KiB–128 MiB)
  before it replaces that copy atomically (`.part` + rename), and when a fetch fails the
  saved copy answers, dated now. `TL_PVZ2_CDN=offline` skips the network and answers from
  the copy; `TL_CDN_TRACE` logs a rejected `Date` header. URLs outside the allowlist (the
  telemetry pings) still fail with `HttpTransactionError`. Both offline and live runs reach the
  world map and the Review dialog. Live banner PNGs are refused (the guest's Nimble/Draper code
  crashes on a delivered image), and the live ad manifest (`mc_1.5.0.json`) is answered with an
  ad-free copy so the refused PNGs do not leave Draper loading-flower spinners on the title
  screen.

## Status

Phase 2 of the Linux port is complete: arm64 game code executes under ScarletNX's
recompiler. `./build-linux.sh starttest` links 47 objects into `out/linux/rfl-linux-starttest`,
and running it on an extracted `lib/arm64-v8a` directory maps and relocates all four of the
game's libraries into the fixed-address RWX region (0x5A0000000000, the same address the
Windows x64 build reserves), translates 97636 functions across the five code ranges into one
cached module, and then runs the constructors and `JNI_OnLoad` **as translated code** — the
gate: libNimble's `JNI_OnLoad` returns 0x10006 and libPVZ2's returns 0x10004, the moment the
port's guest first executes. The constructors complete unless an "undefined instruction" line
intervenes: `on_undef` skips the offending instruction (sets pc to the stop sentinel) so the
constructor returns normally, and `init_locked` does not propagate per-constructor outcomes —
shared with the Windows path, not a Phase 2 regression. A callback smoke test then exercises
the host→guest reverse path (a 32-byte thunk through `tl_x64_reverse`), which the constructors
and `JNI_OnLoad` never touch. The translation glue is `runtime/linux/husk-tl-x64.c`, the SysV
port of the Windows `runtime/win/x64/husk-tl-x64.c` (stub page, `tl_x64_invoke`/`tl_x64_reverse`,
thunks, ScarletNX module cache under the data dir); the virtual-x18 slot is a pthread key
(`husk-tl-ld.c`), so x18-using instructions are rewritten and the per-library warning is gone;
the signature tables are generated with `--lp64` (`runtime/win/x64/gen-sigs.py`) plus the
hand-carried JNI entries in `runtime/linux/sigs-jni.inc`; and `runtime/linux/scarletnx.patch`
is the Windows patch minus its two Windows-only hunks, so ScarletNX's per-entry STMXCSR stays
(SysV MXCSR is caller-saved). Phase 3 adds a Linux EGL branch in `husk-tl-egl.c` (native libEGL
via dlopen, headless pbuffer first, X11 display as the working fallback) and a headless driver
(`runtime/linux/linux-driver.c`) that runs the real game: the GL imports resolve through EGL
(one unresolved import left, `pthread_attr_setstack`, down from 57), translation succeeds, and
104702 functions translate. The first start-up crash (`undefined instruction ... at 0xa88`) was a
glue bug, now fixed: the driver path reached the loader without `tl_x64_open`, so `add_entry`
returned `STUB_ADDR(i) = NULL + i*8` and the 337th import bound to `0xa88` (= 337 * 8) in the
guest's GOT. `add_entry` now opens the stub page itself. With that fixed the driver reaches
further but still stops deterministically in the game's start-up, before any frame: guest control
flow ends up executing libPVZ2's relocation data (the return address `0x5a00001a49d0` lies in
`.rela.dyn`, vaddr `0x6c9d0`, far below `.text` at `0x53c000`), a call lands on 0, and the host's
`memcpy` faults on a guest-bad pointer (`x0` holds a host address, `x2 = 0x10006`). The Phase 2
gate stays green throughout (`JNI_OnLoad -> 0x10006/0x10004` + the callback smoke). Phase 4 must
trace the branch that produced that return address (a code trace or single-step through the first
guest instructions after translation) to find which indirect call left the code path, and get the
game to the activity loop and a rendered frame.

Known gaps: the guest's own `setsockopt(SO_NOSIGPIPE)` reaches the Linux kernel as an unknown
option and answers EINVAL (callers ignore the result; the runtime check belongs to the host
phase); the link emits a `DT_TEXTREL in a PIE` warning for the guest libraries, harmless
because the single RWX view applies the guest's DT_TEXTREL relocations in place with no view
trick (the loader parses the flag into `textrel` — `runtime/src/translation-layer/husk-tl-elf.c`
— with no consumer in `runtime/src` yet); `jni#94` (GetFieldID) is carried as `"llll"` verbatim
from the working Windows table — whether its arity matches ART's real `GetFieldID` is a
follow-up against the real JNI table, not a Phase 2 change (it gate-passed on Windows as-is).
Not yet: the host glue (window, input, OBB download,
audio, update feed), the 57 unresolved imports, and anything a running game has to show.