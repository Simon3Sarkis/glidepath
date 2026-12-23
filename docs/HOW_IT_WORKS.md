# How it works

[← Back to the README](../README.md)

Nothing in the game's program or data files is changed. Glidepath loads as a Windows DLL next to the
game and steps in between the game and Direct3D 12 (and Direct3D 11 for the frame rate features), plus
a few Windows and game functions for the fixes that need it. The settings named below are in
`glidepath.ini` next to the game; the Manager shows most of them in plain words, and
[glidepath.default.ini](../glidepath.default.ini) explains them all.

- [Graphics memory](#graphics-memory)
- [Shaders](#shaders)
- [World loading and files](#world-loading-and-files)
- [Frame pacing](#frame-pacing)
- [Measuring and finding causes](#measuring-and-finding-causes)
- [Safe mode](#safe-mode)
- [DirectX 11](#directx-11)

## Graphics memory

- **Graphics memory pooling** (from Ishimura Patch): the game's small GPU memory requests
  are carved out of a few large blocks made ahead of time, instead of each one being a
  slow round trip to Windows and the driver. Newer versions also pool zero-filled
  memory, textures the GPU writes, and screen buffers (render targets), and give memory
  back when the pools sit unused. Since 0.6.0 they also take the upload and readback
  buffers Northlight games (Control) make while you play, pass the game's paging
  requests on in order without making it wait, and can take memory created as "not
  resident" (`[Fix] SuballocateNotResident`, in the Manager **Also cover memory the game
  loads later**, off by default).

## Shaders

- **Remembered shaders**: every shader pipeline the game builds is recorded in
  `glidepath_pipelines.bin` beside the DLL. At the next launch they're built in the
  background and kept, so the game gets them back at once. The file holds your own
  compiled shaders: it's made on your PC by playing and never shared.
- **Build order and spare cores** (`[Shaders] PreloadNeededFirst`, `PreloadSpareCores`, on for
  RESIDENT EVIL 4): remembered shaders that a frame had to wait for before are built first, and
  huge compute shaders no frame waited for are built last. On a Ryzen X3D with two sizes of cache,
  they are built on the cores with the smaller one.
- **Ready message** (`[Shaders] PreloadMessage`, on for RESIDENT EVIL 4 and Black Myth: Wukong):
  "Preparing shaders 62%", then "Ready to play", in a small window of its own. It only shows when
  the building takes longer than 3 seconds.
- **The engine's own shaders** (`[Shaders] AheadLibrary`, `AheadLibraryGraphics`; FINAL FANTASY VII
  REBIRTH and Lies of P use the first, High on Life and The Medium both): reads an Unreal Engine 4
  game's own engine shaders from its files on your PC and builds them at the title screen, also on a
  first launch.
- **Stand-in shaders** (`[Shaders] Async`, experimental; on in some games' setups, off elsewhere): a
  quick stand-in is used while the real shader is still being built, so the thing it draws shows up a
  moment late. Menus, text and full-screen effects never get one.
- **Shader recipes** (`glidepath_recipes.bin`, read with `[Shaders] Ahead = 1`; Stellar Blade comes
  with one): the recorded pipelines with each shader's code replaced by its hash. Glidepath finds the
  shaders in the game's own memory and builds the pipelines before the game asks. The
  Manager makes one from your recording (the same as `tools/make_recipes.py`); it only
  works for the game version it was made from. Cronos comes with one for its ray tracing shaders
  (`glidepath_rtrecipe.bin`).

## World loading and files

- **Unreal Engine settings** written at every launch (smoother streaming, background
  shader compiles).
- **Read game files ahead** (`[Prefetch] Prefetch = 1`, off by default, experimental):
  notes which 1 MB pieces of the game's big files it reads (`glidepath_reads.bin`) and at
  the next launch reads them again at low I/O priority, so Windows already has them in
  its file cache when the game asks. Nothing is held in memory (Windows drops the cache
  first when it needs room); skipped when less than 4 GB is free, and files that changed
  since (a game update) are left out.

## Frame pacing

- **Frame pacing** (`[FrameRate] TimerResolution`, `AutoCap`, `MaxFps`, all off by default): a finer
  Windows timer (0.5 ms) so frame rate limits and waits are steadier, and an optional cap just under
  the screen's refresh rate (for example 116 fps at 120 Hz), which keeps G-Sync / FreeSync in range
  without V-Sync's lag.
- **Short frame queue** (`[FrameRate] LowLatency = 1`, off by default, experimental): right
  after each Present, Glidepath signals a fence on the queue the game presents on and,
  before the next frame starts, waits until the GPU has finished the frame before the
  one just presented. One frame is drawn while the next is prepared, and no more, so
  input is fresher when the GPU is the slower side. In DirectX 11 games it sets Windows'
  own frame queue to one frame. Off by itself when frame generation is loaded.

## Measuring and finding causes

- **Frame times** of every session are recorded in `glidepath_sessions\` beside the DLL
  (8 bytes a frame; the last 20 sessions are kept) for the graph, lows and A/B compare.
- **Benchmark runs** (`[Benchmark] Key = F7`, `Seconds = 60`): the key records a timed
  run to `glidepath_benchmarks\` (the same format as the sessions, with the settings it
  ran with; the last 30 are kept). The stats panel counts the run down.
- **In-game stats panel** (`[Overlay] Overlay = 1`, or 2 to start hidden; `Key`,
  `Position`, `Size`, `Font`): drawn by Glidepath on the game's own graphics queue right before
  each Present, with the GPU numbers from NVIDIA's driver (nvml) or Windows' GPU counters.
  When another overlay takes Present's code over (RivaTuner does), the panel, the frame
  rate cap and the short frame queue move to the swap chain's vtable and run ahead of it.
- **Hitch recorder** (`[Diagnostics] HitchRecorder`, off by default): for every hitch,
  writes what the game's busiest threads were doing to `glidepath_hitches.txt`.
- Logs every hitch to `glidepath.log` with its likely cause; **F8** marks a stutter in the log, **F7**
  starts a benchmark run. A key can also switch the memory fix on and off while playing. None is set by
  default; choose one first (`[Fix] ToggleKey`, in the Manager **Key to switch the fix on and off**).
- The tools for finding causes that players don't need (GPU timer, driver call log and others) are in
  the development build only: [Building](BUILDING.md).

## Safe mode

- **Safe mode** (`[Advanced] SafeMode = 1`): every launch is noted in
  `glidepath_safemode.txt`. A launch that ends with a crash code, a GPU crash, or without
  Glidepath seeing it end counts as a crash. Two in a row: the next launches read
  `glidepath_safe.ini`, a copy of your settings with the optional parts off. Once such a
  launch runs 2 minutes or more and closes normally, the parts you had on come back one
  group per launch: a group that runs 2+ minutes stays on, one whose launch crashes stays
  off and is named (`Found` in `glidepath_safemode.txt`). If none crashes, it's back to
  normal. Two crashes with everything optional off: Glidepath only passes calls through.
  Changing `glidepath.ini` ends it.

## DirectX 11

- **DirectX 11** (`[Advanced] Direct3D11 = 1`): when the game makes a Direct3D 11 device
  and no Direct3D 12 one follows, Present is hooked through a probe swap chain on a small
  device of Glidepath's own (the game's device isn't used for it). The stats panel is drawn
  on the game's immediate context inside a context state of its own, so the game's state
  is put aside and comes back untouched.
