# The runtime files the Linux programs build (sourced by build-linux.sh; needs H, N, T).
# The Windows port's shared set (runtime/win/sources.sh) without its Windows-only stand-ins,
# plus the shared bionic files, which Linux's POSIX provides for directly (Windows replaced
# those with its own husk-tl-bionic-win*). The Darwin-only files stay out, as they are out of
# the Windows build too: the .m files (http, sensors, egl-pool, pvz2-level) have no Linux
# stand-in yet -- the CDN does, as husk-tl-cdn-linux.c in LINUX_GAME below -- and
# husk-tl-aot.c, husk-tl-audio.c, husk-jit-arena.c, husk-console-host.c and
# the dvm/jni extras the Windows list leaves out are not here either. The codewrite calls
# (husk-tl-bionic-io.c, husk-tl-pvz2.c, husk-tl-dvm-android.c) get their Linux stand-in in
# husk-tl-linux-standins.c below; the aot calls the driver makes unconditionally (husk-tl-pvz2.c)
# get theirs in husk-tl-aot-linux.c, the way Windows resolves them through
# runtime/win/husk-tl-aot-win.c.
LINUX_CORE="$H/tl-linux-compat.c $H/husk-tl-linux-standins.c $H/husk-tl-aot-linux.c $H/husk-tl-x64.c $N/husk-tl-ld.c $N/husk-tl-a64.c $N/husk-tl-xmem.c $N/husk-tl-jni.c $N/husk-tl-va.c $N/husk-tl-dexindex.c $N/husk-tl-dvm.c $N/husk-tl-dvm-natives.c $N/husk-tl-dvm-annotations.c $N/husk-tl-dvm-proxy.c $N/husk-tl-jni-hle.c $N/husk-tl-dvm-android.c $N/husk-tl-jni-gms.c $N/husk-tl-jni-input.c $N/husk-tl-jni-loop.c $N/husk-tl-jni-tls.c $N/husk-tl-dvm-gles10.c $N/husk-tl-dvm-gles10ext.c $N/husk-tl-dvm-gles11.c $N/husk-tl-dvm-gles11ext.c $N/husk-tl-dvm-gles20.c $N/husk-tl-dvm-gles30.c $N/husk-tl-dvm-gles31.c $N/husk-tl-dvm-gles32.c
  $N/husk-tl-bionic.c $N/husk-tl-bionic-cxx.c $N/husk-tl-bionic-io.c $N/husk-tl-bionic-ldbl.c $N/husk-tl-bionic-ndk.c $N/husk-tl-bionic-net.c $N/husk-tl-bionic-pthread.c $N/husk-tl-bionic-str.c $N/husk-tl-bionic-sys.c
  $N/husk-tl-gamepad.c $N/husk-tl-egl.c
  $T/husk-tl-elf.c $T/husk-tl-zip.c $H/../tools/pvz2-standins.c"

# The game: the driver and the host-agnostic pieces of it, as the Windows build's game group
# carries them minus its Windows stand-ins. The Linux host's OBB download (husk-obb-linux.c,
# the Windows port's husk-obb-win.c in POSIX) is in this group, and so is the CDN client
# (husk-tl-cdn-linux.c, the Windows port's husk-tl-cdn-win.c in POSIX over libcurl); audio has
# its Linux counterpart
# now -- husk-tl-audio-linux.c's tl_audio_install() replaces the stand-in (it dlopens
# libpulse-simple, so there is no link-time dependency) -- next to husk-tl-sound.c, which
# lazily calls it. Window, input and the update feed come in a later phase
# (runtime/linux/README.md, "Status"), where the Windows build's pvz2-windows.c and friends
# get their Linux counterparts.
LINUX_GAME="$N/husk-tl-pvz2.c $N/husk-tl-pvz2-picker.c $N/husk-tl-opensles.c $T/husk-tl-sound.c $H/husk-obb-linux.c $H/husk-tl-cdn-linux.c $H/husk-tl-audio-linux.c $H/husk-tl-overrides-linux.c"