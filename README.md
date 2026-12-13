<p align="center"><img src="launcher/Assets/glidepath-256.png" width="128" alt="Glidepath icon"></p>

# Glidepath

**Based on [Ishimura Patch](https://github.com/lukeman3000/ishimura-patch) by lukeman3000.**
This is a separate fork, not Ishimura Patch and not an official version of it. See
[LICENSE](LICENSE) - Ishimura Patch's license, included unchanged as it requires.
Free for non-commercial use.

Unofficial fan-made tool. Not affiliated with or endorsed by any game's publisher,
developer, or engine maker.

Glidepath reduces **stutter in DirectX 12 PC games**:

- **Traversal stutter** - hitches while moving through the world, when the game asks for
  lots of new graphics memory in one frame.
- **Shader stutter** - hitches the first time something new appears on screen, while a
  shader is built.

In **DirectX 11** games (since 0.6.2) it gives the frame rate cap, frame times and
benchmarks, the in-game stats panel and the short frame queue; the stutter fixes are for
DirectX 12 only.

From now on this is the **one place for every game**. The per-game repositories stay up
for their old downloads but won't get new releases.

## Glidepath Manager

The download comes with **Glidepath Manager**, a Windows app that does the setup for you:

- finds every installed game (Steam, Epic, GOG, Ubisoft, EA, Battle.net, Rockstar, Xbox,
  common game folders and folders you add), works out which ones run in DirectX 12, and
  shows them with their cover art;
- warns before installing into a game that isn't DirectX 11 or 12 or uses anti-cheat;
- installs, updates and uninstalls Glidepath in each game with one click;
- **Setup** for each game: **Essentials (recommended)** is the default, the settings each
  game was tested with (for a game without a tested setup, shader caching only); other
  ready-made setups and shared packs are listed with it, and **Everything off** keeps
  Glidepath installed but doing nothing. **Clear everything** (⋯ menu) deletes every file
  Glidepath made for a game (settings, remembered shaders, recipes, logs, pack add-ons) and
  takes its lines out of the game's Engine.ini, keeping only the DLL with everything off;
- shows every setting in plain words, with a **(!)** button that explains what it does,
  its default, and when a change takes effect;
- shows what happened in your last session: average frame rate, 1% and 0.1% lows, worst
  frame, a frame-time graph, each stutter and its likely cause;
- **Why it stuttered**: sorts every stutter of the last session by its cause (loading,
  shaders being built, graphics memory requests, video memory running out, waits on the
  driver or Windows, or the game's own code) and says for each whether Glidepath can fix
  it, with a button for the setting that would help. It also spots **uneven frame
  pacing** (frames that take quite different times one after another) and suggests a
  frame rate limit at the rate the game holds 95% of the time, and sums up what the
  **hitch recorder** saw (what the frame thread waited on, what kept the other threads busy);
- **Optimize** (one click): sets the game's Glidepath settings for this PC (video memory,
  memory, processor) and for how the last session went, shows every change with its
  reason, and can undo it. Games with a tested setup keep their memory settings; those
  changes are offered as suggestions instead. After your next session it compares it
  with the last one before Optimize (lows, stutters per minute) and says whether the game
  got smoother, with **Undo Optimize** right there;
- **compares two sessions** (A/B test): play the same part twice with one setting
  changed and see which ran smoother and which settings differed, or compare the
  traversal fix on and off inside one session (switch it with F9 while playing);
- **Streaming and memory clean-up** for Unreal Engine games: engine settings that spread
  world loading and memory clean-up over many frames, with two ready-made sets: **Any
  PC** (no extra memory, safe everywhere) and **High-end PC** (adds bigger memory pools;
  the setup Glidepath is tuned with, offered when the PC has 12 GB of video memory and
  32 GB of RAM or more). You can also edit the lines yourself;
- **PC check**: reads the Windows and driver settings that matter for stutter (GPU
  scheduling, Game Mode, background recording, the driver's shader cache, page file,
  memory), whether your games sit on a hard drive or an SSD, which graphics chip games
  use on laptops with two, and how much video memory other programs already hold, and
  explains each one. It only reads; the buttons open the Windows page;
- **In-game stats panel** (In-game stats, off by default; F10 shows and hides it): GPU
  load, temperature and power, video memory, CPU, RAM, frame rate, 1% and 0.1% lows, a
  frame-time graph, Glidepath's memory pool, shaders built while playing and the last
  stutter with its cause. Glidepath draws it itself, so it works where RivaTuner's
  overlay doesn't, and next to it when both are on;
- **Benchmarks**: press **F7** in the game to record a timed run (60 s by default, with a
  chime at the start and the end). The Benchmarks tab puts up to three runs side by side
  in one chart (average, 1% low and 0.1% low per run, with the change against run 1),
  the numbers, and the settings that differed between them;
- **Auto-tune**: one run with your settings as they are, then the Manager changes one
  setting per run (only ones that make sense for the game and the PC) and keeps it when
  the 1% low rises at least 3% without the 0.1% low or the average dropping beyond
  run-to-run noise. Stop at any point and keep what helped, or undo all of it;
- **Safe mode**: after two crashed launches in a row, the game's page says so and the game
  starts with Glidepath's optional and experimental parts off. After a launch of 2 minutes
  or more without a crash, it turns them back on one launch at a time and names the part
  the game crashes with; keep that part off with one click. If the game still crashes with
  everything optional off, Glidepath stays out of it, which shows whether the crashes are
  Glidepath's at all;
- **Shader recipes** (Shaders tab): turns the shaders you've recorded by playing into a
  recipe file that holds no shader code, so you can share it with other players of the
  same game version; **Use a recipe file** puts one in place for a game;
- notices a **graphics driver update** and offers to prepare shaders for every game that
  needs it, in one go;
- **Export report**: a zip with the logs, settings and last session for a bug report,
  with your Windows user name taken out;
- updates itself: when a new release is out, a bar at the top offers **Update now**, then
  **Update games** brings each game up to the new version with its settings kept.

Covers come from Steam automatically. A free [SteamGridDB](https://www.steamgriddb.com)
API key (App settings) is optional and adds community artwork.

## Install

1. Download `Glidepath-<version>.zip` from [Releases](../../releases/latest) and unzip it
   anywhere (keep the files together).
2. Run `GlidepathManager.exe`. No .NET install needed.
3. Click a game, then **Install Glidepath**. Start the game as usual. It starts with that
   game's **Essentials** setup; turn on more in the Settings tab if you like.

Later versions install themselves from inside the app (turn the check off in App settings
if you prefer). Coming from 0.5.6 or older, download this release once by hand; after that
it updates itself.

Uninstalling from the Manager removes only Glidepath's own files, and the lines it wrote
into the game's Engine.ini. A Glidepath DLL is never written over another mod's file of the
same name.

**Manual install** (without the Manager): copy `glidepath.dll` next to the game's `.exe`
and rename it `winmm.dll` (for Galactic Racer and Stellar Blade: `version.dll`; for WILD
HEARTS: `dxgi.dll`), then copy the game's profile from `profiles/<Game>/` there as `glidepath.ini`.

## Game packs

Every game with a ready-made profile comes with a **game pack**: the setup it was tested
with, the results it gave and the PC it was tested on. Open a game, **Settings** tab,
**Setup** card (the tested pack is listed as **Essentials (recommended)**):

- **Use this setup**: puts in the tested settings (yours are kept as
  `glidepath.ini.before-pack`; **Put my old settings back** restores them), the shader
  recipe when the game has one, and optional fixes made for that game (Black Myth: Wukong's
  C# fixes). After that, change anything you like: the pack is only a starting point.
- **Share my setup**: saves your own setup as a `.gppack` file, with a shader recipe made
  from your play, the lists your fixes learned, your latest benchmark or play-session
  results and your PC's parts (each optional). Testing-only options and folder names from
  your PC are left out.
- **Import a pack**: loads a `.gppack` someone shared. It is checked first: it must be for
  this game, and it may only hold settings, a shader recipe and text lists, never DLLs or
  programs (optional fixes always come from the files that ship with Glidepath).

A pack tested on a faster PC gives the same smoothness on yours, not the same frame rate.
In the repository each game's pack is a folder in `profiles/` (`pack.json`, its settings,
its recipe and any extra files); a `.gppack` is a zip of the same thing.

## Games with a ready-made profile

| Game | Engine |
|---|---|
| STAR WARS Galactic Racer | Unreal Engine 5 |
| Silent Hill: Townfall | Unreal Engine 5 |
| Senua's Saga: Hellblade II | Unreal Engine 5 |
| Black Myth: Wukong (see below) | Unreal Engine 5 |
| Cronos: The New Dawn | Unreal Engine 5 |
| S.T.A.L.K.E.R. 2: Heart of Chornobyl | Unreal Engine 5 |
| Lies of P | Unreal Engine 4 |
| Stellar Blade | Unreal Engine 4 |
| High on Life | Unreal Engine 4 |
| The First Berserker: Khazan | Unreal Engine 4 |
| FINAL FANTASY VII REBIRTH | Unreal Engine 4 |
| RESIDENT EVIL 4 (Remake) | RE Engine |
| CONTROL Resonant | Northlight |
| Alan Wake 2 | Northlight |
| WILD HEARTS | Katana Engine |

Other DirectX 12 games show up in the library by themselves and get a general setup (if
one is missing, use **+** and pick its `.exe`).

### Black Myth: Wukong

**It helps, but it doesn't remove all of Wukong's stutter yet.** Measured on a recorded
3-minute route through Chapter 1 played back the same way each time (RTX 4090, 1440p, ray
tracing on), the profile removes the render-thread waits while the game makes new GPU and
system-memory buffers mid-play, spreads streamed levels over more frames (the cave
entrance), and preloads shaders. Since 0.7.0 it also runs the ray tracing geometry builds
of a newly visible area together instead of one at a time with a GPU-wide wait after each
(that burst went from 16-22 ms to under 9 ms on the GPU). With the C# fixes below, on that
route: about 106.5 fps average, 1% low 73.6-73.9 fps, 0.1% low 54-56 fps, 9-14 frames over
16.7 ms in 3 minutes, worst frame 24-30 ms (three runs; 0.6.9: 1% low 72.5 fps, worst 30-32 ms).

What still hitches:
- frames where the game creates hundreds of GPU resources at once as a new area streams in
  (500-970 in one frame, 18-30 ms),
- one frame of 15-25 ms when new ray tracing shaders are built.

Optional, for the game's C# code: **GpFix** (stops the full blocking garbage collections
the game forces during play, preloads the assets it otherwise loads with a frozen frame -
first transformation, shrine menu) and **GpWarm** (compiles the game's C# ahead of time at
the title screen). They run on [B1CSharpLoader](https://github.com/czastack/B1CSharpLoader)
by chenstack (czastack), included with credit. The game pack installs them (tick **C# fixes**);
manual steps: `profiles/BlackMythWukong/README.txt`.

Games with anti-tamper protection that stops foreign DLLs (for example PRAGMATA) can't use
it. Don't use mods in online modes that forbid them.

## How it works

- **Graphics memory pooling** (from Ishimura Patch): the game's small GPU memory requests
  are carved out of a few large blocks made ahead of time, instead of each one being a
  slow round trip to Windows and the driver. Newer versions also pool zero-filled
  memory, textures the GPU writes, and screen buffers (render targets), and give memory
  back when the pools sit unused. Since 0.6.0 they also take the upload and readback
  buffers Northlight games (Control) make while you play, pass the game's paging
  requests on in order without making it wait, and can take memory created as "not
  resident" (Include not-resident memory requests, off by default).
- **Remembered shaders**: every shader pipeline the game builds is recorded in
  `glidepath_pipelines.bin` beside the DLL. At the next launch they're built in the
  background and kept, so the game gets them back at once. The file holds your own
  compiled shaders: it's made on your PC by playing and never shared.
- **Stand-in shaders** (optional, experimental): a quick stand-in is used while the real
  shader is still being built.
- **Unreal Engine settings** written at every launch (smoother streaming, background
  shader compiles).
- **Frame pacing**: a finer Windows timer (0.5 ms) so frame rate limits and waits are
  steadier, and an optional cap just under the screen's refresh rate (for example
  116 fps at 120 Hz), which keeps G-Sync / FreeSync in range without V-Sync's lag.
- **Short frame queue** (`[FrameRate] LowLatency = 1`, off by default, experimental): right
  after each Present, Glidepath signals a fence on the queue the game presents on and,
  before the next frame starts, waits until the GPU has finished the frame before the
  one just presented. One frame is drawn while the next is prepared, and no more, so
  input is fresher when the GPU is the slower side. In DirectX 11 games it sets Windows'
  own frame queue to one frame. Off by itself when frame generation is loaded.
- **Frame times** of every session are recorded in `glidepath_sessions\` beside the DLL
  (8 bytes a frame; the last 20 sessions are kept) for the graph, lows and A/B compare.
- **Benchmark runs** (`[Benchmark] Key = F7`, `Seconds = 60`): the key records a timed
  run to `glidepath_benchmarks\` (the same format as the sessions, with the settings it
  ran with; the last 30 are kept). The stats panel counts the run down.
- **Read game files ahead** (`[Prefetch] Prefetch = 1`, off by default, experimental):
  notes which 1 MB pieces of the game's big files it reads (`glidepath_reads.bin`) and at
  the next launch reads them again at low I/O priority, so Windows already has them in
  its file cache when the game asks. Nothing is held in memory (Windows drops the cache
  first when it needs room); skipped when less than 4 GB is free, and files that changed
  since (a game update) are left out.
- **Shader recipes** (`glidepath_recipes.bin`, read with `[Shaders] Ahead = 1`): the
  recorded pipelines with each shader's code replaced by its hash. Glidepath finds the
  shaders in the game's own memory and builds the pipelines before the game asks. The
  Manager makes one from your recording (the same as `tools/make_recipes.py`); it only
  works for the game version it was made from.
- **Safe mode** (`[Advanced] SafeMode = 1`): every launch is noted in
  `glidepath_safemode.txt`. A launch that ends with a crash code, a GPU crash, or without
  Glidepath seeing it end counts as a crash. Two in a row: the next launches read
  `glidepath_safe.ini`, a copy of your settings with the optional parts off. Once such a
  launch runs 2 minutes or more and closes normally, the parts you had on come back one
  group per launch: a group that runs 2+ minutes stays on, one whose launch crashes stays
  off and is named (`Found` in `glidepath_safemode.txt`). If none crashes, it's back to
  normal. Two crashes with everything optional off: Glidepath only passes calls through.
  Changing `glidepath.ini` ends it.
- **DirectX 11** (`[Advanced] Direct3D11 = 1`): when the game makes a Direct3D 11 device
  and no Direct3D 12 one follows, Present is hooked through a probe swap chain on a small
  device of Glidepath's own (the game's device isn't used for it). The stats panel is drawn
  on the game's immediate context inside a context state of its own, so the game's state
  is put aside and comes back untouched.
- **Hitch recorder** (`[Diagnostics] HitchRecorder`, off by default): for every hitch,
  writes what the game's busiest threads were doing to `glidepath_hitches.txt`.
- **In-game stats panel** (`[Overlay] Overlay = 1`, or 2 to start hidden; `Key`,
  `Position`, `Size`, `Font`): drawn by Glidepath on the game's own graphics queue right before
  each Present, with the GPU numbers from NVIDIA's driver (nvml) or Windows' GPU counters.
  When another overlay takes Present's code over (RivaTuner does), the panel, the frame
  rate cap and the short frame queue move to the swap chain's vtable and run ahead of it.
- Logs every hitch to `glidepath.log` with its likely cause; **F9** switches the memory
  fix on and off while playing, **F8** marks a stutter in the log, **F7** starts a benchmark run.

Nothing in the game's files is modified; the fix loads as a Windows DLL next to the game
and hooks only Direct3D 12 (and, for the frame rate features, Direct3D 11).

## Building

- DLL: `build.bat` (Visual Studio or Build Tools 2022, "Desktop development with C++").
  Output: `dist\winmm.dll` and the same file as `dist\version.dll`.
- Manager: `launcher\build_launcher.bat` (.NET 10 SDK).
- Release zip: `python tools\make_release.py` (after both builds). The Manager's updater
  downloads the `Glidepath-<version>.zip` asset of the newest GitHub release, so a release
  needs that zip attached, and `MOD_VERSION` (`glidepath.cpp`), `profiles\registry.json`
  and the `Version` in `launcher\GlidepathManager.csproj` raised together.

## Changes from Ishimura Patch

Marked `GLIDEPATH` in the source.

- Loads as `version.dll` or `winmm.dll` (`proxy.cpp`; export list generated by
  `tools/gen_proxy.py` from Windows' own DLLs) and passes their functions through.
- `ue5.cpp`: writes the game's `Engine.ini` at launch from `[UE.SystemSettings]`.
- `pso.cpp`: records the game's pipelines (CreatePipelineState, CreateRootSignature),
  preloads them at the next launch and hands back pipelines that already exist.
- Dead Space / Frostbite-only parts removed (0.7.4): engine settings in memory, the
  texture pool cap, the data read throttle, the development probe and the playtest
  mode (`glidepath_test.txt`). Reflex is left to the game.
- Unreal Engine default settings (`glidepath.default.ini`) and one profile per game in `profiles/`.
- `rtpso.cpp` (0.7.4): ray tracing pipelines (CreateStateObject, AddToStateObject) recorded,
  built ahead at the next launch, and repaired where a game pairs them with the wrong global
  root signature; a shipped recipe (no shader code) lets a first launch build them too.
- `sweeplog.cpp` (0.7.4): `[Fix] AreaSweepFast` answers big Unreal area checks
  (`SphereTraceMulti` at one point against exact triangles) with the simple collision shapes
  first and exact triangles only where an object has none; `[Diagnostics] SweepLog` and
  `SweepBench` measure them.
- `gcpurge.cpp` (0.7.5): `[Fix] GcIncrementalPurge` turns the full object purge Unreal asks for
  (menus, map changes) into its normal gradual purge, so it is spread over frames.
- `allocinfo.cpp` (0.7.5): `[Fix] CacheAllocationInfo` keeps the driver's answers to
  ID3D12Device::GetResourceAllocationInfo, which texture streaming asks on the game thread.
- `widgetlog.cpp` (0.7.5): `[Diagnostics] WidgetLog` logs the Unreal widgets a game creates
  and puts on screen, with timings, to name menu hitches.
- `pso.cpp` (0.7.5): `[Shaders] AsyncEffects` gives stand-ins to 3D passes with no vertex
  layout and to blended effects drawn onto the scene's HDR image; `tools/merge_recipes.py`
  merges recipe files from different recordings.
- `uearchive.cpp`, `pso.cpp` (0.7.8): `[Shaders] AheadLibrary` reads an Unreal Engine 4 game's
  own engine shaders from its pak files on the player's PC and builds the compute ones at the
  title screen; `AheadLibraryGraphics` does the same for the full-screen graphics passes, and
  `AsyncEffects = 2` adds decals to the stand-ins. High on Life gets a tested setup with all three.
- `pso.cpp`, `glidepath.cpp` (0.7.8): `[Shaders] PreloadSpareCores` builds the recorded pipelines on
  the cores a Ryzen X3D game doesn't use, one processor per thread; `PreloadNeededFirst` builds the
  ones a frame had to wait for first and the huge compute shaders last.
- `readymsg.cpp` (0.7.8): `[Shaders] PreloadMessage`, "Preparing shaders 62%" and "Ready to play" in a
  small window of its own, only while a cold start is still building.
- `directviews.cpp` (0.7.8): `[Fix] DirectStreamViews`, RE Engine streaming descriptors past a
  `d3d12.dll` mod's device (RESIDENT EVIL 4 with RE4RS).
- 0.7.6: a new `glidepath.ini` starts with only shader caching on (`[UE] Enabled`,
  `[Fix] Suballocate`, `RaiseCopyQueue` and `[FrameRate] TimerResolution` are off unless a
  setup turns them on); `[Glidepath] Enabled = 0` turns everything off. `[UE] Enabled = 0`
  now takes Glidepath's lines back out of the game's Engine.ini (they used to stay, also
  when the game had rewritten the file without Glidepath's marker lines). Khazan's
  essentials are the setup it ran without stutter with: building shaders ahead, holding
  shaders and the extra memory pool kinds are off (they gave frame-rate bumps at the first
  load); the full setup is still there as a ready-made setup.
- 0.7.7: S.T.A.L.K.E.R. 2 gets a tested setup. `[Fix] KeepExtraDevices` keeps the extra
  D3D12 devices a game makes after its main one (releasing one took the shader cache it
  shares with the main device down: a crash or black screen at launch);
  `[Fix] PrebuildWidgets` builds named screens (Stalker 2's bag and PDA) during the loading
  screen, so they don't stutter the first time they open. `[Diagnostics] Diagnose` writes a
  CAUSE line for each stutter and the Manager names the cause and the fix;
  `[Diagnostics] ShaderCacheLog` and `CacheKeyLog` (`keyprobe.cpp`) are for development.
  Background shader builds pause while the game creates a device; exe scans read only
  readable memory. `glidepath-precompile.exe --library` (experimental, not used by the
  Manager) reads the game's own Unreal shader library.
- `rtnowait.cpp` (0.7.6, off by default): `[Shaders] RayTracingBuildPriority` runs Unreal's
  ray tracing pipeline builds at a lower task priority, so the game's own background work
  isn't queued behind them (Phantom Blade Zero's loading freeze: `= 3`).
- 0.4.0: stand-in pipelines (`[Shaders] Async`, `pso.cpp`); frame timing that falls back to
  the kernel's present calls when something else takes over DXGI's Present; a controller
  recorder for automated test runs (`input.cpp`, off unless `[Input] Mode` is set); the last
  launch's log kept as `glidepath.last-launch.log`.
- 0.4.1: stand-in pipelines pass the private data mods attach to pipelines on to the
  real pipeline (a D3D12 wrapper mod, RE4RS, crashed the game with it kept on the
  stand-in), and turn themselves off when a `d3d12.dll` mod runs on Windows' own D3D12Core
  (`[Shaders] AsyncWithD3D12Mod = 1` forces them on); the recorded pipelines file is moved
  aside only by the game itself (another program that loads the DLL, such as a game's crash
  reporter, could move it while the game was still writing it).
- 0.4.1, also: the fix binds to the game's own device on the primary GPU (Unreal Engine makes a
  test device on every adapter first - an integrated GPU, or extra entries Windows lists for
  the same GPU, were picked up instead); a deadlock that left stand-ins compiling forever is
  fixed; only objects attached with `SetPrivateDataInterface` wait for the real pipeline.

## Credits

- Ishimura Patch by lukeman3000 - the D3D12 suballocation, logging and crash report
  this is built on: https://github.com/lukeman3000/ishimura-patch
- MinHook by Tsuda Kageyu (`third_party/minhook`, its own license).
- B1CSharpLoader by chenstack (czastack), https://github.com/czastack/B1CSharpLoader - the C#
  mod loader the Black Myth: Wukong C# fixes run on, included unchanged in
  `profiles/BlackMythWukong` with Harmony, Mono.Cecil and SharpDX (MIT; notices there).
- WukongTweak by Lyall (MIT, https://github.com/Lyall/WukongTweak) - the byte pattern and object
  layout `uecon.cpp` [UE.Live] uses to find Unreal's console variables (reimplemented, no code copied).
- Engine settings informed by community UE5 stutter research, including the Silent
  Hill 2 Stuttering Fix by xNestya (behaviour observed from its logs only; no code used).
