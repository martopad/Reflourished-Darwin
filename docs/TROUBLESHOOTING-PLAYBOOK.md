# Troubleshooting Playbook

This is the working playbook for diagnosing visual, asset, input, and data
problems in the Linux port of Reflourished 1.5.0. It is written for an engineer
or agent picking up an open symptom without the original context.

The short version: **reproduce the symptom, instrument the exact path that
should produce it, correlate runtime evidence with the data that feeds it, and
only then name a root cause.** A plausible explanation without a log line,
frame diff, parsed asset field, or disassembly site is still a hypothesis.

When two rounds of reading have not settled a question about what the running
game does, stop reading and measure it: section 3.6.

## 1. Where the pieces live

In this repository:

- `runtime/linux/build-linux.sh window` builds `out/linux/rfl-linux-window`.
- `runtime/linux/debug/run.sh` makes one test run on a fresh copy of a save.
- `runtime/linux/debug/rton.py` reads the game's RTON files, saves included.
- Switches that turn on logging: section 3.2 (GL calls) and 3.6 (Travel Log).

Beside the repository, never in it (game files and a player's save):

- `../PvZ2 Reflourished 1.5.0.apk`, the game.
- `../debug-tools/`, the material of earlier investigations:
  - `env.sh` tells `run.sh` where the APK and the test save are;
  - `test-save/` is the save the runs start from (Egypt level 8, 512 KB);
  - `asm/pvz2.dis`, `asm/rflib.dis` are full disassemblies, with excerpts of
    single functions next to them;
  - `apk_lib/` holds the game's libraries, `obb-packages-extracted/` the RTON
    files out of the OBB's `packages.bin`;
  - `old-scripts/` holds one-off scripts and patches. They name `/tmp/opencode`
    paths: read them for ideas, do not expect them to run.

`/tmp/opencode` was the scratch folder of these investigations. `/tmp` is in
memory: a reboot empties it, and frame captures fill it. Nothing that is needed
twice may live only there. Do not delete what others left in it.

APK, OBB and saves are never edited in place. `run.sh` copies the save and links
the other two.

## 2. Launch and reproduction recipe

```bash
runtime/linux/build-linux.sh window
runtime/linux/debug/run.sh my-test TL_PVZ2_TAP='wait:3; 44,44; wait:4; 950,35; wait:2; quit'
```

The run lands in `~/.cache/rfl-debug/my-test`: `run.log`, `frame-*.bmp` and
`data/`, the save as the game left it. A name can be used once, so every run
starts from the same save. The game takes about 20 s to start; a run with two
taps takes about 45 s, and two runs can go at the same time.

By default the game runs in an invisible KWin: no window opens, and nobody's
clicks interfere. It draws in software there, which is right for logs and
pictures. For speed, or for a fault that may come from the graphics driver, add
`--show` to use the real desktop.

`TL_PVZ2_CDN=live` (the default in `run.sh`) uses the real CDN and
downloads/extracts `CDN.1.5.0`. `TL_PVZ2_CDN=offline` skips the network but needs
a save folder that already contains the extracted files for most UI tests.

Tap scripting:

- `TL_PVZ2_TAP='wait:3; 44,44; wait:4; quit'` opens the Travel Log menu.
  Tap coordinates are raw surface coordinates, not a fixed logical grid.
- Dev box surface is normally `1748x804`; Deck flatpak surface is `1280x800`.
  Read the log line `window geometry ... vs surface ...` and map coordinates
  from the frame you are looking at.
- On the `1748x804` dev surface, Travel Log tab centers are roughly:
  DAILY `510,35`, WORLD `665,35`, EPIC `800,35`, EVENTS `950,35`.
- On the Deck `1280x800` surface, scale those positions; verify visually by
  capturing the frame after the tap.

`run.sh` saves every 60th frame (`TL_FRAME_EVERY`), about 4 MB each on the dev
box and 3 MB on the Deck. Convert them to PNG with PIL before viewing:

```python
from PIL import Image
Image.open("frame-01200.bmp").convert("RGB").save("frame-01200.png")
```

A frame written at the exact quit boundary may be zero bytes or partially
written; inspect the frame a little before `quitting`.

## 3. Evidence sources, in order of usefulness

### 3.1 The game log

The launcher writes ordinary stdout/stderr plus the translation layer's
instrumented lines. Useful markers:

- `linux: window geometry ...` — actual surface size and backend.
- `linux: t=20s started=1 frames=...` — game reached its startup gate.
- `linux: tap script: tap at (x,y)` and `pvz2: touch phase ...` — input
  actually reached the guest.
- `pvz2: asset info "..."` — a filesystem/hot-pack asset path was resolved.
- `CDN live manifest`, `CDN:: Applying file ...`, `Extracting TAR` — CDN data
  actually arrived and was extracted.
- `CRASH: signal ...`, `guest pc ...` — real crash evidence; do not guess at
  an exit code or timeout.
- `HTTP fail ...` — expected for URLs outside the CDN allowlist, not by itself
  a bug.

When a feature appears blank, first prove whether the expected asset was even
looked up (`asset info`), whether data arrived (`Applying file`), and whether
the tap reached the right widget (`touch` / `UI_ProcessEvents`). A blank frame
alone does not distinguish “not loaded” from “loaded but not rendered.”

### 3.2 GL and frame instrumentation

For rendering failures, log the GL calls (`husk-tl-egl.c`; off by default):

| Switch | Effect |
|---|---|
| `TL_GL_LOG=1` | logs uploads, binds, state, vertex pointers and draws with their arguments |
| `TL_GL_LOG_AFTER=s`, `TL_GL_LOG_FOR=s` | only from `s` seconds after the first GL call, and for `s` seconds |
| `TL_GL_VERT=1` | with `TL_GL_LOG`: the bounding box and first corners of every `glDrawArrays`, and how many corners are not finite or huge |
| `TL_GL_CHECK=1` | asks `glGetError` after uploads and draws and logs the first failures |

Two seconds of the title screen are about 20,000 lines even in software drawing,
so set the window around the tap. The first GL call comes about 5 s into the log.

Useful checks:

1. Does a texture upload or bind happen for the missing UI asset?
2. Does a draw call occur in the right rectangle, or does the UI render with
   zero/garbage geometry?
3. Is the blank area a missing draw or a draw with bad vertex data / bad
   texture / off-screen coordinates?
4. Decode suspicious float arguments with Python `struct.pack("<f", value)`.
   Values such as `1073743488.0` decode to NaN bit patterns; that is a concrete
   clue, not a rendering aesthetic. `TL_GL_VERT=1` counts such corners for you.

### 3.3 Assets: RTON, OBB, packages.bin, CDN

RTON files are the game's serialized property trees:

```bash
runtime/linux/debug/rton.py FILE | jq '.objects[].objclass'
```

In Python: `import rton; rton.load(path)` with `runtime/linux/debug` on the path.

Notes:

- It reads the CDN's files, the layouts and event data out of `packages.bin`, and
  saves (`local_profiles`, `pp.dat`, `save_*.rton`).
- Older notes say that saves with tag `0x84` (RTIDW) cannot be read. They can: the
  tag is an empty weak reference and nothing follows it. With that, all 98 RTON
  files of the test saves decode to the end.
- A decoded RTON often prints inline reference strings such as `RTID(...)`;
  keep them when searching for which object/asset a widget points at.

Asset locations:

- `No_Backup/CDN.1.5.0/` — extracted live CDN tar (contains `Quests.rton`,
  `thymed_event_schedule.rton`, `event_schedule.rton`, localized strings,
  levels, etc.).
- OBB-extracted hot-pack data: `packages.bin` contains RTON blocks at known
  offsets; earlier tools extracted `obb-packages-extracted/packages/...`,
  including `hotui/questcategorywidget.rton`, `liveconfig.rton`,
  `playersegments.rton`, `quest_themes.rton`,
  `thymed_event_track_definitions.rton`.
- Important distinction: `liveconfig.rton` exists in the OBB-extracted tree but
  has been absent from the live CDN download manifest / `1.5.0.main.tar`.
  Verify what is actually present in the data copy before blaming a missing
  config.

`packages.bin` is a binary archive with many embedded RTON blocks. Do not scan
it by assuming a single offset; use the extractor or search for RTON markers and
parse candidate blocks, then confirm the object class/aliases.

### 3.4 Disassembly and guest code

The guest is ARM64 code in `libPVZ2.so` (and `libRFLib.so`), running through the
translation layer with a guest base around `0x5a00001bc000`. Earlier work
generated:

- `../debug-tools/asm/pvz2.dis` — full `libPVZ2.so` disassembly
- `../debug-tools/asm/rflib.dis` — full `libRFLib.so` disassembly

(`llvm-objdump -d --no-show-raw-insn` on the library makes them again.)

For a string key or object field:

1. Find its offset in the binary (`strings -a -t x` or raw byte search).
2. Search `pvz2.dis` for `adrp` + `add` pairs targeting that page/offset.
3. Extract the surrounding function into a focused `.asm`.
4. Trace callers/callees (`bl` targets) and object-field offsets (`ldr`/`str`
   at `#0x...` from a widget/object pointer).

Guest/host address mapping: guest address `0x5a0000000000 + guest_offset`
corresponds to host load base plus offset; earlier examples used base
`0x5a00001bc000` and mapped guest `0x...` to host `0x...`. Confirm the base
from a crash log or log line rather than reusing a number blindly.

How the Travel Log builds its panes (offsets in `libPVZ2.so`, checked with the
probe of section 3.6):

- `0xd87050` runs once per pane when the log opens. The pane's quest categories
  are a list of strings at `+0x128`/`+0x130`. It goes through quests the game has
  picked out (not all of `Quests.rton`), compares their categories with that list,
  and calls `0xd88e98` once per quest card. A matching category alone is not
  enough: `Epic` quests are among them while the EPIC pane stays empty.
- `0xd87528` runs for every pane right after that.
- A pane whose lookup found nothing and which has the category `DailyActivities`
  gets flag `+0x1a2` and the "all done" footer (`0xd88ba4`). Any other pane
  without a match stays blank.
- `0xd87068` is not a function of its own: it is an address inside `0xd87050`.
- What the lookup compares is the string at `+0x150` of each quest: its category.
- String references: `CongratulateDailyText` around `0xd86d00`/`0xd88d20`,
  `NextDailiesTimerText` around `0xd86d4c`/`0xd88c84`, `ClaimAllText` around
  `0xd89294`, `DailyTimerText` around `0xd86cb8`/`0xd87a74`.

### 3.5 Save data and active quests

Active quests live under:

```
No_Backup/activequests/{issue_timestamp}_ActiveQuests/
  save_QuestsActive.rton
  _activequests.rton
  _active_quests_valid
```

Parse `save_QuestsActive.rton` with `rton.R` and inspect each object:
`objclass`, `QuestID`, `Status`, `QuestIssueDate`, `QuestEndTimeDisplayFallback`.
Do not infer what the UI should show from the folder name alone.

### 3.6 Probes: ask the running game

Reading code and assets says what can happen. A probe says what does. It is
often the shortest way: the blank EVENTS pane took many rounds of reading and
then one probe.

`TL_EVENTS_PROBE=1` (`events_probe_install` in `husk-tl-pvz2.c`) logs, for each
pane of the Travel Log, its categories, the quests it looks at and the cards it
builds:

```bash
runtime/linux/debug/run.sh events TL_EVENTS_PROBE=1 TL_PVZ2_TAP='wait:3; 44,44; wait:4; quit'
grep -a evprobe ~/.cache/rfl-debug/events/run.log | grep -v 'quest of'
```

It is also the pattern for a new probe on Linux:

1. Write down the question and which value would answer it, before any code.
2. Pick the game function that has the value, by its offset in `libPVZ2.so`.
   `guest_code(offset)` gives its address in this run.
3. Write a wrapper with the same arguments that logs and then calls the game's
   function. `tl_x64_export(name, wrapper, signature)` makes it callable for the
   game. In the signature the first letter is the result: `v` nothing, `l` 64 bits.
4. `A64HookFunction(address, wrapper, &trampoline)` from `libRFLib.so` puts it
   in place; `GUEST_FN(trampoline, signature)` calls the original.
5. Check with `ev_mapped` before you follow a pointer that you only guess at, and
   doubt a field until its values make sense: an earlier version of this probe
   printed a "quest ID" that was stray bytes.

`data/hooks-1.5.0.json` is something else: the mod's own hooks, which the
converter builds in. It is not needed for a probe.

**Keep a probe that worked.** Put it behind an environment variable that is off
by default, commit it with a line here, and check that a run without the variable
logs nothing new. `TL_GL_LOG` was once reverted after use and existed only as a
patch in `/tmp`; it had to be put back together later. Do remove one-off debug
lines that no switch controls.

## 4. Worked examples from this project

### 4.1 Invisible Review/Quest dialog (world preview)

**Symptom:** tapping Review on the world map produced no visible dialogue.

**Dead ends that did not explain it:**

- OBB provenance (manual vs auto-downloaded) — both copies identical.
- Injecting `worldpreviewdialog.rton`/`hotuiconfig.rton` — files were valid
  RTON, present on disk, and even resolved from `hotpackagestorage` after
  re-injection, yet the dialogue was still broken.
- CDN manifest, packages.bin string searches, strace file-access patterns,
  `AAssetManager` path mapping, OBB offset probing — all confirmed asset
  presence/path resolution, not the rendering failure.

**What moved the investigation:** GL logs showed extreme values passed to
`glVertexAttribPointer` in the tap window. Decoding them as IEEE-754 floats
revealed NaN / `-inf` patterns. That focused attention on the translated x86-64
FP path, not asset loading.

**Root cause:** `runtime/linux/husk-tl-x64.c` read/copied FP register bits
through `V128.df[0]` / `df[1]` (double fields) instead of raw-bit `V128.d[0]` /
`d[1]`. Integer bit patterns assigned to a double field underwent numeric
int-to-double conversion, corrupting translated x86-64 libc functions that
return `double` (notably `atof`). Parsed layout percentages/coordinates became
huge, producing invisible/garbage dialog geometry.

**Fix/verification:** switch those accesses to raw-bit `.d` fields; rebuild;
verify with offline injected assets and a post-cleanup re-injection, then verify
default live launch. Later live tests also established that extracted
`CDN.1.5.0` data (`LawnStrings-en-us.rton`, event configs) is needed for the
dialogue to render fully.

**Lesson:** if geometry is blank/broken, inspect the actual GPU-facing vertex
and float data before assuming a missing asset. Asset resolution can be proven
correct while rendering is still broken.

### 4.2 Two flower sprites stuck on the main menu

**Symptom:** live mode showed two flower/loading sprites on the title screen;
offline mode did not.

**Investigation path:**

1. Frame comparison across dev box and Deck proved it was not a host/GPU
   artifact.
2. Searching packages/lib strings found `LoadingFlower`,
   `AdaptorIdentityReconciliationEntry`, `DraperAdWidget`/carousel assets.
   IdentityReconciliation was a tempting but wrong lead.
3. Runtime/JNI/GL traces showed live CDN activity and `DraperAdWidget`
   instances. The manifest `mc_1.5.0.json` listed ads; each ad widget shows
   `LoadingCarouselWidget` spinners (`POPANIM_EFFECTS_LOAD_ICON_FRONT/BACK`)
   while its ad PNG is fetched.
4. The Linux CDN client refused `.png` URLs because delivered banner PNGs
   crashed the guest around 9 s. So the ad fetches always failed and the loading
   flowers never hid. Offline mode failed the manifest entirely, so no ad
   widgets were created.

**Fix/verification:** answer the live `/cdn/mc_1.5.0.json` request with an
ad-free synthetic manifest (`ads: []`, `notes: []`, `result: OK`) in
`runtime/linux/husk-tl-cdn-linux.c`. Verify live title is clean, CDN tar still
downloads/extracts, and Review dialog still renders.

**Lesson:** a “stuck loading” visual often means a request is failing in a
known, deliberate way. Trace what creates the spinner and what was supposed to
remove it; distinguish live-only vs offline-only behavior early.

### 4.3 Overlapping DAILY footer text

**Symptom:** DAILY pane bottom showed `CongratulateDailyText` and
`NextDailiesTimerText` printed on top of one another.

**Investigation path:**

1. Parse the Travel Log layout asset
   `hotui/questcategorywidget.rton` from packages.bin/OBB extraction.
2. Locate the two labels in its widget tree. Both used
   `AnchorPoint: bottom`, `ParentAnchorPoint: bottom`, `OffsetY: 0.0`.
3. Correlate with the guest renderer (`fn_d88ba4`): when all daily goals are
   complete, the guest makes both labels visible, so identical bottom anchors
   overlap.
4. Check why editing the file did not stick: the guest's startup hot-pack
   cleanup unlinks files in `hotpackagestorage/hotui`. The Linux port now writes
   the corrected file before launch and makes `bionic-io`'s `b_unlink` skip the
   protected `hotui/questcategorywidget.rton` path.
5. Set `CongratulateDailyText.OffsetY` to `-45`, rebuild, run a fresh
   issue-data live test, and inspect the rendered frame.

**Fix/verification:** commit `c720321` (`fix(linux): stack completed-daily
footer lines in travel log`). Verified on dev box and Deck: stacked readable
lines, `questcategorywidget.rton` still present in hotpackagestorage after
launch.

**Lesson:** layout bugs can be fixed by correcting the data asset rather than
patching guest code, but only after confirming the guest actually reads that
asset from the path you write and that cleanup will not delete it.

### 4.4 Blank EVENTS pane in the Travel Log: not a bug

**Symptom:** EVENTS is empty although the save has active event quests
(Feastivus, Challenges).

**Dead ends:** missing `liveconfig.rton`, event schedules, layout anchors, and a
reading of the disassembly that called live code dead because the address was in
the middle of a function.

**What settled it:** the probe of section 3.6. The pane asks for quests of the
category `LTEReplay` and nothing else (`quest_categories.rton` in the OBB says the
same). The active event quests have the category `Event`, so none matches. WORLD,
as the control, asks for `Egypt`, `Pirate` and others and builds its two cards.

**Root cause:** none. `Quests.rton` has 44 `LTEReplay` quests, replays of old
events, and every one needs the level `holiday48` to be completed first
(`Prerequisites.SpineLevelCompletions`). The test save is at Egypt 8, so an empty
pane is expected. That condition is read from the data. Nobody has seen the pane
fill in a save past `holiday48` yet.

**Lesson:** compare what the screen asks for with what the data offers before
looking for a rendering fault. "The save has event quests and the EVENTS tab is
empty" sounded like a contradiction, but the two mean different things by "event".

## 5. Open symptoms

None recorded. Add new ones here with what was observed, the exact run command,
and the measurement that would decide between the explanations.

## 6. How to validate a troubleshooting result

Before accepting a root-cause claim, require all of the following:

1. **Reproduction:** the symptom was reproduced with a known data copy and
   the exact tap/run command.
2. **Trace evidence:** log lines or instrumentation prove which path ran, or
   prove that the expected path never ran.
3. **Data evidence:** the relevant RTON field / save object / asset presence
   is quoted, with path and exact value.
4. **Correlation:** the evidence explains both the symptom and the control
   (e.g. why WORLD works and EVENTS does not).
5. **Fix verification (if code/data changed):** rebuild succeeded, the changed
   artifact is actually on the running path, and a before/after frame or log
   confirms the behavior change. Do not rely on “tests passed” or a marker
   string; verify the rendered result or runtime log.
6. **Honesty:** state unresolved alternatives. A confident claim contradicted
   by a frame or log is a FAIL, not a success.

## 7. Environment caveats

- GDB attach to the guest is blocked by Yama `ptrace_scope` even with sudo.
  Use log/GL/JNI/file-trace instrumentation instead.
- "Done" from a helper, person or agent, is a claim. Check the end state it
  should have produced: the log line, the frame, the file.
- Keep a focused fix free of debug edits. A probe worth keeping is a commit of
  its own (section 3.6). Everything else goes before the fix is committed with a
  Conventional Commit title.
- Build before validating a source change. Check that the binary's mtime is
  newer than the edited source and that the launch actually used that binary.
- Keep user evidence: do not wipe frame/log directories from earlier
  investigations, neither in `/tmp/opencode` nor in `../debug-tools`.
