# Changes from Ishimura Patch

[← Back to the README](../README.md)

Marked `GLIDEPATH` in the source. Release notes for players are on the
[Releases page](https://github.com/Simon3Sarkis/glidepath/releases).

## 0.8.1

- Antivirus programs (2026-12-23). The 0.8.0 DLL is flagged by 11 of 70 on VirusTotal eight days after its release, the same DLL
  with version information by 2 of 68 after three days, and Windows Defender takes that one away ("Contebrew.A!ml", a guess by
  its machine learning). Since 17:00 that day it also takes the 0.8.0 DLL from GitHub away ("Posilod.CA!cl", a verdict from its
  cloud). What changed:
  - The DLL players get leaves out the tools that are only for finding causes (`keyprobe.cpp`, `gpudiag.cpp`, `scachelog.cpp`,
    `bench.cpp`, `input.cpp`, `functimer.cpp`, `w3rt.cpp`, the shader scout's log): a fifth of its code, 1.80 MB before and
    1.44 MB now. No switch in the Manager used them. `build.bat dev` builds the DLL with them; its log says "dev".
  - `glidepath-precompile.exe` leaves out the reader for a game's own shader files (`build_precompile.bat dev` has it), 423 KB
    before and 255 KB now. It has a manifest, so folders and Windows user names with any letters work ("Prepare shaders" failed
    there), runs at lower priority, and starts its copy from the app's own folder instead of %TEMP%.
  - The key for the benchmark, the stats panel or a mark is only looked at while the game is in front.
  - Both programs have a checksum and name their debug file (`glidepath.pdb`, kept with the build), so a player's crash address
    can be looked up. The DLL also calls itself `glidepath.dll` in its export table; until now it said `winmm.dll` there. The
    Manager's exe is no longer compressed.
  - `tools/release_check.py` also asks Windows Defender, and refuses development builds and recipes with shader code in them.
- **The log no longer holds the titles of other windows.** From 0.6.9 to 0.8.0 `glidepath.log` got the title of any window that
  came in front of the game: a web page, a mail, a chat. Now it only says that another window came to the front (with "Diagnose
  stutters" on also the program's name), and "Export report" takes the titles out of older logs.
- Shader recipes never hold shader code any more, nor pipelines that need a layout with shader code in it: a game, or the
  upscaler in it, can hand over a whole compiled shader as a pipeline's layout, and that went into the recipe (16 in Khazan's).
  Khazan's and Lies of P's recipes are gone, their setups don't use them.
- Lies of P: `Ahead` and `SuballocateZeroed` are off, as in the Nexus downloads since 2026-12-20, because a player's game stopped
  while loading a save (issue 6). Correction after the release: that player's logs show the same stop with both off, so this
  doesn't fix it. The cause isn't known yet.
- DLL: the keys Insert, Home, End and Scroll Lock work. The Manager has offered them since 0.5.6, and pressing them did nothing
  (Pause can't be read this way and is off the list).
- DLL: safe mode also switches off `AheadLibrary`, `SuballocateSystemBuffers`, `TimeSliceBeforeMatchStart`, `[UE.Live]`, `[Mono]`
  `GCParams` and `Diagnose`, which kept running, and tries the troubleshooting tools back like every other part. A start with
  Glidepath switched off keeps the log of the session before it.
- DLL: `[UE.Live] DumpAfter = 0` really writes no list, and is the built-in value now (it was 60; 0 still wrote one after 5 s).
  NVIDIA's shader extension is found in older shaders (SM 5.0 / 5.1) at the right register. The log says "cold driver cache
  rebuilt" only when building took long per shader, which limit ended the keeping of ray tracing pipelines, and the card and
  driver also on cards without memory pools (GTX 10 and older).
- Glidepath Manager:
  - "Shaders are ready" after playing: a session builds every recorded shader too. Only a new graphics driver or card, or an
    emptied cache, asks for them to be prepared again. The driver has the name its maker gives it (610.88, not 32.0.16.1088).
  - A driver installed while the app is open is noticed. One game that fails doesn't stop the others from being prepared, a run
    that stopped halfway isn't "ready", and shaders recorded with an older version of the game aren't offered.
  - Back from a game, its page shows the session that was just played.
  - When an antivirus took Glidepath's file, the app says so and how to get it back; before, it said "not installed", or
    "Build it with build.bat first". An update the antivirus blocks leaves the game the version it had.
  - An older version an antivirus has blocked can't be read or copied any more, but it can be replaced: "Update games" does that,
    and puts Glidepath back into the games it was taken out of (it asks first where a game has anti-cheat). In the download the DLL is `dll\glidepath.dll` now: 0.8.0 copies
    every file it is about to replace, so its update would have stopped at its own blocked `glidepath.dll`.
  - The Overview says when a game doesn't use its tested setup, with a button for it, and shows safe mode, DirectX 11 games and
    extra fixes that stay on. The switch replaces "Everything off", and after "Clear everything" it brings the game's own setup back.
  - A setup made for this version also updates an older Glidepath in the game (CONTROL Resonant could crash with the old one);
    a locked game is asked about first, also when its glidepath.ini or DLL is missing.
  - "Tune for my PC" leaves shader settings off that the tested setup has off, and doesn't suggest a bigger upload pool on small
    cards. A stutter test doesn't start while Glidepath is off.
  - The ⋯ menu holds six or seven entries, the rest comes with "Show advanced"; "Put my old settings back" and "Export report"
    are in it. Extra fixes (Black Myth: Wukong) are asked about one by one, and their console window stays closed.
  - Updating games, reading big recordings and comparing sessions no longer hold up the window or list differences that aren't.
  - The other languages: the questions before uninstalling or clearing a game and every "Couldn't ...: " message came out in
    English, and texts put together from several came out half translated. `tools/tunetest` checks all of them now.
  - Opening another game during "Look for games again" no longer jumps back, or loses what was typed. A game the search found but
    doesn't show (DirectX 11) can be added with **+**; before, it was "already in the library".
  - A game's own setup is what the stutter analysis goes by: it doesn't offer what that setup leaves off after testing (Lies of P).
- Profiles, documents: game notes are two short sentences and the same everywhere, warnings and wrong comments corrected,
  `glidepath.default.ini` explains every setting a setup or the Manager uses and is in the download,
  `THIRD-PARTY-NOTICES.txt` is new.
- Simpler game profiles (2026-12-21). Every game keeps exactly the settings it had:
  - A profile lists only what differs from the DLL's built-in values, with one plain line on what each setting does. A line
    that isn't there means the built-in value. RE4: 45 settings before, 17 now; High on Life 43, now 12.
  - One setup per game, `profiles/<Game>/<Game>.ini`. The eleven "Option B" and similar files are gone: most only switched
    stand-in shaders on or off, which is a normal setting in the app. They're in the git history.
  - New `tools/profile_check.py`: finds lines that repeat a built-in value, settings the DLL doesn't know, app defaults that
    differ from the DLL's, and a built-in value that changed since the profiles were checked (`tools/dll_defaults.json`).
- Simpler Glidepath Manager (2026-12-21):
  - A game's page opens on **Overview**: Glidepath on or off, whether the shaders are ready, whether the memory use fits this
    graphics card, and how the last session went. Settings, Sessions, Shaders and Game info appear with **Show advanced**.
  - Install, Update or Play is the one button that stands out; the rest moved into the **⋯** menu.
  - In Settings, the fine-tuning settings are folded away in every group.
  - "Tune for my PC" also leaves off what a tested setup leaves at its built-in "off".
  - The stutter analysis no longer suggests two different values for the largest piece of graphics memory at once.
- Bug fixes in the DLL after a read-through of the whole code (2026-12-21). Tested offline only, not played yet:
  - `ue5.cpp`: a full disk while the game's Engine.ini was written could swap it for half a file; now the game's own file
    stays. Lines longer than 1023 characters are written back whole (they were cut).
  - `pso.cpp` / `rtpso.cpp`: a recording that doesn't fit in memory is skipped for the session instead of crashing the game
    or being deleted. New `[Shaders] MaxRecordingMB = 2048`: how big glidepath_pipelines.bin may get (ray tracing: 1 GB,
    fixed). Ray tracing records cut short by a full disk are taken back off, as the others already were.
  - `rtpso.cpp`: at most 20,000 ray tracing state objects of the game's are kept, 500 of them grown from another; there was
    no limit. Most seen in a game so far: 2,492.
  - `glidepath.cpp`: the freeze report asks only fences it keeps alive; a wait of more than 5 s for the render target clears
    no longer reuses a command list the graphics card is still running; shaders are prepared without a wait when Glidepath
    finds a device the game made before the hook (one of the two ways it finds it was missed).
  - `pso.cpp`: `AheadLibrary` no longer switches itself off over a shader with more than 16 constant buffers.
  - `uearchive.cpp`: a shader archive too big for the free memory is skipped.
  - `safemode.cpp`: a settings file without `[UE] Enabled` counts as off there too.
- Bug fixes in Glidepath Manager (2026-12-21):
  - "Install" uses the setup that is shown (Lies of P: it wrote the other one of the two), keeps the player's changes, and
    every undo has its own dated copy of the settings (last ten).
  - Settings files are read as Windows reads them when a key or section is in there twice, and are written in one go.
  - A game pack can only bring the settings a pack is meant to have; anything reaching outside the game's folder is dropped.
  - Anti-cheat is looked for by more names, two folders deep, and in games added by hand.
  - Uninstall removes all of Glidepath's own files (recorded shaders and benchmark runs stay unless asked).
  - Safe mode's "Keep these off" uses the DLL's own list; `tools/release_check.py` compares the two.
  - A tuning run counts only if the game was started again after the change. A changed graphics card asks for the shaders to
    be prepared again. The update is checked against GitHub's SHA-256.
- `glidepath.default.ini` has the sections and settings it was missing (`[Overlay]`, `[Benchmark]`, `[Prefetch]` and others).
- The log line for a pipeline a game thread had to wait for now says, for a compute pipeline, why it wasn't built
  ahead: shader not found in memory yet, queued but not built yet, built with another layout, or no layout known
  (Witchfire run 2: one compute pipeline held the RHI thread 21 ms in play and nothing said why). Offline test
  `shapetest` with Witchfire's settings: the reasons show; with time to build ahead nothing waits. Log only.
- `[Advanced] CacheCores` is never switched on for the player any more: the Manager's "Tune for my PC", its
  suggestions and the stutter analysis no longer offer it, and every game profile has `CacheCores = 0` (13 had `auto`).
  Windows' Game Bar already keeps games on the V-Cache cores; the setting stays in the Manager for anyone who wants it
  by hand. Profiles only change what a new install or "Apply" writes: games already set up keep their own file.
- `pso.cpp` / `readymsg.cpp`, `[Shaders] PreloadMessageGame = 1` (new, off by default, needs `PreloadMessage = 1`):
  the shader message also shows while the game compiles 40 or more pipelines a second itself, on any thread, stand-ins
  included - "Preparing shaders..." without a percentage (how many are left can't be known), then "Ready to play".
  Witchfire (UE 4.27), cold first launch 2026-12-14: the main menu compiled the game's shipped pipeline cache, about
  31,000 requests in 70 s, on its high-priority task threads, with frames of 0.1-1.7 s; 0.8.0 only counted a game's
  compiles on low-priority threads and only with `AheadDuringCompile`. `tools/readytest` has the no-percentage case.
  Not yet played.

- `profiles/Townfall` (Silent Hill: Townfall, UE 5.6): two engine settings in `[UE.SystemSettings]`, both profiles.
  `r.pso.PrecompileThreadPoolThreadPriority=4`: on a cold first launch (2026-12-14) the drops the player marked when a
  new area streamed in were 16-26 pipeline builds at once on the game's own `PSOPrecompilePool` (24 threads = 75% of a
  32-thread CPU), with the game using 20-30 of 32 processors in those frames against about 8 normally. The pool runs at
  below-normal priority (default 2, read in `FPSOPrecacheThreadPool::Get` when the pool is first made), the same as
  the engine's background workers that run render and physics tasks; at 4 (lowest) those tasks go first. Second cold
  run: frames of 17 ms or more 22 -> 12 a minute, 14 ms or more 55 -> 41; no marked drop held a shader build.
  `gc.AllowIncrementalReachability=1`: one of the two drops marked in that run was the garbage collection the engine
  forces right after a level streams out (`FLevelStreamingGCHelper::PrepareStreamedOutLevelForGC`, a ~21 ms frame);
  1 spreads its reachability pass over several frames (default 0, experimental in the engine). Played once with it
  on, no crash. Still left: navmesh tiles rebuilt when an area streams in (`FRecastTileGenerator`) and a 0.2-0.27 s
  freeze about 10 s after a level load (game thread waiting on its tick tasks, cause not known yet).
  Townfall reads the Engine.ini Glidepath writes (the BLAS budget of 50,000 triangles shows in every run) even though
  the file is gone after the game exits.

## 0.8.0

- `glidepath.cpp`, the log: a line logged while the game runs is no longer written to disk by the thread that logs it.
  It waits in memory and a writer thread puts it in the file within 50 ms; at exit, when a crash is noted and before
  the log is read back (F8 capture, crash file) everything waiting is written first. Black Myth: Wukong, 2026-12-14,
  with the GPU diagnostics on (about 200 lines a second): 39 frames of 14-20 ms in five minutes of play each held one
  write of 4-8 ms on the RHI thread (`h_Present` > `OnFrame` > `Log` > `fflush` > `WriteFile`) - small hitches of
  Glidepath's own making. `[Advanced] LogDirect = 1` brings the old way back. Checked with `listtabletest_sys` and a
  line per frame (1,759 frames): 1,977 lines with the writer thread, 1,976 straight to disk, all in time order, the
  last line there at exit; `shapetest` with Wukong's settings and `cleartest` unchanged. Not yet played.
- `mono.cpp`, `[Mono] GcLog = N` (new, off by default): a "MONO GC:" line for every collection of Mono's garbage
  collector that takes N ms or more - when, which thread, which generation, Mono's own reason ("Nursery full",
  "Minor allowance" = a major collection starts, "Finish concurrent collection", "user request") - and a summary per
  reason at exit. Black Myth: Wukong, third cold run (2026-12-14): the stutter the player marked at a boss's death was
  four frames of 35-41 ms in one second; in two of them the game thread was inside the collector (a major collection
  starting, then finishing half a second later - asked for by an allocation, not by the game), which the sampler can
  show but not time. The one function every collection goes through is found by the text "Concurrent start".
  `tools/monogctest` (Wukong's exe mapped, not run): entry found at the place the recorder's stacks name; the detour
  with a stand-in collector logs 5 of 6 collections at a 3 ms limit and sums all 6.
- `gpudiag.cpp`, `[Diagnostics] GpuListOps`: a clear through an unordered-access view that takes 1 ms or more gets a
  "GPU SLOW CALL" line with what was cleared. Same run: one such call held the RHI thread for 11 ms while the driver
  asked Windows for a new allocation (39 ms frame); the line names the buffer next time. `tools/cleartest`: 50 uint
  and 50 float clears through the timed calls read back right.
- `pso.cpp`, compute build-ahead by shape: a shape kept four layouts and the most-seen one had to outweigh all the
  others together. Black Myth: Wukong's upscaler makes its compute pipelines in the first three seconds, each with a root
  signature of its own; six of them in one shape and seven in another filled the four places before the engine's own
  layout came, so those two shapes never got a layout and 789 of the file's 10,852 shaders waited for their exact
  bindings. Second cold run (2026-12-14, with `AheadDuringCompile`): the only compute pipelines still compiled on the
  RHI thread in play were five of that shape (13-15 ms each, one of them marked by the player). Now a shape keeps 16
  layouts, a new one takes the place of a one-off when they are full, and the most-seen is compared with the next one.
  Replay of that run's recording: file shaders left waiting 393 -> 136, none queued with a wrong layout.
  `tools/shapetest` (a plugin's pipelines first, then the engine's, then 200 file shaders asked on the drawing thread):
  6 plugin pipelines - waited for 199 of 200 before, 0 now; 3 plugin pipelines - 0 before too. Not yet played.
- `pso.cpp`, `[Shaders] AheadDuringCompile = 1` (new, per game, off by default), for games with a shader compile screen
  of their own. Black Myth: Wukong, first launch with every cache empty (2026-12-14): the game compiles 56,000 pipelines
  on low-priority threads for three minutes, and the build-ahead of its compute pipelines stood back for every one of
  them - 3,000 of 10,457 built when the screen ended, the rest done 30 s into play, and each one the game needed
  before that was compiled on its drawing thread (26-30 ms, the stutters the player marked). With the option the
  build-ahead only stands back for a pipeline a frame may be waiting for, and uses up to `AheadThreads` threads while
  the screen runs. `tools/duringtest` (a small game: 30,000 pipelines on 8 low-priority threads for 25 s, then 200 compute
  pipelines asked on its drawing thread): waited for 199 of 200 (worst 49 ms) without it, 0 of 200 with it; the game's own
  screen makes as many pipelines either way. `[Shaders] PreloadMessage` covers this work and the game's screen when the
  option is on ("Ready to play" 4 s after the last of it), and now logs why it wasn't shown. Not yet played.
- `rtnowait.cpp`, `[Shaders] RayTracingBuildPriority` now also finds its place in engines that build ray tracing shader
  collections as task-graph tasks (Unreal Engine 5.0: Black Myth: Wukong; also found in Hellblade II and Stellar Blade,
  where it is off). Same cold run: both foreground workers and the background ones inside the driver's ray tracing
  compiler for 30-80 ms while the render thread waited for a worker (34 and 46 ms frames). The task's setup stores
  where it wants to run (`AnyHiPriThreadHiPriTask`); that becomes a background priority. `tools/rtpriotest` maps a game's
  exe without running it and shows what would be changed. Not yet played.
- `glidepath.cpp`: a pipeline built on a thread a frame may wait for gets its `PIPELINE:` line from 10 ms (was 30) and
  those lines are counted apart, so a compile screen's background builds can't use them all up before play begins.
- CONTROL Resonant profile: `[Environment] MIMALLOC_PURGE_DELAY = -1`, and stand-in shaders on. The game's memory library
  (mimalloc) hands unused memory back to Windows on the thread that happens to free it, the drawing or the main thread:
  `VirtualFree(MEM_DECOMMIT)` for 6-9 ms, a single 21-26 ms frame in a 9-10 ms game, three times in each of two play runs.
  With the switch, played on 2026-12-14: no such call in any report, and no frame over 17 ms in 100 s of play (1 in 100
  over 13 ms). `[Fix] DeferVirtualFree` doesn't cover it: it only moves `MEM_RELEASE`.
- `corepin.cpp`, `[Advanced] CacheCores = pin` (new, per game, not a default): the game is held to the big-cache half of a
  two-die Ryzen X3D and each busy thread gets a processor of its own there. Found on 2026-12-14: one
  `SetThreadGroupAffinity` call - Unreal Engine 5 places its threads with it - takes a thread out of the mask `CacheCores`
  sets, and Windows then lifts the mask for the whole process (Black Myth: Wukong and CONTROL Resonant ran on the other
  half after a restart). And where the mask does hold, Windows keeps that half parked unless it has decided the program is
  a game, and packs the game onto a core or two. `tools/corestest` (a small game: a main thread, 10 workers, 40 light
  threads, 30 s, Windows not in game mode): frames later than their 7 ms - Windows alone 0, `CacheCores = 1` with an engine
  that stays 2 to 28, `pin` 0 (1 in one of eight runs) with all the work on the big-cache half. Not yet played.
  The Manager keeps a hand-set `pin` or `split` instead of saving 0.
- Resident Evil 4 profile: `SuballocateRenderTargets = 2`, `DlssSpares = 1` and `DlssSpareList = 1024 1024 1024 1024 5 2`, the
  setup played on 2026-12-14 with the RE4RS mod. Looking through a sniper scope went from 50-53 ms the first two times and
  24-27 ms after that to 18 and 13 ms, then 10-12 ms, where a frame normally takes 7.
- `glidepath.cpp`, pooled render targets: a batch keeps its targets alive until the graphics card has run their
  initialization. They were let go as soon as the batch was handed in; with `SuballocateRenderTargets = 2` (new in this
  version, never released) a game that destroyed a target in that moment hung the graphics card - `tools/rtzerotest` with
  hold -1 shows it within three bursts. With 1 the same test ran fine before and after. Only one device's targets are
  pooled now (a second card's stay with the game), and `glidepath.default.ini` documents the option.
- `nvext.cpp`, `pso.cpp`: when the driver turns down the switch for NVIDIA's shader extensions on a background thread, the
  stand-in's pipeline is not built at all (what it draws stays hidden) and later ones are left to the game's thread; it
  was built without the extension, which compiles wrong with no error. A shader's named binding list is read before the
  unnamed one, whatever their order in the file.
- `pso.cpp`: eight instead of four different functions per command list call can be hooked before stand-ins give up.
- Manager: "Also cover full-screen images" has three choices, so a profile's `SuballocateRenderTargets = 2` is shown and kept
  (it was read as "on" and saved as 1).
- `dlssspare.cpp`, `[Fix] DlssSpares`: DLSS instances for small extra views are made at launch and handed over when asked
  for. Resident Evil 4 with the RE4RS upscaler mod makes a 1024x1024 DLSS instance the first time you look through a
  sniper scope and another on leaving it, on the drawing thread: about 25 ms of a 44 ms frame each time (2026-12-14).
  NVIDIA's library is hooked, not the mod or the game; a spare is made by repeating the caller's own call with only the
  sizes changed, so its other settings are the caller's. Sizes come from `DlssSpareList` and from `glidepath_dlss.txt`,
  where each small instance made during play is noted. In the test 0.03 ms instead of 30, and the pictures that come out
  are the same. Played 2026-12-14: the first look through the scope 18 ms instead of 43, leaving it 13 instead of 38.
  Test: `tools/dlsssparetest`.
- `glidepath.cpp`, `[Fix] SuballocateRenderTargets = 2`: screen buffers from the pool that the game asked for zero-filled also
  start empty, cleared on the graphics card before their first use. With 1 they can hold an older picture, which a game that
  counts on empty ones may show. For Resident Evil 4, which makes about 42 of them (215 MB) in one frame each time you look
  through a sniper scope: 24-27 ms frames in a 7 ms game (2026-12-14). In the test such a burst takes 1.3 ms instead of 17.
  Played 2026-12-14: 10-12 ms instead of 24-27. Test: `tools/rtzerotest`.
- `pso.cpp`: no crash at the first stand-in with newer D3D12 runtimes. From D3D12Core 1.619 on, a command list has a function
  table of its own in memory that is freed with the list, and drawing calls in it go straight to the driver. Glidepath read that
  table from a test list it had already released. When another thread had reused the memory, the pipeline call stayed unhooked
  and the first stand-in reached the graphics driver. CONTROL Resonant crashed that way in one launch out of three (2026-12-14);
  The Witcher 3 ships such a D3D12 too. The hooks now go in while the lists still exist, and stand-ins stay off if one is missing.
- `gpudiag.cpp`, only with `[Diagnostics] GpuTimer` on: a queue's clock is only read during the game's own call on that queue
  (a crash when the game had destroyed the queue), and a list's own function table is no longer remembered.
- `asbatch.cpp`: `BatchAccelBuilds` stays off with those D3D12 runtimes, where some calls it has to see go past it.
  Test for all three: `tools/listtabletest`.
- `nvext.cpp`: shaders that use NVIDIA's extensions are built right in the background. The game tells the driver which
  register they use just before it creates a pipeline; Glidepath built its own copies (preload, stand-ins, repairs) without
  that, and the driver compiled them wrong without an error. Black Myth: Wukong hung the graphics card as the world appeared,
  from the second launch on (2026-12-14; not yet played with the fix). In every release since 0.7.4. Glidepath now reads the
  register from the shader, so existing recordings keep working. CONTROL Resonant, The Witcher 3 and Phantom Blade Zero have
  such shaders too. Until the update, `[Shaders] RayTracing = 0` avoids it in Wukong. Test: `tools/nvexttest`.
- The Medium gets a tested setup: played on 2026-12-13 with ray tracing on and every shader cache emptied; in a minute
  and a half of play six frames over 20 ms, the longest 28.5 ms. One shot still drops from 115 to 59 fps for 1.5 s: a ray tracing
  pass that takes 12.7 ms on the graphics card there instead of 5.3. New for it, all off by default:
  - `skytimer.cpp`, `[Fix] SkyRecaptureOnChange`: the game's 3 second timer for a new picture of the sky only counts when the
    sky, the level or the place changed (22-36 ms frames). Test: `tools/skytimertest`.
  - `reflspread.cpp`, `[Fix] ReflectionUploadsPerFrame`: a level's reflection captures are uploaded over several frames, and the
    texture that holds them comes from memory made ready ahead (22-25 ms frames). Test: `tools/reflspreadtest`.
  - `rtkeep4.cpp`: `[Shaders] RayTracingKeepPipeline` for Unreal Engine 4.25, where a light finds its shader by its place in the
    list (a 44 ms frame). Test: `tools/rtkeep4test`.
  - `asbatch.cpp`, `[Fix] BatchAccelBuilds = 2`: size read-backs and texture uploads between ray tracing builds no longer split
    them up (1 works as before). Test: `tools/asbatchtest`.
  - `uearchive.cpp`, `pso.cpp`, `[Shaders] AheadPostMaterials`: the full-screen effects made from the game's own materials are
    built at the title screen too (8-30 ms each). Test: `tools/postmattest`.
- Lies of P profile: the setup play-tested on 2026-12-13 after emptying every shader cache (no frame over
  11 ms after loading). `AheadLibrary = 1` (a 29 ms shader build) and
  `r.DistanceFields.ForceMaxAtlasSize=1` (20-25 ms frames when the distance field texture was packed again).
- `ue5.cpp`, `[UE] GameFolderFile`: writes the engine settings into `<game>\Config\UserEngine.ini` for games
  that never read the player's `Engine.ini` (Lies of P). The older Lies of P engine settings never reached the
  game and are gone from the profile. Offline test: `tools/uefiletest`.
- `uearchive.cpp`: `[Shaders] AheadLibrary` also works when the pak's index is encrypted (Lies of P). The pak is
  walked from file to file and the engine's shader archive is told by its contents; no key is used. Archives that
  are themselves encrypted are still left alone.
- FINAL FANTASY VII REBIRTH profile: `[Shaders] AsyncEffects = 1`, so a new object no longer holds a frame
  up while its shader is built (a 52 ms frame). Play-tested on 2026-12-13 with 0.7.8 and empty shader caches.

## 0.7.9

- Manager, `VersionKeepService.cs`: lock a game to its Glidepath version, go back to the version before
  the last update, and choose the games in "Update games" (`UpdateGamesWindow.xaml`).
- `skylight.cpp`, `[Fix] SkyLightNoWait` (off by default, on in the Cronos profile): sky light captures
  don't wait for the GPU any more (27-39 ms frames in Cronos). Offline test: `tools/skytest`.
- `rtkeep.cpp`, `[Shaders] RayTracingKeepPipeline` (off by default, on in the Cronos profile): frames don't
  wait for a new ray tracing pipeline when a light function material is loaded or unloaded (20-40 ms frames
  in Cronos, each one a pipeline made from scratch). Offline test: `tools/rtkeeptest`.
- Cronos profile: the setup play-tested on 2026-12-13 after emptying every shader cache (stand-ins on,
  256 MB memory blocks, files loaded ahead, both fixes above).
- Manager, "Tune for my PC": memory settings sized for every card from 4 to 16 GB (before, 8 GB cards
  kept 256 MB blocks and 10-16 GB cards got no limits at all). Below 12 GB a game's own engine settings
  lose their bigger memory pools, and below 16 GB Wukong's texture pool takes at most a quarter of the card.
  A pool that filled the card in the last session shrinks in games with a tested setup too. Settings a
  tested setup has off (engine settings, `Hold`, `RaiseCopyQueue`, `Record`, `Preload`) stay off. Test:
  `tools/tunetest`, every profile with every card size.
- Manager: the same video memory limits are applied when Glidepath is installed in a game, when a pack is
  installed and when another ready-made setup is chosen (cards up to 16 GB). Settings the player changed
  before installing stay, and updates still change no settings.
- Black Myth: Wukong play-tested with empty shader caches (no setting changed); notes updated.

## 0.7.8

- `uearchive.cpp`, `pso.cpp`: `[Shaders] AheadLibrary` reads an Unreal Engine 4 game's
  own engine shaders from its pak files on the player's PC and builds the compute ones at the
  title screen; `AheadLibraryGraphics` does the same for the full-screen graphics passes, and
  `AsyncEffects = 2` adds decals to the stand-ins. High on Life gets a tested setup with all three.
- `pso.cpp`, `glidepath.cpp`: `[Shaders] PreloadSpareCores` builds the recorded pipelines on
  the cores a Ryzen X3D game doesn't use, one processor per thread; `PreloadNeededFirst` builds the
  ones a frame had to wait for first and the huge compute shaders last.
- `readymsg.cpp`: `[Shaders] PreloadMessage`, "Preparing shaders 62%" and "Ready to play" in a
  small window of its own, only while a cold start is still building.
- `directviews.cpp`: `[Fix] DirectStreamViews`, RE Engine streaming descriptors past a
  `d3d12.dll` mod's device (RESIDENT EVIL 4 with RE4RS).
- Fixed: a crash at the first frame when RivaTuner draws on
  Glidepath's hidden probe window (WILD HEARTS); a freeze with DLSS Frame Generation (FINAL FANTASY VII
  REBIRTH); Glidepath's own hitch recorder and shader search taking time from the game's cores.

## 0.7.7

- S.T.A.L.K.E.R. 2 gets a tested setup. `[Fix] KeepExtraDevices` keeps the extra
  D3D12 devices a game makes after its main one (releasing one took the shader cache it
  shares with the main device down: a crash or black screen at launch);
  `[Fix] PrebuildWidgets` builds named screens (Stalker 2's bag and PDA) during the loading
  screen, so they don't stutter the first time they open. `[Diagnostics] Diagnose` writes a
  CAUSE line for each stutter and the Manager names the cause and the fix;
  `[Diagnostics] ShaderCacheLog` and `CacheKeyLog` (`keyprobe.cpp`) are for development.
  Background shader builds pause while the game creates a device; exe scans read only
  readable memory. `glidepath-precompile.exe --library` (experimental, not used by the
  Manager) reads the game's own Unreal shader library.

## 0.7.6

- A new `glidepath.ini` starts with only shader caching on (`[UE] Enabled`,
  `[Fix] Suballocate`, `RaiseCopyQueue` and `[FrameRate] TimerResolution` are off unless a
  setup turns them on); `[Glidepath] Enabled = 0` turns everything off. `[UE] Enabled = 0`
  now takes Glidepath's lines back out of the game's Engine.ini (they used to stay, also
  when the game had rewritten the file without Glidepath's marker lines). Khazan's
  essentials are the setup it ran without stutter with: building shaders ahead, holding
  shaders and the extra memory pool kinds are off (they gave frame-rate bumps at the first
  load); the full setup is still there as a ready-made setup.
- `rtnowait.cpp` (off by default): `[Shaders] RayTracingBuildPriority` runs Unreal's
  ray tracing pipeline builds at a lower task priority, so the game's own background work
  isn't queued behind them (Phantom Blade Zero's loading freeze: `= 3`).

## 0.7.5

- `gcpurge.cpp`: `[Fix] GcIncrementalPurge` turns the full object purge Unreal asks for
  (menus, map changes) into its normal gradual purge, so it is spread over frames.
- `allocinfo.cpp`: `[Fix] CacheAllocationInfo` keeps the driver's answers to
  ID3D12Device::GetResourceAllocationInfo, which texture streaming asks on the game thread.
- `widgetlog.cpp`: `[Diagnostics] WidgetLog` logs the Unreal widgets a game creates
  and puts on screen, with timings, to name menu hitches.
- `pso.cpp`: `[Shaders] AsyncEffects` gives stand-ins to 3D passes with no vertex
  layout and to blended effects drawn onto the scene's HDR image; `tools/merge_recipes.py`
  merges recipe files from different recordings.

## 0.7.4

- Dead Space / Frostbite-only parts removed: engine settings in memory, the
  texture pool cap, the data read throttle, the development probe and the playtest
  mode (`glidepath_test.txt`). Reflex is left to the game.
- `rtpso.cpp`: ray tracing pipelines (CreateStateObject, AddToStateObject) recorded,
  built ahead at the next launch, and repaired where a game pairs them with the wrong global
  root signature; a shipped recipe (no shader code) lets a first launch build them too.
- `sweeplog.cpp`: `[Fix] AreaSweepFast` answers big Unreal area checks
  (`SphereTraceMulti` at one point against exact triangles) with the simple collision shapes
  first and exact triangles only where an object has none; `[Diagnostics] SweepLog` and
  `SweepBench` measure them.

## 0.4.1

- Stand-in pipelines pass the private data mods attach to pipelines on to the
  real pipeline (a D3D12 wrapper mod, RE4RS, crashed the game with it kept on the
  stand-in), and turn themselves off when a `d3d12.dll` mod runs on Windows' own D3D12Core
  (`[Shaders] AsyncWithD3D12Mod = 1` forces them on); the recorded pipelines file is moved
  aside only by the game itself (another program that loads the DLL, such as a game's crash
  reporter, could move it while the game was still writing it).
- The fix binds to the game's own device on the primary GPU (Unreal Engine makes a
  test device on every adapter first - an integrated GPU, or extra entries Windows lists for
  the same GPU, were picked up instead); a deadlock that left stand-ins compiling forever is
  fixed; only objects attached with `SetPrivateDataInterface` wait for the real pipeline.

## 0.4.0

- Stand-in pipelines (`[Shaders] Async`, `pso.cpp`); frame timing that falls back to
  the kernel's present calls when something else takes over DXGI's Present; a controller
  recorder for automated test runs (`input.cpp`, off unless `[Input] Mode` is set); the last
  launch's log kept as `glidepath.last-launch.log`.

## From the start

- Loads as `version.dll` or `winmm.dll` (`proxy.cpp`; export list generated by
  `tools/gen_proxy.py` from Windows' own DLLs) and passes their functions through.
- `ue5.cpp`: writes the game's `Engine.ini` at launch from `[UE.SystemSettings]`.
- `pso.cpp`: records the game's pipelines (CreatePipelineState, CreateRootSignature),
  preloads them at the next launch and hands back pipelines that already exist.
- Unreal Engine default settings (`glidepath.default.ini`) and one profile per game in `profiles/`.
