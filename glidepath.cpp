// ============================================================================
//  Glidepath (version.dll) - traversal stutter fix for Unreal Engine 5 games
//
//  Based on Ishimura Patch by lukeman3000 (Dead Space 2023):
//  https://github.com/lukeman3000/ishimura-patch - see LICENSE (unchanged).
//  Glidepath is a separate fork and is not Ishimura Patch.
//
//  Glidepath's changes (marked GLIDEPATH in this file): loads as version.dll
//  (proxy.cpp) for any UE game, writes the game's Engine.ini at each launch
//  (ue5.cpp), leaves out the Dead Space / Frostbite-only parts (engine
//  settings in memory, texture pool cap, data read throttle, Reflex block).
//
//  The rest of this header is upstream's design notes, kept as written:
// ============================================================================
//  Ishimura Patch  -  Dead Space (2023)
// ----------------------------------------------------------------------------
//  It times the game's D3D12 GPU memory requests and the residency waits
//  inside them, and logs the frames they slow down. 0.2.0 adds the first fix,
//  SUBALLOCATION (off by default, F9 switches it live): the game's small
//  committed resources are created as placed resources inside a few large
//  pre-made heaps instead.
//
//  Why: at streaming boundaries (the lift test spot) the game creates
//  hundreds of small GPU resources in one frame. D3D12 makes each one
//  resident at creation and blocks the creating thread on the paging fence
//  (D3D12Core!CDevice::MakeResident_Worker -> PerNodePagingOperation::Wait),
//  about 0.3 ms of frame per request (ETW trace, 10/18). This build splits
//  that cost into the request and the wait, per thread and per frame, before
//  any fix is attempted.
//
//  What is hooked (none of it is game code; Dead Space.exe is Denuvo-
//  protected and stays untouched):
//   - d3d12.dll!D3D12CreateDevice (MinHook), to find the device.
//   - The device's vtable: every Create*Resource / CreateHeap* variant,
//     MakeResident, Evict, EnqueueMakeResident. Slots come from vtindex.c.
//   - Present / Present1 (MinHook, on the code), the frame boundary, found
//     through a throwaway 8x8 swap chain on a hidden window.
//   - D3DKMTWaitForSynchronizationObjectFromCpu (MinHook), the kernel wait
//     the residency fence goes through.
//
//  Suballocation: in-game (0.1.1, lift pass) the worst frame was 98.8 ms,
//  447 committed creates at ~0.2 ms each (60% of it the residency wait) on
//  one job thread, next to 438 placed creates at ~0.01 ms each. Over a
//  session the game made 20,622 committed creates (6.8 s of thread time),
//  nearly all DEFAULT-heap, CREATE_NOT_ZEROED, flags 0 or UAV, <= 4 MB. Only
//  that shape is redirected: NOT_ZEROED means reused memory is acceptable,
//  and no render targets or depth buffers means no placed-resource
//  initialization rules apply. A resource's pages go back to the pool when
//  D3D12 destroys it (a tracker set with SetPrivateDataInterface is released
//  then). Anything that fails falls back to the committed path.
//  0.2.1, from the 0.2.0 A/B: with the fix on, the creates left committed
//  were textures over 4 MB (~1 ms each, 389 ms a minute) and 64 KB READBACK
//  buffers in batches of ~50 (15-17 ms frames). The size cap is now 16 MB,
//  UPLOAD and READBACK buffers get their own pools, and blocks are made
//  ahead of need on a background thread instead of mid-burst.
//  0.3.0 (RESIDENT EVIL 4, RE Engine): RE Engine asks for most of its memory
//  zero-filled (no CREATE_NOT_ZEROED). [Fix] SuballocateZeroed gives those a
//  pool of their own whose pages are handed out once only, from blocks that
//  are cleared when made; used-up empty blocks are swapped in the background.
//  Also: LoadD3D12Early = 0 (a mod that is d3d12.dll loads first), the probe
//  swapchain waits for the game's rendering, MaxPoolMB = 0 = automatic.
//  0.3.1: zero-filled GPU-written textures ([Fix] ZeroedGpuWrittenTextures)
//  and zero-filled upload buffers (pool ZUPLOAD) go to fresh pages too.
//  0.3.2 (Lies of P, Unreal Engine 4): [UE] ConfigFolder may be relative to
//  the exe's folder (starts with .), for games that keep Saved beside the game.
//  0.4.0: stand-in pipelines ([Shaders] Async, AsyncCompute; pso.cpp) - a new
//  pipeline compiles in the background while its draws/dispatches are skipped,
//  instead of the game waiting (first-playthrough shader hitches). The last
//  launch's log is kept as glidepath.last-launch.log.
//  0.5.0 (The First Berserker: Khazan, Unreal Engine 4): pipelines built ahead
//  of the game from a recipe file ([Shaders] Ahead, AheadCompute; pso.cpp), render
//  targets in the pool ([Fix] SuballocateRenderTargets), frame timing from the
//  kernel's present calls when DXGI's Present is taken over.
//  0.5.1 (Stellar Blade, Unreal Engine 4): Engine.ini goes to WindowsNoEditor when
//  the game has never run yet (UE4 paks); compute guessing reads DXIL shaders too;
//  [Advanced] CacheCores (off by default) keeps the game on a Ryzen X3D's V-Cache die;
//  thread counts follow the processors the game may use.
//  0.5.2: build-ahead on for Stellar Blade; dinput8 / dxgi names and a guard so only the
//  first copy loaded runs; the RESIDENT EVIL 4 0.4.4 VRAM rules for the pools.
//
//  Logging (glidepath.ini), ordered by detail as in Mouse Fix: 1 = what
//  was hooked and any errors, then quiet. 2 = also a HITCH line per slow
//  frame, a STATS line every 30 s, the queues, pool growth, the player's keys
//  and live ini changes (Log2). 3 = also every request and every frame,
//  written by a background thread from a lock-free ring so the hooks never
//  touch the file; the capture key saves the last minute to its own file.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <intrin.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3d11.h>   // GLIDEPATH 0.6.2: Direct3D 11 games (frame timing, cap, overlay)
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <share.h>
#include <time.h>
#include <math.h>
#include <algorithm>
#include <mmsystem.h>
#include <shlobj.h>
#include "third_party/minhook/include/MinHook.h"

#pragma comment(lib, "user32.lib")
// GLIDEPATH: this DLL *is* winmm.dll or version.dll, so winmm.lib / version.lib
// would make it import itself; these calls go to Windows' own DLLs through proxy.cpp.
extern "C" DWORD GP_GetFileVersionInfoSizeA(LPCSTR, LPDWORD);
extern "C" BOOL  GP_GetFileVersionInfoA(LPCSTR, DWORD, DWORD, LPVOID);
extern "C" BOOL  GP_VerQueryValueA(LPCVOID, LPCSTR, LPVOID*, PUINT);
extern "C" BOOL  GP_PlaySoundA(LPCSTR, HMODULE, DWORD);
#define GetFileVersionInfoSizeA GP_GetFileVersionInfoSizeA
#define GetFileVersionInfoA     GP_GetFileVersionInfoA
#define VerQueryValueA          GP_VerQueryValueA
#undef PlaySound
#define PlaySoundA              GP_PlaySoundA
void UeApplyEngineIni(const char* glideIni, char* summary, size_t summaryN);   // ue5.cpp
static char g_ueSummary[1400] = "";   // what UeApplyEngineIni did (DllMain), logged by InitThread
void EnvApply(const char* ini, const char* dir, char* summary, size_t summaryN);   // env.cpp (0.6.8)
static char g_envSummary[600] = "";  // what EnvApply set (DllMain), logged by InitThread
int  SafeModeStart(const char* dir, const char* ini, char* effIni, size_t effN, char* summary, size_t sumN);   // safemode.cpp (0.6.2)
void SafeModeNoteExit(DWORD code);
void SafeModeNoteGpuCrash();
static char g_safeSummary[512] = "";   // what SafeModeStart decided (DllMain), logged by InitThread
static char g_safeIni[MAX_PATH] = "";  // safe mode: the copy of glidepath.ini this launch reads
#pragma comment(lib, "advapi32.lib")   // RegGetValue, for the SYSTEM line
#pragma comment(lib, "shell32.lib")   // SHGetFolderPath, for the pool test's desktop folder

// The version only changes when a version is released. Which build this is
// - the commit it was built from, uncommitted changes, when - comes from
// build.bat (build_id.h) and the compiler, so every log names its exact build.
static const char* MOD_VERSION = "0.7.3";   // GLIDEPATH version (forked from Ishimura Patch 0.3.12)
#if __has_include("build_id.h")
#include "build_id.h"
#else
#define BUILD_ID "unknown"
#endif
static const char* BUILD_STAMP = BUILD_ID ", " __DATE__ " " __TIME__;

extern "C" {
extern const int VT_GetResourceAllocationInfo, VT_CreateCommittedResource, VT_CreateHeap,
    VT_CreatePlacedResource, VT_CreateReservedResource, VT_MakeResident, VT_Evict, VT_GetDeviceRemovedReason,
    VT_EnqueueMakeResident, VT_SetResidencyPriority, VT_CreateCommittedResource1, VT_CreateHeap1, VT_CreateReservedResource1,
    VT_CreateCommittedResource2, VT_CreatePlacedResource1, VT_CreateCommittedResource3,
    VT_CreatePlacedResource2, VT_CreateReservedResource2, VT_Present, VT_Present1,
    VT_CreateCommandQueue, VT_CreateCommandQueue1, VT_Q_ExecuteCommandLists, VT_Q_Signal, VT_Q_Wait,
    VT_CreateGraphicsPipelineState, VT_CreateComputePipelineState, VT_CreateCommandAllocator,
    VT_CreatePipelineLibrary, VT_CreatePipelineState, VT_CreateRootSignature, VT_A_QueryVideoMemoryInfo,
    VT_CreateStateObject, VT_AddToStateObject, VT_L_BuildRaytracingAS, VT_L_EmitRaytracingASInfo;
}

// ----------------------------------------------------------------------------
// Files and config
// ----------------------------------------------------------------------------
struct Files
{
    HMODULE module = NULL;
    char    iniPath[MAX_PATH] = {};
    char    logPath[MAX_PATH] = {};
    char    marksPath[MAX_PATH] = {};
    char    memPath[MAX_PATH] = {};   // glidepath_memory.txt: the texture pool's remembered low
    SYSTEMTIME started = {};   // when the mod loaded, for the marks file's session header
    bool    iniCreated = false;
};
static Files g_files;

struct Config
{
    int  logging = 2;
    int  hitchMs = 20;
    char captureKey[32] = "F8";
    int  suballocate = 1;
    char toggleKey[32] = "F9";
    int  blockMB = 128;
    int  prewarmBlocks = 4;
    int  maxResourceKB = 16384;
    int  maxPoolMB = 0;    // GLIDEPATH: 0 = automatic, a share of the card's memory budget (SubAutoPoolMB)
    int  hostBlockMB = 32;
    int  subSysBuffers = 0;   // GLIDEPATH 0.6.9: SuballocateSystemBuffers
    int  maxHostPoolMB = 512;
    int  probe = 0;
    int  reflex = 1;   // GLIDEPATH: 1 = leave NVIDIA Reflex to the game (DLSS frame generation needs it)
    int  dataReadMBs = 0;
    int  maxFps = 0;
    int  autoCap = 0;      // GLIDEPATH 0.6: [FrameRate] AutoCap - cap just under the screen's refresh rate when MaxFps = 0
    int  timerRes = 1;     // GLIDEPATH 0.6: [FrameRate] TimerResolution - 0.5 ms timer for the game (read at launch)
    int  frameTimes = 1;   // GLIDEPATH 0.6: [Advanced] FrameTimes - the session recorder (read at launch)
    int  raiseDirectQueue = 0;
    int  subGpuTextures   = 0;
    int  subZeroedUavTex  = 0;   // GLIDEPATH: [Fix] ZeroedGpuWrittenTextures - zero-filled GPU-written textures into the ZEROED pool
    int  subZeroed        = 0;   // GLIDEPATH: [Fix] SuballocateZeroed (read at launch) - zero-filled requests get their own pool
    int  subNotResident   = 0;   // GLIDEPATH: [Fix] SuballocateNotResident (read at launch) - also pool CREATE_NOT_RESIDENT (0x800) requests into resident blocks
    int  deferVirtualFree = 0;   // GLIDEPATH: [Fix] DeferVirtualFree (read at launch) - offload VirtualFree(MEM_RELEASE) to a background thread
    int  adjustVramReport = 1;   // GLIDEPATH: [Fix] AdjustVramReport (read at launch) - subtract reusable free pool slack from QueryVideoMemoryInfo
    int  raiseCopyQueue = 1;
    int  crashInfo = 1;
    int  fakeVramMB = 0;   // [Advanced] FakeVramMB: testing - leave the game about this much of the card (FillVram)
    int  debugLayer = 0;   // [Advanced] DebugLayer: testing - D3D12's debug layer on, its messages in the log
    struct { char cls[96], fld[96], val[64]; bool cap; } engine[16];   // [Engine] Class.Field = value (cap: only ever lowered)
    int  nEngine = 0;
    int  autoPool = 0;     // GLIDEPATH: 0 - the texture pool cap is Frostbite's (AutoPoolWanted)
};
static Config g_cfg;

// The test mode (see PoolTestStart): glidepath_test.txt lists the runs,
// one per launch; this launch's run, and its settings that aren't ini keys.
struct TestRun
{
    char name[128] = "";
    bool def = true, host = true;   // PoolGpu, PoolCpu: the GPU pool (DEFAULT); the CPU-visible ones (UPLOAD, READBACK)
    int  kinds = 3;                 // PoolKinds: into the GPU pool: 1 buffers, 2 textures, 3 both
    bool noUav = false;             // PoolNoUav: no buffers the GPU writes itself (UAV) in the GPU pool
    int  heapOnly = 0;              // PoolHeapOnly: the GPU pool's heaps flagged for one kind: 1 buffers, 2 textures
    bool skipResidency = false;     // SkipResidency: the game's MakeResident / Evict calls leave pooled resources out
    bool zeroed = false;            // ZeroedHeaps: heaps made without CREATE_NOT_ZEROED
    bool noPrewarm = false;         // NoPrewarm: no blocks made when the device appears: only once the game asks
    bool noGrower = false;          // NoGrower: no blocks made ahead of need: only when a pool runs dry
    int  seconds = 0;               // Seconds: this launch's length (0: [Test] Seconds)
    int  afterMark = 0;             // AfterMark: end this many seconds after the player's latest mark; Seconds only applies until the first
    int  squeezeMB = 0, squeezeAt = 0;   // SqueezeMB, SqueezeAt: take this much graphics memory this many seconds in
};
struct PoolTest
{
    int           count = 0, seconds = 300;   // the runs in the file; how long a launch without a crash runs
    int           n = 0, tries = 0;   // this launch's run (1-based) and its attempt
    TestRun       run;
    const TestRun* v = NULL;          // null: no test this launch
    char          state[MAX_PATH] = {}, out[MAX_PATH] = {};   // the test file; the desktop folder (with its slash)
    volatile LONG ended = 0, residencyPooled = 0;
    volatile LONGLONG lastMark = 0;   // when the player last pressed the mark key (0: not yet)
};
static PoolTest g_pt;
static void PoolTestStart(const char* gameDir);
static DWORD WINAPI PoolTestTimer(LPVOID);
static void VfStatsLog();
static void VfActivate();
static void VfDisable();
static void HookAdapterVram(IDXGIAdapter3* a);
static void VramReportStatsLog();
static UINT64 SubPoolFreeGpuBytes();

// Test builds (build.bat test, TEST_BUILD) go to playtesters: the ini is five
// keys with neutral names in one [Settings] section (everything else keeps
// its default), the engine setting is one switch, StreamingFix, whose field
// name is kept out of the binary's plain text, and the log says neutral words
// (Neutral(), below; the word list is in context/test-build-words.md).
#ifdef TEST_BUILD
#define INI_FIX "Settings"
#define INI_ADV "Settings"
#define KEY_SUBALLOCATE "MemoryFix"
#define BUILD_KIND " test build"
#else
#define INI_FIX "Fix"
#define INI_ADV "Advanced"
#define KEY_SUBALLOCATE "Suballocate"
#define BUILD_KIND ""
#endif

#ifdef TEST_BUILD
template <size_t N> struct Hidden
{
    char b[N];
    constexpr Hidden(const char (&s)[N]) : b{} { for (size_t i = 0; i < N; ++i) b[i] = (char)(s[i] ^ (0x5A + 7 * i)); }
    void Get(char* out) const { for (size_t i = 0; i < N; ++i) out[i] = (char)(b[i] ^ (0x5A + 7 * i)); }
};
static constexpr Hidden<sizeof("ForceLoadStreamingImmediate")> STREAMING_FLD("ForceLoadStreamingImmediate");
static const char* STREAMING_CLS = "TextureStreamingSettings";   // in the binary anyway (frostbite.h SHAPES)

static const char* DEFAULT_INI =
"[Settings]\n"
"MemoryFix = 1\n"
"StreamingFix = 1\n"
"ToggleKey = F9\n"
"CaptureKey = F8\n"
"Logging = 2\n";
#else
// GLIDEPATH: the Unreal Engine default ini ([UE] / [UE.SystemSettings] are read by ue5.cpp)
static const char* DEFAULT_INI =
"; ============================================================================\n"
";  Glidepath - configuration (traversal stutter fix for Unreal Engine 5 games)\n"
";  Based on Ishimura Patch by lukeman3000:\n"
";  https://github.com/lukeman3000/ishimura-patch\n"
";\n"
";  Every setting here is optional. If you run into problems, delete this\n"
";  file and it will be recreated with defaults on the next launch.\n"
";  Changes take effect within about a second of saving, even while the game\n"
";  runs, except the settings marked (read at launch). glidepath.log (same\n"
";  folder) shows what was applied.\n"
"; ============================================================================\n"
"\n"
"[UE]\n"
"\n"
"; (read at launch) Write the settings in [UE.SystemSettings] below into the\n"
"; game's own Engine.ini at every launch, before the engine reads it. Only\n"
"; those keys are changed; the rest of the game's file is kept.\n"
"; 1 = on (default), 0 = off\n"
"Enabled = 1\n"
"\n"
"; (read at launch) The game's folder under %LOCALAPPDATA% - the one holding\n"
"; Saved\\Config\\Windows. Not always the exe's name: STAR WARS Galactic Racer\n"
"; uses StarWarsGalacticRacer. Empty = Engine.ini is not written.\n"
"ConfigFolder =\n"
"\n"
"[UE.SystemSettings]\n"
"; Unreal console variables, one per line. A variable the game doesn't have\n"
"; is ignored by the engine. Put ; in front of a line to leave it out.\n"
";\n"
"; NVIDIA Aftermath (GPU crash dumps): many games ship with it on, with\n"
"; resource tracking that slows every GPU memory request and shader debug\n"
"; info that changes the driver's shader cache keys.\n"
"r.GPUCrashDebugging=0\n"
"r.GPUCrashDebugging.Aftermath=0\n"
"r.GPUCrashDebugging.Aftermath.ResourceTracking=0\n"
"r.GPUCrashDebugging.Aftermath.DumpShaderDebugInfo=0\n"
"r.GPUCrashDebugging.Aftermath.ShaderRegistration=0\n"
"r.GPUCrashDebugging.Aftermath.Markers=0\n"
"; Streaming: spread loading new areas over more frames, don't stop the\n"
"; game when streaming falls behind (brief pop-in instead of a hitch).\n"
"wp.Runtime.BlockOnSlowStreaming=0\n"
"s.AsyncLoadingTimeLimit=3\n"
"s.PriorityAsyncLoadingExtraTime=5\n"
"s.LevelStreamingActorsUpdateTimeLimit=1\n"
"s.PriorityLevelStreamingActorsUpdateExtraTime=0\n"
"s.LevelStreamingComponentsRegistrationGranularity=1\n"
"s.LevelStreamingComponentsUnregistrationGranularity=2\n"
"s.LevelStreamingRouteActorInitializationGranularity=1\n"
"s.UnregisterComponentsTimeLimit=0.5\n"
"s.LevelStreamingAddPrimitiveGranularity=10\n"
"s.ContinuouslyIncrementalGCWhileLevelsPendingPurge=0\n"
"s.ForceGCAfterLevelStreamedOut=0\n"
"; GPU memory the engine reuses instead of re-creating\n"
"r.RenderTargetPoolMin=1024\n"
"RHI.TransientAllocator.TextureCacheSize=256\n"
"RHI.TransientAllocator.BufferCacheSize=256\n"
"RHI.TransientAllocator.GarbageCollectLatency=300\n"
"r.GPUScene.UseGrowOnlyAllocationPolicy=1\n"
"; Spread per-frame streaming work\n"
"r.Streaming.AmortizeCPUToGPUCopy=1\n"
"r.Streaming.MaxNumTexturesToStreamPerFrame=8\n"
"r.Streaming.LimitPoolSizeToVRAM=1\n"
"r.Nanite.Streaming.MaxPageInstallsPerFrame=64\n"
"r.Nanite.Streaming.NumInitialRootPages=4096\n"
"r.LumenScene.SurfaceCache.CardCapturesPerFrame=150\n"
"; Shaders: draw an object only once its pipeline is ready; ray tracing\n"
"; pipelines compile in the background instead of stalling the frame.\n"
"r.PSOPrecaching=1\n"
"r.PSOPrecache.ProxyCreationWhenPSOReady=1\n"
"r.ShaderPipelineCache.Enabled=1\n"
"r.RayTracing.NonBlockingPipelineCreation=1\n"
"r.RayTracing.PSOCacheSize=500\n"
"r.RayTracing.Geometry.MaxBuiltPrimitivesPerFrame=50000\n"
"\n"
"[Shaders]\n"
"\n"
"; (read at launch) Shader pipelines. The game compiles a burst of them at\n"
"; every scene change (race start, new track section, cutscene) - the stutter\n"
"; left once traversal is fixed. Glidepath records each one the game makes in\n"
"; glidepath_pipelines.bin (beside this file; it holds the game's own shaders,\n"
"; so it stays on your PC), builds them all while the game starts next time,\n"
"; and hands them straight back when the game asks. The first session records;\n"
"; from the second on, scene changes are smooth.\n"
"; 1 = on (default), 0 = off\n"
"Record = 1\n"
"Preload = 1\n"
"\n"
"; (read at launch) Keep every pipeline built and give it back when the game\n"
"; asks for the same one again, instead of a new compile. Needed for Preload.\n"
"; 1 = on (default), 0 = off\n"
"Hold = 1\n"
"\n"
"; (read at launch) Threads that build the recorded pipelines at startup, at\n"
"; low priority. 0 = 4 (default). It starts once the game has made its own\n"
"; first pipelines, and stops by itself if the driver refuses any.\n"
"PreloadThreads = 0\n"
"\n"
"; (read at launch) The most pipelines kept (each takes a little memory).\n"
"MaxHeld = 60000\n"
"\n"
"; (read at launch) Stand-in pipelines (EXPERIMENTAL). A new graphics pipeline\n"
"; the game needs mid-play is compiled in the background instead of the game\n"
"; waiting for it (the shader hitch); what it draws appears a few frames late\n"
"; the first time instead. Covers the shaders not recorded yet - a first\n"
"; playthrough. Loading bursts longer than AsyncMaxQueue are made the normal\n"
"; way. 1 = on, 0 = off (default)\n"
"Async = 0\n"
"; Compute pipelines too (EXPERIMENTAL, needs Async): their dispatches are\n"
"; skipped until ready, which can show a brief glitch (a flash, a frame of\n"
"; wrong lighting) instead of a hitch. 1 = on, 0 = off (default)\n"
"AsyncCompute = 0\n"
"; Indirect guard for compute stand-ins: while one compiles (and 250 ms after),\n"
"; draws whose size the GPU works out (ExecuteIndirect) are held back - a\n"
"; skipped compute pass may be what writes their size. 1 = on (default)\n"
"AsyncComputeGuard = 1\n"
"; Threads compiling them (0 = all processors but two, 4-32).\n"
"AsyncThreads = 0\n"
"AsyncMaxQueue = 256\n"
"\n"
"[Fix]\n"
"\n"
"; Most traversal stutter comes from the game asking Windows for hundreds of\n"
"; small GPU memory blocks in one frame, each one a slow round trip. With\n"
"; this on, those small textures and buffers are carved out of a few large\n"
"; blocks made in advance instead.\n"
"; 1 = fixed (default), 0 = stock game behavior\n"
"Suballocate = 1\n"
"\n"
"; Press this key while playing to switch Suballocate on or off, for\n"
"; comparing the two in one session (rising chime = on, falling = off).\n"
"; F1-F12, a letter, or Mouse4 / Mouse5; empty = off.\n"
"ToggleKey = F9\n"
"\n"
"; (read at launch) Create the game's copy queue at high priority, so new\n"
"; areas' uploads finish sooner. 1 = on (default), 0 = the game's priority\n"
"RaiseCopyQueue = 1\n"
"\n"
"; (read at launch) Also take the requests for memory that must start out\n"
"; zero-filled (RE Engine makes most of its new memory this way), in graphics\n"
"; memory and in CPU-visible upload buffers. They get\n"
"; their own blocks, cleared once when made; each page is handed out only\n"
"; once, and used-up blocks are swapped for fresh ones in the background.\n"
"; 1 = on, 0 = off (default)\n"
"SuballocateZeroed = 0\n"
"\n"
"; (read at launch) With SuballocateZeroed, also take zero-filled textures the\n"
"; GPU writes itself. Safe there: their pages have never been used, so they\n"
"; hold no earlier resource's leftovers. 1 = on, 0 = off (default)\n"
"ZeroedGpuWrittenTextures = 0\n"
"\n"
"; (read at launch) Also pool resources created with the not-resident flag\n"
"; (D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT, 0x800 - used heavily by Northlight\n"
"; games like Control / Alan Wake 2). Pooled resources stay resident in\n"
"; Glidepath's blocks and MakeResident/Evict calls on them are skipped.\n"
"; 1 = on, 0 = off (default)\n"
"SuballocateNotResident = 0\n"
"\n"
"; (read at launch) The large blocks in graphics memory: their size (MB,\n"
"; 16-256), how many are made when the game starts (0-16), and the most they\n"
"; may total - both GPU pools together (MB, 256-16384; 0 = automatic: 30% of\n"
"; the memory budget Windows gives the game, at least 1024 - about 7 GB on a\n"
"; 24 GB card, 2 GB on an 8 GB one). No block is added while the card is over\n"
"; 80% of its budget; empty blocks go back after 10 s (one spare is kept), and\n"
"; at once above 85%.\n"
"BlockMB = 128\n"
"PrewarmBlocks = 4\n"
"MaxPoolMB = 0\n"
"\n"
"; (read at launch) The largest single resource carved out of a block (KB,\n"
"; 64-16384; never more than half a block).\n"
"MaxResourceKB = 16384\n"
"\n"
"; (read at launch) The same for CPU-visible buffers (system memory): block\n"
"; size (MB, 4-64) and the most they may total (MB, 16-2048).\n"
"HostBlockMB = 32\n"
"MaxHostPoolMB = 512\n"
"\n"
"; (read at launch) 1 = also pool the buffers a game keeps in system memory the\n"
"; CPU cannot map (a CUSTOM heap: CPU page NOT_AVAILABLE, memory pool L0), in\n"
"; blocks of HostBlockMB made ahead of need, up to MaxHostPoolMB; one buffer\n"
"; may fill a whole block. Black Myth: Wukong makes 32 MB pages of this kind\n"
"; (use HostBlockMB = 64 with it): one mid-play create waited 11-24 ms on the\n"
"; render thread. No block is made until the game asks for the first one.\n"
"; Default 0.\n"
"SuballocateSystemBuffers = 0\n"
"\n"
"; (read at launch) 1 = let ray tracing geometry builds that a game records one\n"
"; after another run together on the GPU. Black Myth: Wukong builds each newly\n"
"; streamed mesh's ray tracing data on its own, with a GPU-wide wait after each\n"
"; one, and every build then costs about 0.2 ms however small: 74 in one frame\n"
"; made a 16 ms GPU frame. Glidepath holds such builds until the next call that\n"
"; could use them (or Close) and records them back to back with one wait;\n"
"; mesh uploads in between pass only when they touch none of their memory.\n"
"; Default 0.\n"
"BatchAccelBuilds = 0\n"
"\n"
"[Reflex]\n"
"\n"
"; (read at launch) 1 = leave NVIDIA Reflex to the game (default; DLSS frame\n"
"; generation needs it). 0 keeps NVIDIA's Reflex plugin (sl.reflex.dll) from\n"
"; loading.\n"
"Reflex = 1\n"
"\n"
"[Advanced]\n"
"\n"
"; Write a log to glidepath.log (a fresh file every launch; the one before is\n"
"; kept as glidepath.last-launch.log).\n"
";  0 = off, 1 = what was hooked and any errors,\n"
";  2 = (default) also a HITCH line per frame at least HitchMs long and a\n"
";      STATS line every 30 seconds, 3 = everything (large; for bug reports)\n"
"Logging = 2\n"
"\n"
"; A frame at least this long (ms) gets a HITCH line (Logging 2 and 3).\n"
"HitchMs = 20\n"
"\n"
"; Press this key right after a stutter: a beep, a numbered line in\n"
"; glidepath_marks.txt to write what happened, and a MARK line in the log.\n"
"CaptureKey = F8\n"
"\n"
"; (read at launch) Save a report if the game crashes with a GPU error, to\n"
"; glidepath_crash_<date>_<time>.log. 0 = off, 1 = on (default),\n"
"; 2 = also Windows' DRED page faults, 3 = also every GPU command (slow)\n"
"CrashInfo = 1\n"
"\n"
"; (read at launch) Safe mode: after two crashed launches in a row, the next ones start\n"
"; with the optional and experimental parts off (glidepath_safe.ini, a copy of this file);\n"
"; two more crashes and Glidepath stays out of the game. Changing this file ends it.\n"
"SafeMode = 1\n"
"\n"
"; (read at launch) DirectX 11 games: the frame rate cap, frame times, benchmarks, the stats\n"
"; panel and LowLatency. The memory and shader fixes are DirectX 12 only. 0 = leave them alone.\n"
"Direct3D11 = 1\n"
"\n"
"; DEVELOPMENT (live). Also suballocate textures the GPU writes itself (UAV).\n"
"; Off by default: compressed GPU-written textures in reused memory can show\n"
"; leftover data. 0 = off (default), 1 = on\n"
"SuballocateGpuWrittenTextures = 0\n"
"\n"
"; DEVELOPMENT (read at launch). Create the game's graphics queues at high\n"
"; priority. 0 = off (default), 1 = on\n"
"RaiseDirectQueue = 0\n"
"\n"
"[Overlay]\n"
"\n"
"; (read at launch) An in-game panel with GPU, video memory, CPU, memory, frame\n"
"; rate, lows, a frame-time graph and the last hitch with its cause.\n"
"; 0 = off (default), 1 = shown from the start, 2 = hidden until the key\n"
"Overlay = 0\n"
"\n"
"; The key that shows and hides the panel\n"
"Key = F10\n"
"\n"
"; Corner: bottom-left (default), top-left, top-right, bottom-right\n"
"Position = bottom-left\n"
"\n"
"; Size in percent (50 - 300); 100 suits 1080p and scales with the resolution\n"
"Size = 100\n"
"\n"
"; The panel's font: any font installed in Windows (Arial, Segoe UI, Bahnschrift, Calibri, Verdana...)\n"
"Font = Arial\n"
"\n"
"[Benchmark]\n"
"\n"
"; (read at launch) A key that starts a timed benchmark run: play the same part of the game\n"
"; each time, and Glidepath Manager compares up to three runs (average, 1% and 0.1% lows).\n"
"; Runs are saved to glidepath_benchmarks next to the game; the last 30 are kept.\n"
"Key = F7\n"
"\n"
"; How long a run lasts, in seconds of play; 0 = until the key is pressed again\n"
"Seconds = 60\n"
"\n"
"; (read at launch) 1 = when the game exits, write glidepath_bench.txt (average, 1% and 0.1% lows,\n"
"; hitch counts, the worst frames, the same per minute) and glidepath_frames.csv (every frame time)\n"
"; for the whole session, for comparing scripted runs offline.\n"
"Summary = 0\n"
"; (read at launch) Save a small PNG of the picture every N seconds into glidepath_frames next to the\n"
"; game, with its brightness in the log, to catch rendering glitches in unattended runs. 0 = off.\n"
"FrameDumpSeconds = 0\n"
"; Width of those PNGs in pixels\n"
"FrameDumpWidth = 960\n"
"\n"
"[Prefetch]\n"
"\n"
"; (read at launch) Notes which parts of the game's files it reads while you play, and at the next\n"
"; launch reads them ahead into Windows' file cache (slowly, in the background), so levels and\n"
"; streamed assets come from RAM instead of the drive. Helps most on hard drives and SATA SSDs.\n"
"; Skipped when less than 4 GB of RAM is free. Windows drops the cache by itself when it needs RAM.\n"
"Prefetch = 0\n"
"; The most it reads ahead, in MB. 0 = automatic (40% of free RAM, at most 16 GB).\n"
"MaxMB = 0\n"
"\n"
"[Diagnostics]\n"
"\n"
"; (read at launch) Hitch recorder: for every HITCH line, write what the\n"
"; game's main threads were doing during that frame to glidepath_hitches.txt\n"
"; (a new file each launch). It looks at them about 1000 times a second, which\n"
"; costs a little CPU, so leave it off unless you're chasing a stutter.\n"
"; tools\\symbolize.py turns the addresses into function names.\n"
"; 0 = off (default), 1 = on\n"
"HitchRecorder = 0\n"
"\n"
"; (read at launch) How often the threads are looked at, per second (100-4000).\n"
"SampleHz = 1000\n"
"\n"
"; (read at launch) The threads to look at, by the start of their name.\n"
"; auto = the thread that presents frames plus the busiest threads (for games\n"
"; whose threads aren't named like Unreal's).\n"
"Threads = GameThread,RenderThread,RHIThread\n"
"\n"
"; (read at launch) WaitStacks = N: each report adds, per thread, its N most frequent\n"
"; complete call stacks of waiting samples - who waits for what. 0 = off.\n"
"WaitStacks = 0\n"
"\n"
"; (read at launch) Timeline = 1: each report adds one line per thread, one character per\n"
"; sample in time order (. waiting, g waiting for the GPU, d driver, m D3D12, x game code).\n"
"Timeline = 0\n";
#endif

// One reader for boot and live (the Mouse Fix rule). Every key falls back to
// `fb` when it is missing: boot passes the declared defaults (a fresh
// Config); live passes the same defaults except Logging, which keeps its
// last value so a deleted Logging line can't silence a session's log. `c`
// and `fb` must be different objects. Ranges are checked here, for both.
// ReadKeys reads one file's sections; `over` (a test run's section, every key
// in one) keeps fb's [Engine] lines, replacing or adding the section's, and
// Engine = 0 there drops them and the texture pool cap.
static void ReadKeys(Config& c, const Config& fb, const char* ini, const char* fix, const char* adv, const char* rfx,
                     const char* fps, const char* eng, bool over)
{
    c.suballocate   = GetPrivateProfileIntA(fix, KEY_SUBALLOCATE, fb.suballocate, ini) ? 1 : 0;
    c.reflex        = GetPrivateProfileIntA(rfx, "Reflex", fb.reflex, ini) ? 1 : 0;
    c.maxFps        = GetPrivateProfileIntA(fps, "MaxFps", fb.maxFps, ini);
    c.autoCap       = GetPrivateProfileIntA(fps, "AutoCap", fb.autoCap, ini) ? 1 : 0;
    c.timerRes      = GetPrivateProfileIntA(fps, "TimerResolution", fb.timerRes, ini) ? 1 : 0;
    c.frameTimes    = GetPrivateProfileIntA(adv, "FrameTimes", fb.frameTimes, ini) ? 1 : 0;
    c.dataReadMBs   = GetPrivateProfileIntA(adv, "DataReadMBs", fb.dataReadMBs, ini);
    GetPrivateProfileStringA(fix, "ToggleKey", fb.toggleKey, c.toggleKey, sizeof(c.toggleKey), ini);
    c.blockMB       = GetPrivateProfileIntA(fix, "BlockMB", fb.blockMB, ini);
    c.prewarmBlocks = GetPrivateProfileIntA(fix, "PrewarmBlocks", fb.prewarmBlocks, ini);
    c.maxPoolMB     = GetPrivateProfileIntA(fix, "MaxPoolMB", fb.maxPoolMB, ini);
    c.maxResourceKB = GetPrivateProfileIntA(fix, "MaxResourceKB", fb.maxResourceKB, ini);
    c.hostBlockMB   = GetPrivateProfileIntA(fix, "HostBlockMB", fb.hostBlockMB, ini);
    c.subSysBuffers = GetPrivateProfileIntA(fix, "SuballocateSystemBuffers", fb.subSysBuffers, ini) != 0;
    c.maxHostPoolMB = GetPrivateProfileIntA(fix, "MaxHostPoolMB", fb.maxHostPoolMB, ini);
    c.autoPool = fb.autoPool;
    if (over)
    {
        memcpy(c.engine, fb.engine, sizeof(c.engine));
        c.nEngine = fb.nEngine;
        if (!GetPrivateProfileIntA(eng, "Engine", 1, ini)) { c.nEngine = 0; c.autoPool = 0; }
    }
#ifdef TEST_BUILD
    if (!over)
    {
        c.nEngine = 0;
        if (GetPrivateProfileIntA(fix, "StreamingFix", 1, ini))
        {
            auto& e = c.engine[c.nEngine++];
            strcpy_s(e.cls, sizeof(e.cls), STREAMING_CLS);
            STREAMING_FLD.Get(e.fld);
            strcpy_s(e.val, sizeof(e.val), "0");
            e.cap = false;
        }
    }
#else
    {
        // [Engine]: every "Class.Field = value" line (a run's: replacing the same Class.Field)
        static char sec[8192];
        DWORD len = GetPrivateProfileSectionA(eng, sec, sizeof(sec), ini);
        if (!over) c.nEngine = 0;
        for (char* p = sec; len && *p; p += strlen(p) + 1)
        {
            if (*p == ';' || *p == '#') continue;
            char key[200] = {}, val[64] = {};
            if (sscanf_s(p, " %199[^=] = %63s", key, (unsigned)sizeof(key), val, (unsigned)sizeof(val)) != 2) continue;
            for (char* k = key + strlen(key); k > key && (k[-1] == ' ' || k[-1] == '\t'); ) *--k = 0;
            char* dot = strchr(key, '.');
            if (!dot) continue;
            *dot = 0;
            int i = 0;
            while (i < c.nEngine && (_stricmp(c.engine[i].cls, key) || _stricmp(c.engine[i].fld, dot + 1))) ++i;
            if (i == 16) continue;
            auto& e = c.engine[i];
            strncpy_s(e.cls, sizeof(e.cls), key, _TRUNCATE);
            strncpy_s(e.fld, sizeof(e.fld), dot + 1, _TRUNCATE);
            strcpy_s(e.val, sizeof(e.val), val);
            e.cap = false;
            if (i == c.nEngine) c.nEngine++;
        }
    }
#endif
    c.logging = GetPrivateProfileIntA(adv, "Logging", fb.logging, ini);
    c.hitchMs = GetPrivateProfileIntA(adv, "HitchMs", fb.hitchMs, ini);
    GetPrivateProfileStringA(adv, "CaptureKey", fb.captureKey, c.captureKey, sizeof(c.captureKey), ini);
    c.probe   = GetPrivateProfileIntA(adv, "Probe", fb.probe, ini) ? 1 : 0;
    c.raiseDirectQueue = GetPrivateProfileIntA(adv, "RaiseDirectQueue", fb.raiseDirectQueue, ini) ? 1 : 0;
    c.subGpuTextures   = GetPrivateProfileIntA(adv, "SuballocateGpuWrittenTextures", fb.subGpuTextures, ini) ? 1 : 0;
    c.subZeroed        = GetPrivateProfileIntA(fix, "SuballocateZeroed", fb.subZeroed, ini) ? 1 : 0;
    c.subZeroedUavTex  = GetPrivateProfileIntA(fix, "ZeroedGpuWrittenTextures", fb.subZeroedUavTex, ini) ? 1 : 0;
    c.subNotResident   = GetPrivateProfileIntA(fix, "SuballocateNotResident", fb.subNotResident, ini) ? 1 : 0;
    c.deferVirtualFree = GetPrivateProfileIntA(fix, "DeferVirtualFree", fb.deferVirtualFree, ini) ? 1 : 0;
    c.adjustVramReport = GetPrivateProfileIntA(fix, "AdjustVramReport", fb.adjustVramReport, ini) ? 1 : 0;
    c.raiseCopyQueue   = GetPrivateProfileIntA(fix, "RaiseCopyQueue", fb.raiseCopyQueue, ini) ? 1 : 0;
    c.crashInfo        = GetPrivateProfileIntA(adv, "CrashInfo", fb.crashInfo, ini);
    c.fakeVramMB       = GetPrivateProfileIntA(adv, "FakeVramMB", fb.fakeVramMB, ini);
    c.debugLayer       = GetPrivateProfileIntA(adv, "DebugLayer", fb.debugLayer, ini) ? 1 : 0;
}

static void ReadConfig(Config& c, const Config& fb)
{
    ReadKeys(c, fb, g_files.iniPath, INI_FIX, INI_ADV, "Reflex", "FrameRate", "Engine", false);
    if (g_pt.v)   // a test: the file's [Test] keys (every run), then this run's [RunN], over the ini
    {
        char run[16];
        _snprintf_s(run, sizeof(run), _TRUNCATE, "Run%d", g_pt.n);
        for (const char* sec : { "Test", (const char*)run })
        {
            Config b = c;
            ReadKeys(c, b, g_pt.state, sec, sec, sec, sec, sec, true);
        }
    }

    if (c.logging < 0 || c.logging > 3) c.logging = fb.logging;
    if (c.crashInfo < 0 || c.crashInfo > 3) c.crashInfo = fb.crashInfo;
    if (c.hitchMs < 1) c.hitchMs = fb.hitchMs;
    if (c.blockMB < 16 || c.blockMB > 256) c.blockMB = fb.blockMB;
    if (c.prewarmBlocks < 0 || c.prewarmBlocks > 16) c.prewarmBlocks = fb.prewarmBlocks;
    if (c.maxResourceKB < 64 || c.maxResourceKB > 262144) c.maxResourceKB = fb.maxResourceKB;   // GLIDEPATH 0.4: up to 256 MB (render targets)
    if (c.maxPoolMB != 0 && (c.maxPoolMB < 256 || c.maxPoolMB > 16384)) c.maxPoolMB = fb.maxPoolMB;   // 0: automatic
    if (c.maxPoolMB != 0 && c.maxPoolMB < c.blockMB) c.maxPoolMB = c.blockMB;
    if (c.hostBlockMB < 4 || c.hostBlockMB > 64) c.hostBlockMB = fb.hostBlockMB;
    if (c.maxHostPoolMB < 16 || c.maxHostPoolMB > 2048) c.maxHostPoolMB = fb.maxHostPoolMB;
    if (c.maxHostPoolMB < c.hostBlockMB) c.maxHostPoolMB = c.hostBlockMB;
    if (c.maxFps < 0) c.maxFps = 0;
    if (c.maxFps > 0 && c.maxFps < 20) c.maxFps = 20;
    if (c.maxFps > 2000) c.maxFps = 2000;
    if (c.dataReadMBs && (c.dataReadMBs < 25 || c.dataReadMBs > 8000)) c.dataReadMBs = fb.dataReadMBs;
    // GLIDEPATH: the Frostbite-only features stay off whatever the ini says
    c.nEngine = 0; c.autoPool = 0; c.probe = 0; c.dataReadMBs = 0;
}

static void LoadConfig()
{
    char dir[MAX_PATH] = {};
    DWORD n = GetModuleFileNameA(g_files.module, dir, MAX_PATH);
    char* slash = (n && n < MAX_PATH) ? strrchr(dir, '\\') : NULL;
    if (!slash) return;
    slash[1] = 0;
    _snprintf_s(g_files.iniPath, sizeof(g_files.iniPath), _TRUNCATE, "%sglidepath.ini", dir);
    _snprintf_s(g_files.logPath, sizeof(g_files.logPath), _TRUNCATE, "%sglidepath.log", dir);
    _snprintf_s(g_files.marksPath, sizeof(g_files.marksPath), _TRUNCATE, "%sglidepath_marks.txt", dir);
    _snprintf_s(g_files.memPath, sizeof(g_files.memPath), _TRUNCATE, "%sglidepath_memory.txt", dir);
    GetLocalTime(&g_files.started);
    PoolTestStart(dir);

    if (GetFileAttributesA(g_files.iniPath) == INVALID_FILE_ATTRIBUTES)
    {
        FILE* f = NULL;
        if (fopen_s(&f, g_files.iniPath, "wb") == 0 && f)
        {
            fputs(DEFAULT_INI, f);
            fclose(f);
            g_files.iniCreated = true;
        }
    }
    if (g_safeIni[0]) strcpy_s(g_files.iniPath, sizeof(g_files.iniPath), g_safeIni);   // GLIDEPATH 0.6.2: safe mode
    ReadConfig(g_cfg, Config());    // every key; a missing one = its default
}

// ----------------------------------------------------------------------------
// Time: everything is QPC, the clock PresentMon and ETW use, so a log lines
// up with their captures. Stamps are ms since the mod started (qpc0, logged).
// ----------------------------------------------------------------------------
static LONGLONG g_qpcFreq = 1, g_qpc0 = 0;
static inline LONGLONG Now() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; }
static inline double Ms(LONGLONG ticks) { return ticks * 1000.0 / (double)g_qpcFreq; }
LONGLONG GpQpc0() { return g_qpc0; }   // GLIDEPATH 0.6.9: mono.cpp stamps JIT compiles on the same clock as the hitch log

// ----------------------------------------------------------------------------
// Logging (the Mouse Fix log: one critical section, opened once, shared for
// reading, flushed per line, capped per session)
// ----------------------------------------------------------------------------
struct LazyCs
{
    CRITICAL_SECTION cs;
    volatile LONG    state = 0;   // 0 = uninit, 1 = initializing, 2 = ready
};
static void EnsureCs(LazyCs& l)
{
    LONG st = InterlockedCompareExchange(&l.state, 1, 0);
    if (st == 0)
    {
        InitializeCriticalSection(&l.cs);
        InterlockedExchange(&l.state, 2);
    }
    else while (l.state != 2) Sleep(0);
}

// The log rolls: at LOG_SEGMENT_BYTES, glidepath.log becomes
// glidepath.previous.log (replacing the one before) and a new one starts,
// so a long Logging 3 session keeps going (and F8 keeps working) in at most
// two segments on disk. Each new segment opens with the session's start
// (everything up to "init done") and every setup line so far, so a segment,
// or a capture cut from one, always says which build and settings ran.
struct LogState
{
    LazyCs cs;
    FILE*  file = NULL;
    long   bytes = 0;
    long   rollRetryAt = 0;
    int    segment = 1;
    char*  head = NULL;
    size_t headLen = 0, headCap = 0;
    bool   headDone = false;
};
static LogState g_log;
#ifndef LOG_SEGMENT_MB
#define LOG_SEGMENT_MB 128   // a test build sets a small one (/DLOG_SEGMENT_MB=1) to roll quickly
#endif
static const long LOG_SEGMENT_BYTES = LOG_SEGMENT_MB * 1024L * 1024;
static const size_t LOG_HEAD_MAX = 256 * 1024;
static const char* const LOG_ROLL_MARK = "--- log rolled";

static void PreviousLogPath(char* out, size_t size)
{
    strncpy_s(out, size, g_files.logPath, _TRUNCATE);
    char* dot = strrchr(out, '.');
    if (dot) _snprintf_s(dot, out + size - dot, _TRUNCATE, ".previous.log");
}

static void LogKeepHead(const char* text, size_t n)
{
    if (g_log.headLen + n > LOG_HEAD_MAX) return;
    if (g_log.headLen + n > g_log.headCap)
    {
        size_t cap = g_log.headCap ? g_log.headCap : 16384;
        while (cap < g_log.headLen + n) cap *= 2;
        char* p = (char*)realloc(g_log.head, cap);
        if (!p) return;
        g_log.head = p;
        g_log.headCap = cap;
    }
    memcpy(g_log.head + g_log.headLen, text, n);
    g_log.headLen += n;
}

// Under the log lock.
static void LogRoll()
{
    char prev[MAX_PATH];
    PreviousLogPath(prev, sizeof(prev));
    fclose(g_log.file);
    DeleteFileA(prev);
    bool moved = MoveFileA(g_files.logPath, prev) != 0;
    // A capture reading the log right now keeps it from being renamed:
    // carry on in it and try again after another MB.
    g_log.file = _fsopen(g_files.logPath, moved ? "w" : "a", _SH_DENYWR);
    if (!moved) { g_log.rollRetryAt = g_log.bytes + (1L << 20); return; }
    g_log.bytes = 0;
    g_log.rollRetryAt = 0;
    ++g_log.segment;
    if (!g_log.file) return;
    if (g_log.head) fwrite(g_log.head, 1, g_log.headLen, g_log.file);
    const char* name = strrchr(prev, '\\');
    int n = fprintf(g_log.file, "%s (part %d): the part before this is in %s ---\n", LOG_ROLL_MARK, g_log.segment,
                    name ? name + 1 : prev);
    g_log.bytes = (long)g_log.headLen + (n > 0 ? n : 0);
}

#ifdef TEST_BUILD
// The log's revealing names and words, swapped for neutral ones as each line
// is written. Longest first where one contains another.
static size_t Neutral(const char* in, size_t n, char* out, size_t cap)
{
    static char full[160], fld[64];
    if (!fld[0])
    {
        STREAMING_FLD.Get(fld);
        _snprintf_s(full, sizeof(full), _TRUNCATE, "%s.%s", STREAMING_CLS, fld);
    }
    const char* words[][2] = {
        { full, "StreamingFix" }, { fld, "StreamingFix" }, { STREAMING_CLS, "StreamingFix" },
        { "SuballocateGpuWrittenTextures", "MemoryFixTextures" }, { "Suballocate", "MemoryFix" },
        { "suballocation", "memory fix" }, { "suballocated", "taken by the memory fix" },
        { "SUB: ", "MEM: " }, { "SUB fix", "MEM fix" }, { "[Engine]", "[Streaming]" }, { "ENGINE: ", "STREAMING: " },
        { "RaiseCopyQueue", "QueueFix" }, { "RaiseDirectQueue", "QueueFix2" },
        { "pooled", "reserved" }, { "pools", "caches" }, { "pool", "cache" }, { "Pool", "Cache" },
    };
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; )
    {
        bool hit = false;
        for (auto& w : words)
        {
            size_t k = strlen(w[0]);
            if (k && i + k <= n && memcmp(in + i, w[0], k) == 0)
            {
                size_t m = strlen(w[1]);
                if (o + m >= cap) return o;
                memcpy(out + o, w[1], m); o += m; i += k; hit = true;
                break;
            }
        }
        if (!hit) out[o++] = in[i++];
    }
    return o;
}
#endif

// stampTicks < 0: stamp with now. Stamps are written at Logging 3 only.
static void LogWriteAt(LONGLONG stampTicks, const char* fmt, va_list ap)
{
    char stack[2048];
    char* text = stack;
    int pre = 0;
    if (g_cfg.logging >= 3)
        pre = _snprintf_s(stack, sizeof(stack), _TRUNCATE, "%10.3f| ", Ms((stampTicks < 0 ? Now() : stampTicks) - g_qpc0));
    if (pre < 0) pre = 0;
    va_list count;
    va_copy(count, ap);
    int body = _vscprintf(fmt, count);
    va_end(count);
    if (body < 0) return;
    size_t need = (size_t)pre + body + 2;
    if (need > sizeof(stack))
    {
        text = (char*)malloc(need);
        if (!text) return;
        memcpy(text, stack, pre);
    }
    vsnprintf(text + pre, need - pre, fmt, ap);
    size_t len = (size_t)pre + body;
    text[len++] = '\n';
#ifdef TEST_BUILD
    {
        size_t cap = len * 2 + 64;
        char* swapped = (char*)malloc(cap);
        if (!swapped) { if (text != stack) free(text); return; }
        len = Neutral(text, len, swapped, cap);
        if (text != stack) free(text);
        text = swapped;
    }
#endif

    EnsureCs(g_log.cs);
    EnterCriticalSection(&g_log.cs.cs);
    if (!g_log.file)
    {
        char prev[MAX_PATH];   // the last launch's, if it rolled
        PreviousLogPath(prev, sizeof(prev));
        DeleteFileA(prev);
        // GLIDEPATH 0.4: the last launch's log is kept as glidepath.last-launch.log, so a
        // quick relaunch doesn't lose the session that mattered
        char last[MAX_PATH];
        strncpy_s(last, sizeof(last), g_files.logPath, _TRUNCATE);
        if (char* dot = strrchr(last, '.')) _snprintf_s(dot, last + sizeof(last) - dot, _TRUNCATE, ".last-launch.log");
        MoveFileExA(g_files.logPath, last, MOVEFILE_REPLACE_EXISTING);
        g_log.file = _fsopen(g_files.logPath, "w", _SH_DENYWR);
    }
    if (g_log.file)
    {
        fwrite(text, 1, len, g_log.file);
        g_log.bytes += (long)len;
        if (!g_log.headDone || strncmp(text + pre, "setup:", 6) == 0) LogKeepHead(text, len);
        if (!g_log.headDone && strstr(text + pre, "--- glidepath init done ---")) g_log.headDone = true;
        if (g_log.bytes > LOG_SEGMENT_BYTES && g_log.bytes >= g_log.rollRetryAt) LogRoll();
        if (g_log.file) fflush(g_log.file);
    }
    LeaveCriticalSection(&g_log.cs.cs);
    if (text != stack) free(text);
}
static void Log(const char* fmt, ...)
{
    if (!g_cfg.logging || !g_files.logPath[0]) return;
    va_list ap; va_start(ap, fmt); LogWriteAt(-1, fmt, ap); va_end(ap);
}
static void LogAt(LONGLONG stampTicks, const char* fmt, ...)
{
    if (!g_cfg.logging || !g_files.logPath[0]) return;
    va_list ap; va_start(ap, fmt); LogWriteAt(stampTicks, fmt, ap); va_end(ap);
}
// Lines that come during play (Logging 2 and 3); Logging 1 stays quiet after
// startup, with errors only.
static void Log2(const char* fmt, ...)
{
    if (g_cfg.logging < 2 || !g_files.logPath[0]) return;
    va_list ap; va_start(ap, fmt); LogWriteAt(-1, fmt, ap); va_end(ap);
}

// GLIDEPATH: [Advanced] CacheCores - on a CPU whose cores don't all share the same size of
// L3 cache (Ryzen X3D with two dies: one die has the 3D V-Cache), keep the game on the cores
// with the larger L3, or with CacheCores = split keep frame-critical threads (Game/Render/RHI)
// on the V-Cache die while moving background shader compilers & streaming workers to the other die.
static DWORD_PTR g_splitVCacheMask = 0;
static DWORD_PTR g_splitOtherMask  = 0;
static DWORD_PTR g_cacheDieMask    = 0;   // GLIDEPATH 0.6.9: the larger-L3 cores (HITCH lines' cpu part), 0 = one kind of core
static DWORD     g_splitMainTid    = 0;

static bool StartsWithI(const char* s, const char* prefix)
{
    while (*prefix) { if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false; ++s; ++prefix; }
    return true;
}

static DWORD WINAPI SplitAffinityThread(LPVOID)
{
    typedef HRESULT (WINAPI* PFN_GTD)(HANDLE, PWSTR*);
    PFN_GTD pGtd = (PFN_GTD)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");
    DWORD myPid = GetCurrentProcessId();
    DWORD myTid = GetCurrentThreadId();
    SetThreadAffinityMask(GetCurrentThread(), g_splitOtherMask);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    struct Seen { DWORD tid; int role; };
    Seen seen[512];
    int nSeen = 0;
    int lastFrame = -1, lastBg = -1, logs = 0;

    for (int pass = 0; ; ++pass)
    {
        Sleep(pass < 40 ? 500 : 2500);
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) continue;
        THREADENTRY32 te = {}; te.dwSize = sizeof(te);
        int frameCount = 0, bgCount = 0;
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
        {
            if (te.th32OwnerProcessID != myPid || te.th32ThreadID == myTid) continue;
            HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
            if (!h) continue;
            int prio = GetThreadPriority(h);
            char name[96] = "";
            if (pGtd)
            {
                PWSTR w = NULL;
                if (SUCCEEDED(pGtd(h, &w)) && w)
                {
                    WideCharToMultiByte(CP_UTF8, 0, w, -1, name, sizeof(name), NULL, NULL);
                    LocalFree(w);
                }
            }
            int role = 0;
            if (te.th32ThreadID == g_splitMainTid ||
                StartsWithI(name, "GameThread") ||
                StartsWithI(name, "RenderThread") ||
                StartsWithI(name, "RHIThread") ||
                StartsWithI(name, "RHISubmission") ||
                StartsWithI(name, "RHIInterrupt") ||
                StartsWithI(name, "AudioThread"))
            {
                role = 1; // CCD0: 3D V-Cache die
                ++frameCount;
            }
            else if (prio < THREAD_PRIORITY_NORMAL ||
                     StartsWithI(name, "Background Worker") ||
                     StartsWithI(name, "Reserve Worker") ||
                     StartsWithI(name, "D3D Background") ||
                     StartsWithI(name, "FAsyncLoading") ||
                     StartsWithI(name, "IoDispatcher") ||
                     StartsWithI(name, "IoService") ||
                     StartsWithI(name, "ShaderCompiling") ||
                     StartsWithI(name, "Glidepath") ||
                     StartsWithI(name, "PoolThread"))
            {
                role = 2; // CCD1: frequency die for compilers & streaming
                ++bgCount;
            }

            if (role != 0)
            {
                int idx = -1;
                for (int i = 0; i < nSeen; ++i) if (seen[i].tid == te.th32ThreadID) { idx = i; break; }
                bool needSet = (idx < 0) || (seen[idx].role != role);
                if (needSet)
                {
                    SetThreadAffinityMask(h, role == 1 ? g_splitVCacheMask : g_splitOtherMask);
                    if (idx >= 0) seen[idx].role = role;
                    else if (nSeen < 512) seen[nSeen++] = { te.th32ThreadID, role };
                }
            }
            CloseHandle(h);
        }
        CloseHandle(snap);
        if ((frameCount != lastFrame || bgCount != lastBg) && logs < 12)
        {
            lastFrame = frameCount; lastBg = bgCount; ++logs;
            Log("CPU: split-CCD pinned %d frame thread(s) to V-Cache die (0x%llX), %d worker/compiler thread(s) to other die (0x%llX)",
                frameCount, (unsigned long long)g_splitVCacheMask, bgCount, (unsigned long long)g_splitOtherMask);
        }
    }
    return 0;
}

static void KeepOnCacheCores(const char* ini)
{
    char val[32] = "0";
    GetPrivateProfileStringA("Advanced", "CacheCores", "0", val, sizeof(val), ini);
    bool isSplit = _stricmp(val, "split") == 0;
    bool isAuto  = _stricmp(val, "auto") == 0;
    bool isOn    = isSplit || isAuto || _stricmp(val, "1") == 0 || _stricmp(val, "on") == 0 || _stricmp(val, "true") == 0;
    if (!isOn) { Log("CPU: CacheCores = 0 - Windows picks the cores"); return; }
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationCache, NULL, &len);
    if (!len) return;
    BYTE* buf = (BYTE*)malloc(len);
    if (!buf) return;
    if (!GetLogicalProcessorInformationEx(RelationCache, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf, &len)) { free(buf); return; }
    DWORD bigSize = 0, smallSize = 0xFFFFFFFF; GROUP_AFFINITY big = {}; int l3s = 0;
    for (DWORD off = 0; off < len; )
    {
        auto* e = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf + off);
        if (e->Relationship == RelationCache && e->Cache.Level == 3)
        {
            ++l3s;
            if (e->Cache.CacheSize > bigSize) { bigSize = e->Cache.CacheSize; big = e->Cache.GroupMask; }
            if (e->Cache.CacheSize < smallSize) smallSize = e->Cache.CacheSize;
        }
        off += e->Size;
    }
    free(buf);
    if (l3s < 2 || bigSize == smallSize) { Log("CPU: all cores share the same size of L3 cache - CacheCores has nothing to do"); return; }

    DWORD_PTR procMask = 0, sysMask = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask);
    DWORD_PTR want = (DWORD_PTR)big.Mask & sysMask;
    DWORD_PTR other = sysMask & ~want;
    WORD groups = GetActiveProcessorGroupCount();
    if (groups > 1 || !want) { Log("CPU: CacheCores - more than one processor group, left to Windows"); return; }
    g_cacheDieMask = want;
    if (isSplit && other)
    {
        g_splitVCacheMask = want;
        g_splitOtherMask  = other;
        g_splitMainTid    = GetCurrentThreadId();
        SetThreadAffinityMask(GetCurrentThread(), want);
        HANDLE t = CreateThread(NULL, 0, SplitAffinityThread, NULL, 0, NULL);
        if (t) CloseHandle(t);
        int nBig = 0; for (DWORD_PTR m = want; m; m &= m - 1) ++nBig;
        int nOth = 0; for (DWORD_PTR m = other; m; m &= m - 1) ++nOth;
        Log("CPU: split-CCD affinity ON ([Advanced] CacheCores = split): frame threads on V-Cache die (%lu MB, %d threads, mask 0x%llX), background/compiler workers on other die (%lu MB, %d threads, mask 0x%llX)",
            bigSize >> 20, nBig, (unsigned long long)want, smallSize >> 20, nOth, (unsigned long long)other);
        return;
    }
    if (!SetProcessAffinityMask(GetCurrentProcess(), want)) { Log("CPU: CacheCores - setting the cores failed (error %lu)", GetLastError()); return; }
    int n = 0; for (DWORD_PTR m = want; m; m &= m - 1) ++n;
    Log("CPU: game kept on the cores with the larger L3 cache (%lu MB against %lu MB): %d logical processors, mask 0x%llX ([Advanced] CacheCores)",
        bigSize >> 20, smallSize >> 20, n, (unsigned long long)want);
}

#include "frostbite.h"   // type records, memory scans, live settings objects

// ----------------------------------------------------------------------------
// Threads: a slot per thread that calls a hook, holding its name and this
// frame's totals. The names are the engine's own (Job0-Job13, RenderLoop...).
// ----------------------------------------------------------------------------
struct ThreadSlot
{
    DWORD          tid;
    char           name[48];
    volatile LONG64 createTicks;  // this frame, inside create calls
    volatile LONG64 waitTicks;    // this frame, residency waits inside them
    volatile LONG   creates;
};
static const int MAX_SLOTS = 256;
static ThreadSlot     g_slots[MAX_SLOTS];
static volatile LONG  g_slotCount = 0;
static thread_local int      t_slot = -1;
static thread_local int      t_inCreate = 0;
static thread_local LONGLONG t_waitTicks = 0;   // running total of this thread's KMT waits
static thread_local UINT     t_createState = 0; // GLIDEPATH 0.6.9: initial state of the create in progress (Finish reads it)

typedef HRESULT (WINAPI* PFN_GetThreadDescription)(HANDLE, PWSTR*);
static PFN_GetThreadDescription p_GetThreadDescription;

static int MySlot()
{
    if (t_slot >= 0) return t_slot;
    LONG i = InterlockedIncrement(&g_slotCount) - 1;
    if (i >= MAX_SLOTS) { t_slot = MAX_SLOTS - 1; return t_slot; }   // overflow shares the last
    ThreadSlot& s = g_slots[i];
    s.tid = GetCurrentThreadId();
    s.name[0] = 0;
    PWSTR w = NULL;
    if (p_GetThreadDescription && SUCCEEDED(p_GetThreadDescription(GetCurrentThread(), &w)) && w)
    {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, s.name, sizeof(s.name), NULL, NULL);
        LocalFree(w);
    }
    if (!s.name[0]) _snprintf_s(s.name, sizeof(s.name), _TRUNCATE, "tid%lu", s.tid);
    t_slot = i;
    return i;
}

// ----------------------------------------------------------------------------
// This frame's totals (between one Present and the next)
// ----------------------------------------------------------------------------
enum Kind : unsigned short
{
    K_COMMITTED, K_COMMITTED1, K_COMMITTED2, K_COMMITTED3, K_HEAP, K_HEAP1,
    K_PLACED, K_PLACED1, K_PLACED2, K_RESERVED, K_RESERVED1, K_RESERVED2,
    K_MAKERESIDENT, K_EVICT, K_ENQUEUE, K_FRAME,
    K_SUB, K_SUB1, K_SUB2, K_SUB3,   // a committed request made placed by the fix
    K_COUNT
};
static const char* KIND_NAME[K_COUNT] = {
    "committed", "committed1", "committed2", "committed3", "heap", "heap1",
    "placed", "placed1", "placed2", "reserved", "reserved1", "reserved2",
    "MakeResident", "Evict", "EnqueueMakeResident", "FRAME",
    "sub", "sub1", "sub2", "sub3" };
enum Cat { C_COMMITTED, C_HEAP, C_PLACED, C_RESERVED, C_RESIDENCY, C_SUB, C_FRAME, C_COUNT };
static Cat CatOf(Kind k)
{
    switch (k)
    {
    case K_COMMITTED: case K_COMMITTED1: case K_COMMITTED2: case K_COMMITTED3: return C_COMMITTED;
    case K_HEAP: case K_HEAP1:                                                 return C_HEAP;
    case K_PLACED: case K_PLACED1: case K_PLACED2:                             return C_PLACED;
    case K_RESERVED: case K_RESERVED1: case K_RESERVED2:                       return C_RESERVED;
    case K_SUB: case K_SUB1: case K_SUB2: case K_SUB3:                         return C_SUB;
    case K_FRAME:                                                              return C_FRAME;
    default:                                                                   return C_RESIDENCY;
    }
}

struct FrameAcc
{
    volatile LONG   count[C_COUNT];
    volatile LONG64 createTicks;      // thread-time inside create calls
    volatile LONG64 waitTicks;        // residency waits inside them
    volatile LONG64 otherWaitTicks;   // KMT waits outside any create call
    volatile LONG64 bytes;
    // GLIDEPATH 0.6.9: what this frame's creates were - buffers, textures, and buffers made in the
    // ray-tracing acceleration structure state (one per mesh brought into the ray-traced scene)
    volatile LONG   kBuf, kTex, kAs;
    volatile LONG64 kBufBytes, kTexBytes, kAsBytes;
};
static FrameAcc g_frame;

// ----------------------------------------------------------------------------
// The event ring (Logging 3): hooks claim a slot with one interlocked add,
// fill it and publish it with its sequence number; the writer thread drains
// it into the log. A lapped slot is counted as dropped, never blocked on.
// ----------------------------------------------------------------------------
struct Event
{
    volatile LONG64 seq;      // index + 1 once published
    LONGLONG qpc, dur, wait, extra;
    UINT64   bytes, width;
    DWORD    tid;
    int      slot;
    unsigned short kind, heapType, dim, mips;
    UINT32   heapFlags, resFlags, format, count, height, depth;
    LONG     hr;
};
static const LONG64 RING_SIZE = 1 << 17;   // ~65 s at the busiest rates seen
static Event*         g_ring = NULL;
static volatile LONG64 g_ringHead = 0;

static Event* RingClaim(LONG64& idx)
{
    idx = InterlockedIncrement64(&g_ringHead) - 1;
    Event* e = &g_ring[idx & (RING_SIZE - 1)];
    InterlockedExchange64(&e->seq, 0);
    return e;
}
static void RingPublish(Event* e, LONG64 idx) { InterlockedExchange64(&e->seq, idx + 1); }

// ----------------------------------------------------------------------------
// The device hooks
// ----------------------------------------------------------------------------
struct CallScope
{
    LONGLONG t0, w0;
    int      slot;
    CallScope() { slot = MySlot(); ++t_inCreate; w0 = t_waitTicks; t0 = Now(); }
};

static UINT64 ResourceBytes(ID3D12Device* d, const D3D12_RESOURCE_DESC* rd)
{
    if (!d || !rd) return 0;
    D3D12_RESOURCE_ALLOCATION_INFO ai = d->GetResourceAllocationInfo(0, 1, rd);
    return ai.SizeInBytes == UINT64_MAX ? 0 : ai.SizeInBytes;
}

static void CrashSeen(HRESULT presentHr);   // the crash file, below

// The cost is taken before anything here runs: sizing and recording are
// outside the timed window.
// GLIDEPATH: what the game creates, by type, per 30 s (the KINDS line): render targets and
// depth buffers, textures a shader writes (UAV), plain textures (streamed or sampled), buffers
enum { RK_TARGET, RK_UAVTEX, RK_TEX, RK_BUF, RK_COUNT };
static const char* RK_NAME[RK_COUNT] = { "render targets/depth", "UAV textures", "plain textures", "buffers" };
static volatile LONG   g_rk[RK_COUNT];
static volatile LONG64 g_rkBytes[RK_COUNT];
static volatile LONG   g_rkMips;      // plain textures with a mip chain (what texture streaming makes)
static volatile LONG   g_rkBig;       // plain textures 2048 or wider
static void CountKind(const D3D12_RESOURCE_DESC* rd, UINT64 bytes)
{
    int r;
    if (rd->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) r = RK_BUF;
    else if (rd->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) r = RK_TARGET;
    else if (rd->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) r = RK_UAVTEX;
    else
    {
        r = RK_TEX;
        if (rd->MipLevels != 1) InterlockedIncrement(&g_rkMips);
        if (rd->Width >= 2048) InterlockedIncrement(&g_rkBig);
    }
    InterlockedIncrement(&g_rk[r]);
    InterlockedAdd64(&g_rkBytes[r], (LONG64)bytes);
}

// GLIDEPATH 0.6.9: [Diagnostics] CreateCallers = 1 - who in the game asks for the GPU resources of a burst frame.
// Past the frame's first 120 creates, every 4th one records its call stack (the game exe's frames only, as
// offsets, up to 10); identical chains are counted together, and a HITCH line is followed by a CALLERS line
// with the most common chains. Off by default: a stack capture costs a few microseconds per create.
static const int CC_DEPTH = 10, CC_SLOTS = 64;
struct CcEntry { DWORD key; LONG n; DWORD rva[CC_DEPTH]; };
static CcEntry        g_cc[CC_SLOTS];
static SRWLOCK        g_ccLock = SRWLOCK_INIT;
static volatile LONG  g_ccFrameCreates, g_ccSampled, g_ccOverflow;
static int            g_ccOn = -1;
static ULONG_PTR      g_exeLo, g_exeHi;
static void CcNote()
{
    if (g_ccOn < 0)
    {
        g_ccOn = GetPrivateProfileIntA("Diagnostics", "CreateCallers", 0, g_files.iniPath) ? 1 : 0;
        BYTE* b = (BYTE*)GetModuleHandleW(NULL);
        IMAGE_DOS_HEADER* dh = (IMAGE_DOS_HEADER*)b;
        IMAGE_NT_HEADERS* nh = (IMAGE_NT_HEADERS*)(b + dh->e_lfanew);
        g_exeLo = (ULONG_PTR)b; g_exeHi = g_exeLo + nh->OptionalHeader.SizeOfImage;
    }
    if (!g_ccOn) return;
    LONG c = InterlockedIncrement(&g_ccFrameCreates);
    if (c <= 120 || (c & 3)) return;
    void* fr[48]; USHORT n = RtlCaptureStackBackTrace(1, 48, fr, NULL);
    DWORD rva[CC_DEPTH] = {}; int k = 0;
    for (USHORT i = 0; i < n && k < CC_DEPTH; ++i)
    {
        ULONG_PTR a = (ULONG_PTR)fr[i];
        if (a >= g_exeLo && a < g_exeHi) rva[k++] = (DWORD)(a - g_exeLo);
    }
    if (!k) return;
    DWORD key = 2166136261u; for (int i = 0; i < k; ++i) key = (key ^ rva[i]) * 16777619u;
    InterlockedIncrement(&g_ccSampled);
    AcquireSRWLockExclusive(&g_ccLock);
    int idx = -1;
    for (int i = 0; i < CC_SLOTS; ++i) if (!g_cc[i].n || g_cc[i].key == key) { idx = i; break; }
    if (idx < 0) ++g_ccOverflow;
    else { if (!g_cc[idx].n) { g_cc[idx].key = key; memcpy(g_cc[idx].rva, rva, sizeof(rva)); } ++g_cc[idx].n; }
    ReleaseSRWLockExclusive(&g_ccLock);
}
// at each frame end: the CALLERS text when reporting, and a reset for the next frame
static void CcFrame(bool report, char* out, size_t n)
{
    out[0] = 0;
    if (g_ccOn != 1) return;
    AcquireSRWLockExclusive(&g_ccLock);
    if (report && g_ccSampled)
    {
        int p = _snprintf_s(out, n, _TRUNCATE, "CALLERS of the frame's creates past the first 120 (every 4th sampled: %ld, %ld other chains):",
                            g_ccSampled, g_ccOverflow);
        bool used[CC_SLOTS] = {};
        for (int r = 0; r < 6 && p > 0 && (size_t)p < n; ++r)
        {
            int best = -1;
            for (int i = 0; i < CC_SLOTS && g_cc[i].n; ++i) if (!used[i] && (best < 0 || g_cc[i].n > g_cc[best].n)) best = i;
            if (best < 0) break;
            used[best] = true;
            int q = _snprintf_s(out + p, n - p, _TRUNCATE, " | %ld x", g_cc[best].n); if (q < 0) break; p += q;
            for (int j = 0; j < CC_DEPTH && g_cc[best].rva[j]; ++j)
            { q = _snprintf_s(out + p, n - p, _TRUNCATE, "%s0x%X", j ? "<" : " exe+", g_cc[best].rva[j]); if (q < 0) break; p += q; }
        }
    }
    memset(g_cc, 0, sizeof(g_cc)); g_ccOverflow = 0;
    ReleaseSRWLockExclusive(&g_ccLock);
    InterlockedExchange(&g_ccFrameCreates, 0); InterlockedExchange(&g_ccSampled, 0);
}

// GLIDEPATH 0.7.0 (diagnostic): [Diagnostics] PlacedCreates = 1 - why the render graph keeps making placed resources.
// Every placed create is sorted: a description (size, format, flags) never seen before; a known description at a heap
// offset it never had (the frame's memory layout moved); or the same description at the same heap and offset again
// (made before and let go - "repeat", split by how many frames ago). A HITCH line is followed by a PLACED line with
// the frame's counts and its most common descriptions; the STATS block gets the 30 s totals. Measurement only.
struct PlDesc { UINT64 key; void* heap; UINT64 off; LONG lastFrame; UINT64 w; UINT h; UINT16 d, mips; UINT fmt, flags; BYTE dim; };
struct PlFull { UINT64 key; LONG lastFrame; };
struct PlHeap { void* h; LONG first; };
struct PlGroup { UINT64 key; LONG n[5]; UINT64 w; UINT h; UINT fmt, flags; BYTE dim; };
enum { PL_NEW, PL_MOVED, PL_REP2, PL_REP60, PL_REPOLD, PL_N };
static const char* const PL_NAME[PL_N] = { "new", "moved", "repeat<=2f", "repeat<=60f", "repeat>60f" };
static const int PL_DESCS = 1 << 16, PL_FULLS = 1 << 20, PL_HEAPS = 4096, PL_GROUPS = 64;
static int           g_plOn = -1;
static SRWLOCK       g_plLock = SRWLOCK_INIT;
static PlDesc*       g_plDesc;
static PlFull*       g_plFull;
static PlHeap        g_plHeap[PL_HEAPS];
static PlGroup       g_plGrp[PL_GROUPS];
static LONG          g_plFrame = 1, g_plGrpOver, g_plSameHeap, g_plNewHeaps, g_plInNewHeap;
static LONG          g_plCnt[2][PL_N], g_plWin[2][PL_N], g_plWinSameHeap, g_plWinNewHeaps, g_plWinInNewHeap;
static UINT64 PlMix(UINT64 h, UINT64 v) { h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2); return h * 0xFF51AFD7ED558CCDull; }
static void PlNote(ID3D12Heap* heap, UINT64 off, const D3D12_RESOURCE_DESC* rd)
{
    if (g_plOn < 0)
    {
        g_plOn = GetPrivateProfileIntA("Diagnostics", "PlacedCreates", 0, g_files.iniPath) ? 1 : 0;
        if (g_plOn)
        {
            g_plDesc = (PlDesc*)VirtualAlloc(NULL, sizeof(PlDesc) * PL_DESCS, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            g_plFull = (PlFull*)VirtualAlloc(NULL, sizeof(PlFull) * PL_FULLS, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!g_plDesc || !g_plFull) g_plOn = 0;
            Log("PLACED CREATES: %s - each placed create is sorted into new / moved / repeat", g_plOn ? "on" : "FAILED (no memory)");
        }
    }
    if (g_plOn != 1 || !rd) return;
    UINT64 k = PlMix(PlMix(PlMix(PlMix(PlMix(0, rd->Dimension), rd->Width), ((UINT64)rd->Height << 32) | rd->DepthOrArraySize),
                           ((UINT64)rd->MipLevels << 32) | rd->Format), ((UINT64)rd->Flags << 32) | (rd->SampleDesc.Count << 8) | rd->Layout);
    if (!k) k = 1;
    UINT64 fk = PlMix(PlMix(k, (UINT64)heap), off); if (!fk) fk = 1;
    int buf = rd->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 0 : 1;
    AcquireSRWLockExclusive(&g_plLock);
    LONG fr = g_plFrame;
    // heap first seen
    bool newHeap = false;
    for (UINT i = (UINT)(((UINT64)heap >> 4) * 2654435761u) % PL_HEAPS, n = 0; n < 64; ++n, i = (i + 1) % PL_HEAPS)
    {
        if (g_plHeap[i].h == heap) { newHeap = g_plHeap[i].first >= fr - 1; break; }
        if (!g_plHeap[i].h) { g_plHeap[i].h = heap; g_plHeap[i].first = fr; newHeap = true; ++g_plNewHeaps; ++g_plWinNewHeaps; break; }
    }
    if (newHeap) { ++g_plInNewHeap; ++g_plWinInNewHeap; }
    // the description
    PlDesc* d = NULL; bool descSeen = false;
    for (UINT i = (UINT)(k % PL_DESCS), n = 0; n < 256; ++n, i = (i + 1) % PL_DESCS)
    {
        if (g_plDesc[i].key == k) { d = &g_plDesc[i]; descSeen = true; break; }
        if (!g_plDesc[i].key) { d = &g_plDesc[i]; break; }
    }
    // the exact placement
    PlFull* f = NULL; bool fullSeen = false;
    for (UINT i = (UINT)(fk % PL_FULLS), n = 0; n < 256; ++n, i = (i + 1) % PL_FULLS)
    {
        if (g_plFull[i].key == fk) { f = &g_plFull[i]; fullSeen = true; break; }
        if (!g_plFull[i].key) { f = &g_plFull[i]; break; }
    }
    int cls;
    if (fullSeen) { LONG age = fr - f->lastFrame; cls = age <= 2 ? PL_REP2 : age <= 60 ? PL_REP60 : PL_REPOLD; }
    else if (descSeen) { cls = PL_MOVED; if (d->heap == heap) { ++g_plSameHeap; ++g_plWinSameHeap; } }
    else cls = PL_NEW;
    if (d)
    {
        if (!descSeen) { d->key = k; d->w = rd->Width; d->h = rd->Height; d->d = rd->DepthOrArraySize; d->mips = rd->MipLevels; d->fmt = rd->Format; d->flags = rd->Flags; d->dim = (BYTE)rd->Dimension; }
        d->heap = heap; d->off = off; d->lastFrame = fr;
    }
    if (f) { f->key = fk; f->lastFrame = fr; }
    ++g_plCnt[buf][cls]; ++g_plWin[buf][cls];
    int gi = -1;
    for (int i = 0; i < PL_GROUPS; ++i) if (!g_plGrp[i].key || g_plGrp[i].key == k) { gi = i; break; }
    if (gi < 0) ++g_plGrpOver;
    else
    {
        PlGroup& g = g_plGrp[gi];
        if (!g.key) { g.key = k; g.w = rd->Width; g.h = rd->Height; g.fmt = rd->Format; g.flags = rd->Flags; g.dim = (BYTE)rd->Dimension; }
        ++g.n[cls];
    }
    ReleaseSRWLockExclusive(&g_plLock);
}
static int PlCounts(char* out, size_t n, LONG (*c)[PL_N])
{
    int p = 0;
    for (int b = 0; b < 2; ++b)
    {
        int q = _snprintf_s(out + p, n - p, _TRUNCATE, "%s%s", b ? " | textures" : "buffers", ""); if (q < 0) return p; p += q;
        for (int k = 0; k < PL_N; ++k) { q = _snprintf_s(out + p, n - p, _TRUNCATE, " %s %ld", PL_NAME[k], c[b][k]); if (q < 0) return p; p += q; }
    }
    return p;
}
static void PlFrame(bool report, char* out, size_t n)
{
    out[0] = 0;
    if (g_plOn != 1) return;
    AcquireSRWLockExclusive(&g_plLock);
    LONG tot = 0; for (int b = 0; b < 2; ++b) for (int k = 0; k < PL_N; ++k) tot += g_plCnt[b][k];
    if (report && tot)
    {
        int p = _snprintf_s(out, n, _TRUNCATE, "PLACED %ld: ", tot);
        p += PlCounts(out + p, n - p, g_plCnt);
        int q = _snprintf_s(out + p, n - p, _TRUNCATE, " | moved within the same heap %ld | heaps first seen %ld, creates in heaps new this or last frame %ld | top:",
                            g_plSameHeap, g_plNewHeaps, g_plInNewHeap);
        if (q > 0) p += q;
        bool used[PL_GROUPS] = {};
        for (int r = 0; r < 8 && p > 0 && (size_t)p < n; ++r)
        {
            int best = -1; LONG bn = 0;
            for (int i = 0; i < PL_GROUPS && g_plGrp[i].key; ++i)
            {
                LONG s = 0; for (int k = 0; k < PL_N; ++k) s += g_plGrp[i].n[k];
                if (!used[i] && s > bn) { best = i; bn = s; }
            }
            if (best < 0) break;
            used[best] = true;
            const PlGroup& g = g_plGrp[best];
            if (g.dim == D3D12_RESOURCE_DIMENSION_BUFFER)
                q = _snprintf_s(out + p, n - p, _TRUNCATE, " %ld x buffer %llu B flags 0x%X", bn, (unsigned long long)g.w, g.flags);
            else
                q = _snprintf_s(out + p, n - p, _TRUNCATE, " %ld x tex%d %llux%u fmt %u flags 0x%X", bn, g.dim - 1, (unsigned long long)g.w, g.h, g.fmt, g.flags);
            if (q < 0) break; p += q;
            q = _snprintf_s(out + p, n - p, _TRUNCATE, " (%ld/%ld/%ld/%ld/%ld);", g.n[0], g.n[1], g.n[2], g.n[3], g.n[4]);
            if (q < 0) break; p += q;
        }
        if (g_plGrpOver) _snprintf_s(out + p, n - p, _TRUNCATE, " %ld in other descriptions", g_plGrpOver);
    }
    memset(g_plCnt, 0, sizeof(g_plCnt)); memset(g_plGrp, 0, sizeof(g_plGrp));
    g_plGrpOver = g_plSameHeap = g_plNewHeaps = g_plInNewHeap = 0;
    ++g_plFrame;
    ReleaseSRWLockExclusive(&g_plLock);
}
static void PlWindow(char* out, size_t n)
{
    out[0] = 0;
    if (g_plOn != 1) return;
    AcquireSRWLockExclusive(&g_plLock);
    int p = PlCounts(out, n, g_plWin);
    _snprintf_s(out + p, n - p, _TRUNCATE, " | moved within the same heap %ld | heaps first seen %ld, creates in new heaps %ld",
                g_plWinSameHeap, g_plWinNewHeaps, g_plWinInNewHeap);
    memset(g_plWin, 0, sizeof(g_plWin)); g_plWinSameHeap = g_plWinNewHeaps = g_plWinInNewHeap = 0;
    ReleaseSRWLockExclusive(&g_plLock);
}

static void Finish(const CallScope& s, Kind k, HRESULT hr, UINT64 bytes,
                   const D3D12_HEAP_PROPERTIES* hp, UINT32 heapFlags,
                   const D3D12_RESOURCE_DESC* rd, UINT32 count)
{
    LONGLONG t1 = Now();
    LONGLONG dur = t1 - s.t0, wait = t_waitTicks - s.w0;
    --t_inCreate;
    if (hr == DXGI_ERROR_DEVICE_REMOVED) CrashSeen(hr);   // the report now: a program can quit on this before the watcher looks

    Cat c = CatOf(k);
    InterlockedIncrement(&g_frame.count[c]);
    InterlockedAdd64(&g_frame.createTicks, dur);
    InterlockedAdd64(&g_frame.waitTicks, wait);
    if (SUCCEEDED(hr) && (c == C_COMMITTED || c == C_HEAP || c == C_SUB))
        InterlockedAdd64(&g_frame.bytes, (LONG64)bytes);
    if (SUCCEEDED(hr) && rd && (c == C_COMMITTED || c == C_SUB || c == C_PLACED)) CountKind(rd, bytes);
    if (SUCCEEDED(hr) && rd && (c == C_COMMITTED || c == C_SUB || c == C_PLACED))
    {
        if (rd->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            InterlockedIncrement(&g_frame.kBuf); InterlockedAdd64(&g_frame.kBufBytes, (LONG64)bytes);
            if (t_createState & D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)
            { InterlockedIncrement(&g_frame.kAs); InterlockedAdd64(&g_frame.kAsBytes, (LONG64)bytes); }
        }
        else { InterlockedIncrement(&g_frame.kTex); InterlockedAdd64(&g_frame.kTexBytes, (LONG64)bytes); }
        CcNote();
    }
    t_createState = 0;
    ThreadSlot& ts = g_slots[s.slot];
    InterlockedAdd64(&ts.createTicks, dur);
    InterlockedAdd64(&ts.waitTicks, wait);
    InterlockedIncrement(&ts.creates);

    if (g_cfg.logging >= 3 && g_ring)
    {
        LONG64 idx;
        Event* e = RingClaim(idx);
        e->qpc = s.t0; e->dur = dur; e->wait = wait; e->extra = 0;
        e->bytes = bytes; e->tid = ts.tid; e->slot = s.slot; e->kind = k; e->hr = hr;
        e->heapType = hp ? (unsigned short)hp->Type : 0;
        e->heapFlags = heapFlags; e->count = count;
        if (rd)
        {
            e->dim = (unsigned short)rd->Dimension; e->width = rd->Width; e->height = rd->Height;
            e->depth = rd->DepthOrArraySize; e->mips = rd->MipLevels; e->format = rd->Format;
            e->resFlags = rd->Flags;
        }
        else { e->dim = 0; e->width = 0; e->height = 0; e->depth = 0; e->mips = 0; e->format = 0; e->resFlags = 0; }
        RingPublish(e, idx);
    }
}

#define DESC(rd1) ((const D3D12_RESOURCE_DESC*)(rd1))   // DESC1 extends DESC; the prefix is the same

typedef HRESULT (STDMETHODCALLTYPE* PFN_CCR)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
    const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCR1)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
    const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*,
    ID3D12ProtectedResourceSession*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCR2)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
    const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*,
    ID3D12ProtectedResourceSession*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCR3)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
    const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*,
    ID3D12ProtectedResourceSession*, UINT32, const DXGI_FORMAT*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CH)(ID3D12Device*, const D3D12_HEAP_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CH1)(ID3D12Device*, const D3D12_HEAP_DESC*,
    ID3D12ProtectedResourceSession*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CPR)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*,
    D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CPR1)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1*,
    D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CPR2)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1*,
    D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*, UINT32, const DXGI_FORMAT*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CRR)(ID3D12Device*, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
    const D3D12_CLEAR_VALUE*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CRR1)(ID3D12Device*, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
    const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CRR2)(ID3D12Device*, const D3D12_RESOURCE_DESC*, D3D12_BARRIER_LAYOUT,
    const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, UINT32, const DXGI_FORMAT*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_RES)(ID3D12Device*, UINT, ID3D12Pageable* const*);
typedef HRESULT (STDMETHODCALLTYPE* PFN_ENQ)(ID3D12Device*, D3D12_RESIDENCY_FLAGS, UINT,
    ID3D12Pageable* const*, ID3D12Fence*, UINT64);
typedef HRESULT (STDMETHODCALLTYPE* PFN_SRP)(ID3D12Device*, UINT, ID3D12Pageable* const*, const D3D12_RESIDENCY_PRIORITY*);

static PFN_CCR  o_CCR;  static PFN_CCR1 o_CCR1; static PFN_CCR2 o_CCR2; static PFN_CCR3 o_CCR3;
static PFN_CH   o_CH;   static PFN_CH1  o_CH1;
static PFN_CPR  o_CPR;  static PFN_CPR1 o_CPR1; static PFN_CPR2 o_CPR2;
static PFN_CRR  o_CRR;  static PFN_CRR1 o_CRR1; static PFN_CRR2 o_CRR2;
static PFN_RES  o_MakeResident, o_Evict;
static PFN_ENQ  o_Enqueue;

// GLIDEPATH: the hitch recorder (sampler.cpp; [Diagnostics] HitchRecorder, off by default)
void SamplerSetLog(void (*fn)(const char*, ...));
void SamplerInit(const char* ini, const char* dir);
void ExcLogInit(const char* ini, const char* dir, void (*log)(const char*, ...));   // GLIDEPATH 0.7.2: excelog.cpp
void SamplerOnHitch(LONGLONG frameEnd, LONGLONG frameTicks, double atMs);
void SamplerNoteFrameThread();
// GLIDEPATH 0.6: timer resolution, AutoCap's refresh rate, the session recorder (pacing.cpp)
void OverlaySetLog(void (*fn)(const char*, ...));   // overlay.cpp: the in-game stats panel ([Overlay])
void OverlayInit(const char* ini);
bool OverlayWanted();
void OverlayOnFrame(double ms, int hitchCause);      // -1 = not a hitch
void OverlayOnPresent(IDXGISwapChain* sc);
void OverlayNoteQueue(ID3D12CommandQueue* q);
void OverlayDeviceLost();
void PacingSetLog(void (*fn)(const char*, ...));
void PacingInit(const char* ini, const char* dir, int timerResolution, int frameTimes);
void PacingOnFrame(double ms, bool fixOn, bool limited);
void PacingMark();
void PacingWindowLows(char* out, size_t n);
void PacingTick(bool autoCapWanted);
void PacingBenchInit(const char* ini, const char* dir, int seconds);   // GLIDEPATH 0.6.2: benchmark runs
void LatencyInit(const char* ini, void (*log)(const char*, ...));    // latency.cpp (0.6.2): [FrameRate] LowLatency
bool LatencyWanted();
void LatencyNoteQueue(ID3D12CommandQueue* q);
void LatencyAfterPresent(IDXGISwapChain* sc);
void PrefetchSetLog(void (*fn)(const char*, ...));                    // prefetch.cpp (0.6.2)
bool PrefetchInit(const char* ini, const char* dir);
void PrefetchNoteRead(HANDLE h, ULONG length, LARGE_INTEGER* offset);
void PrefetchNoteClose(HANDLE h);
void DisplayCacheInit(const char* ini, void (*log)(const char*, ...), bool (*hook)(void*, void*, void**));   // displaycache.cpp (0.6.8)
void DisplayCacheStatsLog();
void DeviceIoInit(const char* ini, void (*log)(const char*, ...), bool (*hook)(void*, void*, void**));   // deviceio.cpp (0.6.8)
void FuncTimerInit(const char* ini, void (*log)(const char*, ...), bool (*hook)(void*, void*, void**));   // functimer.cpp (0.7.2)
void W3RtInit(const char* ini, const char* dir, void (*log)(const char*, ...), bool (*hook)(void*, void*, void**));   // w3rt.cpp (0.7.2)
void W3ProxInit(const char* ini, void (*log)(const char*, ...), bool (*hook)(void*, void*, void**));   // w3prox.cpp (0.7.2)
void DeviceIoStatsLog();
void DriverHeapInit(const char* ini, void (*log)(const char*, ...), bool (*hook)(void*, void*, void**));   // driverheap.cpp (0.6.8)
void MonoGcInit(const char* ini, void (*log)(const char*, ...), bool (*hook)(void*, void*, void**));   // mono.cpp (0.6.9)
void LoaderConsoleDump();   // mono.cpp: B1CSharpLoader's console text into our log at exit
void GpuListOpsDevice(ID3D12Device* dev, bool (*patch)(void**, int, void*, void**));   // gpudiag.cpp: [Diagnostics] GpuListOps
void AsBatchDevice(ID3D12Device* dev, bool (*patch)(void**, int, void*, void**), void (*log)(const char*, ...), const char* ini);   // asbatch.cpp: [Fix] BatchAccelBuilds
void LevelStreamInit(const char* ini, void (*log)(const char*, ...), bool (*hook)(void*, void*, void**));   // levelstream.cpp (0.6.9)
void PreloadInit(const char* ini, const char* dir, void (*log)(const char*, ...));   // preload.cpp (0.7.2)
void PreloadExit();   // preload.cpp (0.7.4): saves the list when the game ends
// rtpso.cpp (0.7.4): ray tracing pipelines recorded, preloaded and held
void    RtPsoInit(const char* ini, const char* dir, void (*log)(const char*, ...));
void    RtDeviceReady(ID3D12Device* dev, HRESULT (STDMETHODCALLTYPE* oCSO)(ID3D12Device*, const D3D12_STATE_OBJECT_DESC*, REFIID, void**),
                      HRESULT (STDMETHODCALLTYPE* oATSO)(ID3D12Device*, const D3D12_STATE_OBJECT_DESC*, ID3D12StateObject*, REFIID, void**));
HRESULT RtCreate(ID3D12Device* d, const D3D12_STATE_OBJECT_DESC* desc, ID3D12StateObject* parent, REFIID riid, void** pp,
                 HRESULT (STDMETHODCALLTYPE* oCSO)(ID3D12Device*, const D3D12_STATE_OBJECT_DESC*, REFIID, void**),
                 HRESULT (STDMETHODCALLTYPE* oATSO)(ID3D12Device*, const D3D12_STATE_OBJECT_DESC*, ID3D12StateObject*, REFIID, void**));
void    RtExit();
void GpuDiagSubmitScope(int d);                       // GLIDEPATH 0.6.9: gpudiag.cpp, [Diagnostics] DriverCallLog scopes
void GpuDiagRtPsoScope(int d);
void GpuDiagExpectBytes(UINT64 b);
void GpuDiagRtPso(const char* call, LONGLONG t0, LONGLONG t1, UINT subobjects, bool hasParent, long hr);
void GpuDiagInit(const char* ini, void (*log)(const char*, ...), bool (*hook)(void*, void*, void**));      // gpudiag.cpp (0.6.9)
void BenchInit(const char* ini, void (*log)(const char*, ...));   // GLIDEPATH 0.6.9: bench.cpp, [Benchmark] Summary / FrameDumpSeconds
void BenchFrame(double ms, double atMs);
void BenchPresent(IDXGISwapChain* sc);
void BenchNoteDirectQueue(ID3D12CommandQueue* q);
void BenchExit();
bool GpuTimeWanted();
void GpuTimeExecute(ID3D12CommandQueue* q, D3D12_COMMAND_LIST_TYPE type, int idx, UINT n, ID3D12CommandList* const* lists,
                    void (STDMETHODCALLTYPE* orig)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*));
void GpuDiagFrame();
bool GpHookCode(void* target, void* detour, void** orig);
int  PacingBenchToggle();
void PacingBenchState(int* on, double* sec, int* limit, int* justSaved);
void PacingNoteWindow(HWND w);
int  PacingAutoFps();
void UeConSetLog(void (*fn)(const char*, ...));   // uecon.cpp (experimental)
void UeConInit(const char* ini);
void InputSetLog(void (*fn)(const char*, ...));   // input.cpp: controller recorder/replayer (test automation)
void InputInit(const char* ini, const char* dir);
void InputOnFrame(double frameMs, long creates);

// ----------------------------------------------------------------------------
// Pipelines and command allocators: timed and counted, never changed. A
// pipeline the driver has to compile can take tens of ms on whichever thread
// asks for it, so a hitch line that shows one points at shaders rather than
// memory. Command allocators hold GPU memory the engine may never give back
// (Oblivion Remastered's engine keeps every one it ever made); the running
// count per queue type shows whether this one does too.
// ----------------------------------------------------------------------------
typedef HRESULT (STDMETHODCALLTYPE* PFN_CGPS)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCPS)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CPS)(ID3D12Device*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CPL)(ID3D12Device*, const void*, SIZE_T, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCA)(ID3D12Device*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CRS)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
static PFN_CGPS o_CGPS; static PFN_CCPS o_CCPS; static PFN_CPS o_CPS;
static PFN_CPL  o_CPL;  static PFN_CCA  o_CCA;  static PFN_CRS o_CRS;
typedef HRESULT (STDMETHODCALLTYPE* PFN_CSO)(ID3D12Device*, const D3D12_STATE_OBJECT_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_ATSO)(ID3D12Device*, const D3D12_STATE_OBJECT_DESC*, ID3D12StateObject*, REFIID, void**);
static PFN_CSO o_CSO; static PFN_ATSO o_ATSO;

// GLIDEPATH: the pipeline recorder and preloader (pso.cpp)
void    PsoSetLog(void (*fn)(const char*, ...));
void    PsoInit(const char* ini, const char* dir);
void    PsoDeviceReady(ID3D12Device* dev, PFN_CPS oCPS, PFN_CRS oCRS);
void    PsoGameQueueReady();
void    PsoDeviceCreateBegin();   // pso.cpp (0.7.2): no preload build overlaps a device creation
void    PsoDeviceCreateEnd();
HRESULT PsoCreateStream(ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** pp, PFN_CPS orig);
HRESULT PsoCreateRootSignature(ID3D12Device* d, UINT node, const void* blob, SIZE_T len, REFIID riid, void** pp, PFN_CRS orig);
bool    PsoIsProxy(const void* p);
ID3D12Pageable* PsoRealPageable(ID3D12Pageable* p);
void    PsoHookPipelineLibrary(void* libObj);

struct PsoAcc
{
    volatile LONG   frameCount;       // this frame
    volatile LONG64 frameTicks;
    volatile LONG64 frameLongest;
    volatile LONG   libraries;        // the session
    volatile LONG   allocators[8];    // the session, by D3D12_COMMAND_LIST_TYPE
    // GLIDEPATH 0.6.9: ray tracing pipelines (CreateStateObject / AddToStateObject)
    volatile LONG   rtCount;          // this frame
    volatile LONG64 rtTicks;
    volatile LONG64 rtLongest;
    volatile LONG   rtSession, rtSlowSession, rtBlockedSession;   // the session: made, 30 ms+, 30 ms+ on a normal-priority thread
    volatile LONG64 rtSessionTicks;
    // GLIDEPATH 0.6.9: ray tracing acceleration structures (BLAS / TLAS / compaction postbuild info)
    volatile LONG   blasFrame, tlasFrame, rtPostFrame;
    volatile LONG   blasSession, tlasSession, rtPostSession;
};
static PsoAcc g_pso;

// GLIDEPATH 0.6.8: a pipeline the calling thread had to wait for (30 ms or more) gets its own line: which call,
// which thread, and for stream calls the stream's size (a compute pipeline's is a few dozen bytes, a graphics one's
// several hundred). Wukong's worst gameplay hitch was one CreatePipelineState on the RHI thread, stuck ~230 ms in
// the driver's shader cache while a worker compiled a ray tracing pipeline.
static void PsoSlow(LONGLONG t0, const char* call, SIZE_T streamBytes)
{
    double ms = Ms(Now() - t0);
    if (ms < 30.0 || g_cfg.logging < 2) return;
    static volatile LONG n; if (InterlockedIncrement(&n) > 2000) return;   // 0.7.2: was 200 (Metal Eden's cold start alone filled it)
    char name[64] = ""; PWSTR w = NULL;
    if (p_GetThreadDescription && SUCCEEDED(p_GetThreadDescription(GetCurrentThread(), &w)) && w)
    { WideCharToMultiByte(CP_UTF8, 0, w, -1, name, sizeof(name), NULL, NULL); LocalFree(w); }
    // 0.7.2: "ended at" is the hitch log's clock (HITCH .. at N ms), so slow builds line up with hitches
    double at = Ms(Now() - g_qpc0);
    if (streamBytes) Log("PIPELINE: %s kept %s (thread %lu) waiting %.1f ms - no stand-in | stream %zu bytes | ended at %.1f ms", call, name[0] ? name : "a thread", GetCurrentThreadId(), ms, streamBytes, at);
    else Log("PIPELINE: %s kept %s (thread %lu) waiting %.1f ms - no stand-in | ended at %.1f ms", call, name[0] ? name : "a thread", GetCurrentThreadId(), ms, at);
}

// GLIDEPATH 0.7.2: every pipeline build of 2 ms or more (start, end, thread, background or not) in a ring, and the
// builds still running in a small table, so each hitch report can say which builds overlapped the frame and how
// soon before the frame ended the nearest one finished. A frame that ends right after a background build ends is
// the engine waiting for that build (Unreal's "Waited for PSO creation"), which a stand-in could cover.
struct GpPsoSpan { LONGLONG t0, t1; DWORD tid; char kind; bool background; };
static const int PSO_SPANS = 8192, PSO_LIVE = 128;
static GpPsoSpan g_psoSpans[PSO_SPANS];
static volatile LONG64 g_psoSpanN;
static volatile LONG g_psoLiveTid[PSO_LIVE];
static volatile LONG64 g_psoLiveT0[PSO_LIVE];
static volatile LONG g_psoLiveInfo[PSO_LIVE];   // kind | background << 8
struct PsoTrack
{
    LONGLONG t0; int slot = -1; char kind; bool bg;
    PsoTrack(LONGLONG t, char k) : t0(t), kind(k)
    {
        bg = GetThreadPriority(GetCurrentThread()) < THREAD_PRIORITY_NORMAL;
        DWORD tid = GetCurrentThreadId();
        for (int n = 0, i = (int)((tid >> 2) % PSO_LIVE); n < PSO_LIVE; ++n, i = (i + 1) % PSO_LIVE)
            if (InterlockedCompareExchange(&g_psoLiveTid[i], (LONG)tid, 0) == 0)
            {
                g_psoLiveInfo[i] = (LONG)(BYTE)k | (bg ? 0x100 : 0);
                InterlockedExchange64(&g_psoLiveT0[i], t);
                slot = i; break;
            }
    }
    ~PsoTrack()
    {
        LONGLONG t1 = Now();
        if (slot >= 0) { InterlockedExchange64(&g_psoLiveT0[slot], 0); InterlockedExchange(&g_psoLiveTid[slot], 0); }
        if (t1 - t0 < g_qpcFreq / 500) return;   // under 2 ms
        LONG64 n = InterlockedIncrement64(&g_psoSpanN) - 1;
        GpPsoSpan& s = g_psoSpans[n % PSO_SPANS];
        s.t1 = 0; s.tid = GetCurrentThreadId(); s.kind = kind; s.background = bg; s.t0 = t0;
        InterlockedExchange64(&s.t1, t1);   // written last: a reader skips a span whose t1 is 0 or before t0
        static volatile LONG told;
        if (!InterlockedExchange(&told, 1))
            Log("SHADERS: build timing on - first build of 2 ms or more took %.1f ms (%s thread); hitch reports list the builds that overlap each frame",
                Ms(t1 - t0), bg ? "a background" : "a normal-priority");
    }
};
// sampler.cpp: the builds that overlap [from, to] - finished ones, then the ones still running (t1 = 0)
int GpPsoSpansIn(LONGLONG from, LONGLONG to, GpPsoSpan* out, int max)
{
    int got = 0;
    LONG64 last = g_psoSpanN, first = last > PSO_SPANS ? last - PSO_SPANS : 0;
    for (LONG64 i = last - 1; i >= first && got < max; --i)
    {
        GpPsoSpan s = g_psoSpans[i % PSO_SPANS];
        if (!s.t1 || s.t1 < s.t0) continue;
        if (s.t1 < from) { if (s.t1 < from - g_qpcFreq * 10) break; continue; }   // spans end in about the order they're written
        if (s.t0 > to) continue;
        out[got++] = s;
    }
    for (int i = 0; i < PSO_LIVE && got < max; ++i)
    {
        DWORD tid = (DWORD)g_psoLiveTid[i]; LONGLONG t0 = g_psoLiveT0[i]; LONG info = g_psoLiveInfo[i];
        if (!tid || !t0 || t0 > to || to - t0 < g_qpcFreq / 500) continue;
        out[got++] = { t0, 0, tid, (char)(info & 0xFF), (info & 0x100) != 0 };
    }
    return got;
}
// GLIDEPATH 0.6.9: a ray tracing pipeline (state object) - timed per frame for HITCH lines. Unreal makes most
// on its below-normal Background Workers (no frame waits); one made on a normal-priority thread for 30 ms or
// more gets its own line, like PsoSlow.
static void RtDone(LONGLONG t0, const char* call)
{
    LONGLONG d = Now() - t0;
    InterlockedIncrement(&g_pso.rtCount);
    InterlockedAdd64(&g_pso.rtTicks, d);
    for (LONG64 m = g_pso.rtLongest; d > m; m = g_pso.rtLongest)
        if (InterlockedCompareExchange64(&g_pso.rtLongest, d, m) == m) break;
    InterlockedIncrement(&g_pso.rtSession);
    InterlockedAdd64(&g_pso.rtSessionTicks, d);
    double ms = Ms(d);
    if (ms < 30.0) return;
    InterlockedIncrement(&g_pso.rtSlowSession);
    if (GetThreadPriority(GetCurrentThread()) < THREAD_PRIORITY_NORMAL) return;
    InterlockedIncrement(&g_pso.rtBlockedSession);
    if (g_cfg.logging < 2) return;
    static volatile LONG n; if (InterlockedIncrement(&n) > 100) return;
    char name[64] = ""; PWSTR w = NULL;
    if (p_GetThreadDescription && SUCCEEDED(p_GetThreadDescription(GetCurrentThread(), &w)) && w)
    { WideCharToMultiByte(CP_UTF8, 0, w, -1, name, sizeof(name), NULL, NULL); LocalFree(w); }
    Log("RAYTRACING: %s kept %s (thread %lu) waiting %.1f ms", call, name[0] ? name : "a thread", GetCurrentThreadId(), ms);
}
static void PsoDone(LONGLONG t0)
{
    LONGLONG d = Now() - t0;
    InterlockedIncrement(&g_pso.frameCount);
    InterlockedAdd64(&g_pso.frameTicks, d);
    for (LONG64 m = g_pso.frameLongest; d > m; m = g_pso.frameLongest)
        if (InterlockedCompareExchange64(&g_pso.frameLongest, d, m) == m) break;
}
// GLIDEPATH: [Shaders] ClassicCalls - pipelines made with CreateGraphicsPipelineState /
// CreateComputePipelineState (RE Engine compute/classic calls, Wild Hearts, etc.) are
// rewritten as the same pipeline in stream form and go through PsoCreateStream, so they are
// recorded, preloaded, held and scouted like CreatePipelineState ones.
template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE T, typename I> struct alignas(void*) GpSub { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; I inner; };
struct GpStream
{
    alignas(void*) BYTE buf[1024]; size_t n = 0; bool ok = true;
    template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE T, typename I> void Add(const I& v)
    {
        GpSub<T, I> s; s.type = T; s.inner = v;
        if (n + sizeof(s) > sizeof(buf)) { ok = false; return; }
        memcpy(buf + n, &s, sizeof(s)); n += sizeof(s);
    }
};
static int g_classicCalls = -1;
static bool ClassicCalls()
{
    if (g_classicCalls < 0) g_classicCalls = GetPrivateProfileIntA("Shaders", "ClassicCalls", 1, g_files.iniPath) ? 1 : 0;
    return g_classicCalls == 1 && o_CPS;
}
static HRESULT STDMETHODCALLTYPE h_CGPS(ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp)
{
    LONGLONG t0 = Now();
    PsoTrack trk(t0, 'G');   // 0.7.2: for the hitch reports
    HRESULT hr;
    if (desc && ClassicCalls())
    {
        GpStream s;
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE>(desc->pRootSignature);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS>(desc->VS);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS>(desc->PS);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS>(desc->DS);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS>(desc->HS);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS>(desc->GS);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT>(desc->StreamOutput);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND>(desc->BlendState);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK>(desc->SampleMask);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER>(desc->RasterizerState);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL>(desc->DepthStencilState);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT>(desc->InputLayout);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE>(desc->IBStripCutValue);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY>(desc->PrimitiveTopologyType);
        D3D12_RT_FORMAT_ARRAY rt = {}; rt.NumRenderTargets = desc->NumRenderTargets;
        for (int i = 0; i < 8; ++i) rt.RTFormats[i] = desc->RTVFormats[i];
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS>(rt);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT>(desc->DSVFormat);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC>(desc->SampleDesc);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK>(desc->NodeMask);
        if (desc->CachedPSO.pCachedBlob && desc->CachedPSO.CachedBlobSizeInBytes)
            s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO>(desc->CachedPSO);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS>(desc->Flags);
        D3D12_PIPELINE_STATE_STREAM_DESC sd = { s.n, s.buf };
        hr = s.ok ? PsoCreateStream(d, &sd, riid, pp, o_CPS) : o_CGPS(d, desc, riid, pp);
        if (FAILED(hr) && hr != DXGI_ERROR_DEVICE_REMOVED && s.ok)
        {
            static volatile LONG warned; if (!InterlockedExchange(&warned, 1)) Log("SHADERS: a graphics pipeline in stream form failed (0x%08lX) - made the game's way", (unsigned long)hr);
            hr = o_CGPS(d, desc, riid, pp);
        }
    }
    else hr = o_CGPS(d, desc, riid, pp);
    PsoDone(t0);
    PsoSlow(t0, "CreateGraphicsPipelineState", 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CCPS(ID3D12Device* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp)
{
    LONGLONG t0 = Now();
    PsoTrack trk(t0, 'C');   // 0.7.2: for the hitch reports
    HRESULT hr;
    if (desc && ClassicCalls())
    {
        GpStream s;
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE>(desc->pRootSignature);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS>(desc->CS);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK>(desc->NodeMask);
        if (desc->CachedPSO.pCachedBlob && desc->CachedPSO.CachedBlobSizeInBytes)
            s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO>(desc->CachedPSO);
        s.Add<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS>(desc->Flags);
        D3D12_PIPELINE_STATE_STREAM_DESC sd = { s.n, s.buf };
        hr = s.ok ? PsoCreateStream(d, &sd, riid, pp, o_CPS) : o_CCPS(d, desc, riid, pp);
        if (FAILED(hr) && hr != DXGI_ERROR_DEVICE_REMOVED && s.ok)
        {
            static volatile LONG warned; if (!InterlockedExchange(&warned, 1)) Log("SHADERS: a compute pipeline in stream form failed (0x%08lX) - made the game's way", (unsigned long)hr);
            hr = o_CCPS(d, desc, riid, pp);
        }
    }
    else hr = o_CCPS(d, desc, riid, pp);
    PsoDone(t0);
    PsoSlow(t0, "CreateComputePipelineState", 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CPS(ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** pp)
{
    LONGLONG t0 = Now();
    PsoTrack trk(t0, 'S');   // 0.7.2: for the hitch reports
    HRESULT hr = PsoCreateStream(d, desc, riid, pp, o_CPS);   // GLIDEPATH: recorded, or served from the preload
    PsoDone(t0);
    PsoSlow(t0, "CreatePipelineState", desc ? desc->SizeInBytes : 0);
    return hr;
}
static inline void SplitPinRtWorker()
{
    if (!g_splitOtherMask) return;
    static thread_local bool pinned = false;
    if (pinned) return;
    if (GetThreadPriority(GetCurrentThread()) < THREAD_PRIORITY_NORMAL)
    {
        SetThreadAffinityMask(GetCurrentThread(), g_splitOtherMask);
        pinned = true;
    }
}
static HRESULT STDMETHODCALLTYPE h_CSO(ID3D12Device* d, const D3D12_STATE_OBJECT_DESC* desc, REFIID riid, void** pp)
{
    SplitPinRtWorker();
    LONGLONG t0 = Now();
    PsoTrack trk(t0, 'R');   // 0.7.2: for the hitch reports
    GpuDiagRtPsoScope(+1);
    HRESULT hr = RtCreate(d, desc, NULL, riid, pp, o_CSO, o_ATSO);   // 0.7.4: recorded, or served from the preload
    GpuDiagRtPsoScope(-1);
    RtDone(t0, "CreateStateObject");
    GpuDiagRtPso("CreateStateObject", t0, Now(), desc ? desc->NumSubobjects : 0, false, (long)hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_ATSO(ID3D12Device* d, const D3D12_STATE_OBJECT_DESC* desc, ID3D12StateObject* parent, REFIID riid, void** pp)
{
    SplitPinRtWorker();
    LONGLONG t0 = Now();
    PsoTrack trk(t0, 'R');   // 0.7.2: for the hitch reports
    GpuDiagRtPsoScope(+1);
    HRESULT hr = RtCreate(d, desc, parent, riid, pp, o_CSO, o_ATSO);
    GpuDiagRtPsoScope(-1);
    RtDone(t0, "AddToStateObject");
    GpuDiagRtPso("AddToStateObject", t0, Now(), desc ? desc->NumSubobjects : 0, parent != NULL, (long)hr);
    return hr;
}
// GLIDEPATH 0.6.9: hook ID3D12GraphicsCommandList4::BuildRaytracingAccelerationStructure and
// EmitRaytracingAccelerationStructurePostbuildInfo to measure BLAS/TLAS bursts & compaction readbacks.
typedef void (STDMETHODCALLTYPE* PFN_BuildRTAS)(ID3D12GraphicsCommandList4*, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC*, UINT, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*);
typedef void (STDMETHODCALLTYPE* PFN_EmitRTASInfo)(ID3D12GraphicsCommandList4*, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*, UINT, const D3D12_GPU_VIRTUAL_ADDRESS*);
static const int MAX_RTAS_HOOKS = 4;
static void*            s_rtBuildT[MAX_RTAS_HOOKS]; static PFN_BuildRTAS    o_rtBuild[MAX_RTAS_HOOKS]; static int s_nRtBuild = 0;
static void*            s_rtEmitT[MAX_RTAS_HOOKS];  static PFN_EmitRTASInfo o_rtEmit[MAX_RTAS_HOOKS];  static int s_nRtEmit  = 0;
static bool             g_dxrAsHooked = false;

static inline void CountBuildRTAS(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* desc, UINT numPost)
{
    if (desc)
    {
        if (desc->Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL)
        { InterlockedIncrement(&g_pso.blasFrame); InterlockedIncrement(&g_pso.blasSession); }
        else if (desc->Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL)
        { InterlockedIncrement(&g_pso.tlasFrame); InterlockedIncrement(&g_pso.tlasSession); }
    }
    if (numPost)
    { InterlockedAdd(&g_pso.rtPostFrame, (LONG)numPost); InterlockedAdd(&g_pso.rtPostSession, (LONG)numPost); }
}
template <int I> static void STDMETHODCALLTYPE h_BuildRTAS(ID3D12GraphicsCommandList4* cl, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* desc, UINT numPost, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* postDescs)
{
    CountBuildRTAS(desc, numPost);
    o_rtBuild[I](cl, desc, numPost, postDescs);
}
template <int I> static void STDMETHODCALLTYPE h_EmitRTASInfo(ID3D12GraphicsCommandList4* cl, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* desc, UINT numSrc, const D3D12_GPU_VIRTUAL_ADDRESS* srcAddrs)
{
    LONG n = numSrc ? (LONG)numSrc : 1;
    InterlockedAdd(&g_pso.rtPostFrame, n);
    InterlockedAdd(&g_pso.rtPostSession, n);
    o_rtEmit[I](cl, desc, numSrc, srcAddrs);
}
static void* const DET_BUILD_RTAS[MAX_RTAS_HOOKS] = { (void*)h_BuildRTAS<0>, (void*)h_BuildRTAS<1>, (void*)h_BuildRTAS<2>, (void*)h_BuildRTAS<3> };
static void* const DET_EMIT_RTAS[MAX_RTAS_HOOKS]  = { (void*)h_EmitRTASInfo<0>, (void*)h_EmitRTASInfo<1>, (void*)h_EmitRTASInfo<2>, (void*)h_EmitRTASInfo<3> };

static void HookDxrAccel(ID3D12Device* dev)
{
    auto tryList = [&](ID3D12GraphicsCommandList* l)
    {
        ID3D12GraphicsCommandList4* l4 = NULL;
        if (FAILED(l->QueryInterface(IID_PPV_ARGS(&l4))) || !l4) return;
        void** vt = *(void***)l4;
        void* bT = vt[VT_L_BuildRaytracingAS];
        void* eT = vt[VT_L_EmitRaytracingASInfo];
        if (bT && s_nRtBuild < MAX_RTAS_HOOKS)
        {
            bool seen = false;
            for (int i = 0; i < s_nRtBuild; ++i) if (s_rtBuildT[i] == bT) seen = true;
            if (!seen && GpHookCode(bT, DET_BUILD_RTAS[s_nRtBuild], (void**)&o_rtBuild[s_nRtBuild]))
                s_rtBuildT[s_nRtBuild++] = bT;
        }
        if (eT && s_nRtEmit < MAX_RTAS_HOOKS)
        {
            bool seen = false;
            for (int i = 0; i < s_nRtEmit; ++i) if (s_rtEmitT[i] == eT) seen = true;
            if (!seen && GpHookCode(eT, DET_EMIT_RTAS[s_nRtEmit], (void**)&o_rtEmit[s_nRtEmit]))
                s_rtEmitT[s_nRtEmit++] = eT;
        }
        l4->Release();
    };
    D3D12_COMMAND_LIST_TYPE types[2] = { D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE };
    for (auto t : types)
    {
        ID3D12CommandAllocator* al = NULL; ID3D12GraphicsCommandList* l = NULL;
        if (SUCCEEDED(dev->CreateCommandAllocator(t, IID_PPV_ARGS(&al))) &&
            SUCCEEDED(dev->CreateCommandList(0, t, al, NULL, IID_PPV_ARGS(&l))) && l)
        { tryList(l); l->Close(); }
        if (l) l->Release();
        if (al) al->Release();
    }
    ID3D12Device4* dev4 = NULL;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev4))) && dev4)
    {
        for (auto t : types)
        {
            ID3D12GraphicsCommandList* l = NULL;
            if (SUCCEEDED(dev4->CreateCommandList1(0, t, D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(&l))) && l)
            { tryList(l); l->Release(); }
        }
        dev4->Release();
    }
    g_dxrAsHooked = s_nRtBuild > 0 || s_nRtEmit > 0;
    if (g_dxrAsHooked)
        Log("RAYTRACING: hooked acceleration structure builds (%d build, %d postbuild-info code hooks)", s_nRtBuild, s_nRtEmit);
}
static HRESULT STDMETHODCALLTYPE h_CRS(ID3D12Device* d, UINT node, const void* blob, SIZE_T len, REFIID riid, void** pp)
{
    return PsoCreateRootSignature(d, node, blob, len, riid, pp, o_CRS);   // GLIDEPATH
}
static HRESULT STDMETHODCALLTYPE h_CPL(ID3D12Device* d, const void* blob, SIZE_T size, REFIID riid, void** pp)
{
    HRESULT hr = o_CPL(d, blob, size, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp) PsoHookPipelineLibrary(*pp);
    if (InterlockedIncrement(&g_pso.libraries) == 1)
        Log("PIPELINES: the game made a pipeline library (%llu KB from its cache, 0x%08lX) - pipelines loaded from it aren't timed",
            (unsigned long long)(size >> 10), (unsigned long)hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CCA(ID3D12Device* d, D3D12_COMMAND_LIST_TYPE type, REFIID riid, void** pp)
{
    HRESULT hr = o_CCA(d, type, riid, pp);
    if (SUCCEEDED(hr) && (unsigned)type < 8) InterlockedIncrement(&g_pso.allocators[type]);
    return hr;
}

// ----------------------------------------------------------------------------
// Graphics memory: the game's adapter (by the device's LUID) reports how much
// memory the game uses on the card and in system RAM, against the budget
// Windows gives it. Past the card's budget Windows moves allocations out to
// system RAM, where the GPU reaches them more slowly. The pools grow only with
// room under the budget and hand empty blocks back near it (SubGrow,
// SubGiveBack). The adapter is opened on the pools' grow thread, never inside
// one of the game's calls, and holds no reference to the device.
// ----------------------------------------------------------------------------
typedef HRESULT (WINAPI* PFN_CreateDXGIFactory2)(UINT, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_QueryVideoMemoryInfo)(IDXGIAdapter3*, UINT, DXGI_MEMORY_SEGMENT_GROUP, DXGI_QUERY_VIDEO_MEMORY_INFO*);
static PFN_QueryVideoMemoryInfo o_QueryVideoMemoryInfo = NULL;
static LUID g_adapterLuid;
static volatile LONG g_adapterKnown = 0;   // 1 once PatchDevice has the LUID
static IDXGIAdapter3* volatile g_adapter = NULL;
static char g_cardName[192];               // "name, N MB": the texture pool's memory is per card

// On the grow thread only.
static void OpenAdapter()
{
    static bool tried = false;
    if (g_adapter || tried || !g_adapterKnown) return;
    tried = true;
    PFN_CreateDXGIFactory2 pCreate = (PFN_CreateDXGIFactory2)GetProcAddress(LoadLibraryA("dxgi.dll"), "CreateDXGIFactory2");
    IDXGIFactory4* fac = NULL;
    IDXGIAdapter3* a = NULL;
    if (pCreate && SUCCEEDED(pCreate(0, IID_PPV_ARGS(&fac))))
    {
        if (SUCCEEDED(fac->EnumAdapterByLuid(g_adapterLuid, IID_PPV_ARGS(&a))))
        {
            DXGI_ADAPTER_DESC2 d = {};
            a->GetDesc2(&d);
            // The driver's version as Windows lists it; NVIDIA's own number is its last five digits (32.0.15.6614 = 566.14)
            char drv[64] = "driver version n/a";
            LARGE_INTEGER v = {};
            if (SUCCEEDED(a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v)))
            {
                unsigned p3 = HIWORD(v.LowPart), p4 = LOWORD(v.LowPart);
                int n = _snprintf_s(drv, sizeof(drv), _TRUNCATE, "driver %u.%u.%u.%u", HIWORD(v.HighPart), LOWORD(v.HighPart), p3, p4);
                if (d.VendorId == 0x10DE && n > 0)
                    _snprintf_s(drv + n, sizeof(drv) - n, _TRUNCATE, " (NVIDIA %u.%02u)", (p3 % 10) * 100 + p4 / 100, p4 % 100);
            }
            Log("graphics memory: %ls, %llu MB on the card | %s", d.Description, (unsigned long long)(d.DedicatedVideoMemory >> 20), drv);
            _snprintf_s(g_cardName, sizeof(g_cardName), _TRUNCATE, "%ls, %llu MB", d.Description, (unsigned long long)(d.DedicatedVideoMemory >> 20));
            g_adapter = a;
            if (g_cfg.adjustVramReport) HookAdapterVram(a);
        }
        fac->Release();
    }
    if (!g_adapter) Log("graphics memory: the game's adapter could not be opened - no VRAM numbers, pools grow to their caps");
}

// The card's memory (local) or system RAM's share (non-local); false until the
// adapter is open. A /DSUB_BUDGET_TEST_MB build pretends the card's budget is
// that size, to see the budget rules work in the test app.
static bool MemoryInfo(bool local, DXGI_QUERY_VIDEO_MEMORY_INFO& m)
{
    IDXGIAdapter3* a = g_adapter;
    DXGI_MEMORY_SEGMENT_GROUP seg = local ? DXGI_MEMORY_SEGMENT_GROUP_LOCAL : DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL;
    HRESULT hr = !a ? E_FAIL : (o_QueryVideoMemoryInfo ? o_QueryVideoMemoryInfo(a, 0, seg, &m) : a->QueryVideoMemoryInfo(0, seg, &m));
    if (FAILED(hr))
        return false;
#ifdef SUB_BUDGET_TEST_MB
    if (local) m.Budget = (UINT64)SUB_BUDGET_TEST_MB << 20;
#endif
    return true;
}

static void VramText(char* out, size_t n)
{
    DXGI_QUERY_VIDEO_MEMORY_INFO card = {}, sys = {};
    if (!MemoryInfo(true, card)) { _snprintf_s(out, n, _TRUNCATE, "VRAM n/a"); return; }
    MemoryInfo(false, sys);
    _snprintf_s(out, n, _TRUNCATE, "VRAM %.0f of %.0f MB budget%s, %.0f MB in system RAM",
                card.CurrentUsage / 1048576.0, card.Budget / 1048576.0, card.CurrentUsage > card.Budget ? " (OVER)" : "",
                sys.CurrentUsage / 1048576.0);
}

// ----------------------------------------------------------------------------
// Suballocation: 64 KB pages in large heaps, one bitmap per heap, first fit.
// Three pools, one per heap type the game makes small committed resources
// in: DEFAULT (GPU-only: textures and buffers), UPLOAD and READBACK (CPU-
// visible: buffers only, the only kind D3D12 allows there). Each pool stops
// growing at its cap and falls back to committed. A grower thread keeps a
// block's worth of free space in every pool so a burst never waits for a new
// heap (0.2.0 added blocks mid-pass, at ~4 ms each); a pool that still runs
// dry makes one itself, outside the lock.
//
// The pools' heaps hold the device, so they must not outlive the game's use
// of it: after a device-removed error the game destroys everything and makes
// a new device, and while anything still holds the old one D3D12 hands that
// broken device back. So each queue the game makes carries a watcher, and
// when the last one on the pools' device is destroyed (a reset, or the game
// closing) the pools let go of their heaps ("retire"). A block that still has
// pooled resources in it keeps its bookkeeping until the last one goes (D3D12
// keeps the heap alive for them meanwhile). The next resource the game
// creates on a device with live queues moves the pools there.
// ----------------------------------------------------------------------------
static const UINT64 SUB_PAGE = 65536;
static const int SUB_MAX_BLOCKS = 256;
struct SubPool;
struct SubBlock
{
    SubPool*    pool;
    ID3D12Heap* heap;        // null once retired
    UINT64*     bits;        // 1 = page in use
    UINT        pages, freePages;
    bool        retired;     // out of its pool; deleted when its last page is freed
    // Residency priority (h_SetResidencyPriority): D3D12 sets it per heap, so a block's is the highest any of its
    // resources has - the game's own value where it set one, NORMAL where it didn't - and it comes back down
    // as they are lowered or freed. Up to 8 distinct values are counted; a 9th or later counts at its highest.
    UINT        residents;                    // pooled resources in it
    struct { UINT prio, count; } prios[8];    // the priorities the game set on residents, and how many each
    UINT        overflowMax;                  // the highest of any further values, until the block empties
    UINT        applied;                      // what the heap is set to (0: never set - D3D12's default, NORMAL)
    UINT        bump;                         // GLIDEPATH, ZEROED pool: pages handed out so far; only pages from here on are still zero
    LONGLONG    emptySince;                   // GLIDEPATH 0.4.4: when the block last became empty (0: in use)
};
// GLIDEPATH: ZEROED - for games that ask for zero-filled memory (no CREATE_NOT_ZEROED; RE Engine
// does, for most of its resources). Its blocks are made zero-filled and only hand out pages never
// used before (SubBlock::bump), so every resource gets zeroed memory as it asked; a block that is
// used up and empty goes back to Windows (SubGiveBack) and a fresh one is made ahead of need.
enum PoolId { POOL_DEFAULT, POOL_UPLOAD, POOL_READBACK, POOL_ZEROED, POOL_ZEROED_SM, POOL_ZUPLOAD, POOL_ZREADBACK, POOL_SYSBUF, POOL_COUNT };
static bool SubIsZeroed(const SubPool* p);   // below, once g_sub exists
// A block's pages its pool can still hand out: free ones, or for ZEROED only never-used ones.
static UINT SubBlockAvail(const SubBlock* b);
struct SubPool
{
    const char*      name;
    D3D12_HEAP_TYPE  type;
    D3D12_HEAP_FLAGS heapFlags;
    D3D12_CPU_PAGE_PROPERTY cpuPage;   // CUSTOM pools only (0.6.9)
    D3D12_MEMORY_POOL       memPool;
    volatile LONG    armed;            // the grower makes blocks ahead of need only once set
    UINT64           blockBytes, maxResource;
    int              maxBlocks, prewarm;
    SubBlock*        blocks[SUB_MAX_BLOCKS];
    volatile LONG    count;
    volatile LONG64  totalPages, freePages;
    SRWLOCK          growLock;   // serializes synchronous SubGrow so bursts never stampede multiple blocks at once
};
// The game's live queues per device, from the queue watchers.
struct DeviceQueues { ID3D12Device* dev; LONG live; };
static const int SUB_MAX_DEVICES = 8;

struct SubState
{
    SRWLOCK        lock = SRWLOCK_INIT;
    SubPool        pools[POOL_COUNT] = {};
    volatile LONG  on = 0;
    // The device the pools are on; null when retired. Not a reference: while
    // set, the pools' heaps or the game's watched queues hold it, and it is
    // cleared (under the lock) before either lets go.
    ID3D12Device*  dev = NULL;
    bool           tierOk = false;
    HANDLE         growEvent = NULL;
    DeviceQueues   devices[SUB_MAX_DEVICES] = {};
    volatile LONG  live = 0, made = 0, fellBack = 0, heapFails = 0, capped = 0;
    volatile LONG  budgetHeld = 0, givenBack = 0;   // growth held at the memory budget; empty blocks handed back
    volatile LONG  priorityMoved = 0;               // residency priorities asked for pooled resources, set on their blocks
    volatile LONG  residencySkipped = 0;            // MakeResident/Evict/Enqueue calls on pooled resources skipped (already resident)
    // per STATS window: the priorities the game asked for pooled resources (minimum, low, normal, high, maximum),
    // for the rest, and how often a block's heap priority changed
    volatile LONG  prioAsked[5] = {}, prioOthers = 0, prioChanged = 0;
    bool           heldLogged = false;                // "not growing" said once per stretch near the budget
};
static SubState g_sub;
static bool SubIsZeroed(const SubPool* p)
{
    return p == &g_sub.pools[POOL_ZEROED] || p == &g_sub.pools[POOL_ZEROED_SM] ||
           p == &g_sub.pools[POOL_ZUPLOAD] || p == &g_sub.pools[POOL_ZREADBACK];
}
static UINT SubBlockAvail(const SubBlock* b) { return SubIsZeroed(b->pool) ? b->pages - b->bump : b->freePages; }

// {7B3E6A51-2C4D-4F88-9A1E-5D2B8C0F4E17}: our tracker's private-data key
static const GUID SUB_TRACKER_GUID = { 0x7b3e6a51, 0x2c4d, 0x4f88, { 0x9a, 0x1e, 0x5d, 0x2b, 0x8c, 0x0f, 0x4e, 0x17 } };

struct SubSlot { SubBlock* block; UINT first, pages; };

// GLIDEPATH: MaxPoolMB = 0 - the GPU pool's cap is a share of the card's memory
// budget (what Windows lets the game use), so it fits the card: RE4 filled a
// fixed 4 GB cap in two minutes on a 24 GB card, and the same 4 GB would
// crowd an 8 GB one. The 90% / 95% budget guard (SubBudgetRoom, SubGiveBack)
// still applies on top of it.
// 0.4.4: one cap for both GPU pools together (DEFAULT two thirds, ZEROED one third) and 30% of
// the budget, down from 40% for DEFAULT plus 20% for ZEROED: players with 8-12 GB cards reported
// VRAM filling up and stutter.
static const double SUB_AUTO_SHARE = 0.30;
static const int    SUB_AUTO_MIN_MB = 1024, SUB_AUTO_MAX_MB = 16384;
// GLIDEPATH 0.6.1: small cards. Below 6 GB of budget (4-6 GB cards) the floor is 512 MB, so the
// pools never take a quarter of the card before the game has loaded anything.
static const int    SUB_SMALL_MIN_MB = 512, SUB_SMALL_BUDGET_MB = 6144;
static char g_autoPoolNote[160] = "";
static char g_smallCardNote[200] = "";

// Windows' video memory budget for the game in MB, 0 when it can't be read.
// [Advanced] TestBudgetMB (testing only, not in the Manager): pool sizing acts as if the card's
// budget were this small, to try the small-card settings on a big card.
static int SubBudgetMB()
{
    OpenAdapter();
    DXGI_QUERY_VIDEO_MEMORY_INFO m = {};
    int budget = MemoryInfo(true, m) && m.Budget ? (int)(m.Budget >> 20) : 0;
    int test = GetPrivateProfileIntA("Advanced", "TestBudgetMB", 0, g_files.iniPath);
    if (test > 0 && (!budget || test < budget)) budget = test;
    return budget;
}

static int SubAutoPoolMB()
{
    int budget = SubBudgetMB();
    if (!budget)
    {
        _snprintf_s(g_autoPoolNote, sizeof(g_autoPoolNote), _TRUNCATE, "the card's budget isn't known - 4096 MB");
        return 4096;
    }
    // Keep 8-12 GB cards conservative (30%); give 16 GB (40%) and 20+ GB (50%) room so DEFAULT
    // doesn't cap out mid-playtime. The 80% / 85% budget guard and 10 s empty-block return still apply.
    double share = budget > 18432 ? 0.50 : budget > 12288 ? 0.40 : SUB_AUTO_SHARE;
    int mb = (int)(budget * share);
    int floorMB = budget < SUB_SMALL_BUDGET_MB ? SUB_SMALL_MIN_MB : SUB_AUTO_MIN_MB;
    if (mb < floorMB) mb = floorMB;
    if (mb > SUB_AUTO_MAX_MB) mb = SUB_AUTO_MAX_MB;
    _snprintf_s(g_autoPoolNote, sizeof(g_autoPoolNote), _TRUNCATE, "%d MB = %.0f%% of a %d MB budget (%d-%d MB)",
                mb, share * 100, budget, floorMB, SUB_AUTO_MAX_MB);
    return mb;
}

static void SubSetupPools()
{
    int totalMaxMB = g_cfg.maxPoolMB ? g_cfg.maxPoolMB : SubAutoPoolMB();   // both GPU pools together
    int defaultMaxMB = g_cfg.subZeroed ? totalMaxMB * 2 / 3 : totalMaxMB;
    // GLIDEPATH 0.5.3: ZEROED uses smaller 32 MB blocks (bump-allocated, never reused until empty):
    // a single long-lived 64 KB buffer in a 128-256 MB block stranded 700+ MB of dead VRAM in RE4.
    // 32 MB still fits every resource up to 16 MB while cutting stranded VRAM 4x-8x and recycling fast.
    // GLIDEPATH 0.6.1: small cards. Under 5 GB of budget (4 GB cards) blocks are at most 128 MB;
    // under 9 GB (8 GB cards and smaller) the blocks made at startup take at most a third of the
    // DEFAULT cap, so the game keeps its memory for loading. Bigger cards keep the settings as set.
    int blockMB = g_cfg.blockMB, prewarm = g_cfg.prewarmBlocks;
    g_smallCardNote[0] = 0;
    if (int budget = SubBudgetMB())
    {
        if (budget < 5120 && blockMB > 128) blockMB = 128;
        if (budget < 9216 && blockMB > 0)
        {
            int most = defaultMaxMB / 3 / blockMB;
            if (most < 1) most = 1;
            if (prewarm > most) prewarm = most;
        }
        if (blockMB != g_cfg.blockMB || prewarm != g_cfg.prewarmBlocks)
            _snprintf_s(g_smallCardNote, sizeof(g_smallCardNote), _TRUNCATE,
                        "setup: small card (%d MB budget): DEFAULT blocks %d MB (BlockMB %d), %d made at startup (PrewarmBlocks %d)",
                        budget, blockMB, g_cfg.blockMB, prewarm, g_cfg.prewarmBlocks);
    }
    int zeroedBlockMB = blockMB < 32 ? blockMB : 32;
    int zeroedSmBlockMB = zeroedBlockMB < 16 ? zeroedBlockMB : 16;
    int zeroedTotalMB = g_cfg.subZeroed ? (totalMaxMB - defaultMaxMB) : 0;
    int zeroedSmMaxMB = zeroedTotalMB ? (zeroedTotalMB / 4 < 64 ? 64 : zeroedTotalMB / 4) : 0;
    if (zeroedSmMaxMB > zeroedTotalMB / 2) zeroedSmMaxMB = zeroedTotalMB / 2;
    int zeroedLgMaxMB = zeroedTotalMB - zeroedSmMaxMB;
    int zReadbackMaxMB = g_cfg.subZeroed ? (g_cfg.maxHostPoolMB / 2 < 128 ? 128 : g_cfg.maxHostPoolMB / 2) : 0;
    struct { const char* name; D3D12_HEAP_TYPE type; D3D12_HEAP_FLAGS flags; int blockMB, maxMB, prewarm; } def[POOL_COUNT] = {
        { "DEFAULT",   D3D12_HEAP_TYPE_DEFAULT,  D3D12_HEAP_FLAG_CREATE_NOT_ZEROED,
          blockMB, defaultMaxMB, prewarm },
        { "UPLOAD",    D3D12_HEAP_TYPE_UPLOAD,   D3D12_HEAP_FLAG_CREATE_NOT_ZEROED | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS,
          g_cfg.hostBlockMB, g_cfg.maxHostPoolMB, 1 },
        { "READBACK",  D3D12_HEAP_TYPE_READBACK, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS,
          g_cfg.hostBlockMB, g_cfg.maxHostPoolMB, 1 },
        // GLIDEPATH: zero-filled GPU blocks split by size class so tiny persistent resources (<= 256 KB)
        // never pin 32 MB streaming texture blocks and strand hundreds of MB of dead VRAM (RE4).
        { "ZEROED",    D3D12_HEAP_TYPE_DEFAULT,  D3D12_HEAP_FLAG_NONE,
          zeroedBlockMB, zeroedLgMaxMB, g_cfg.subZeroed ? 2 : 0 },
        { "ZEROED_SM", D3D12_HEAP_TYPE_DEFAULT,  D3D12_HEAP_FLAG_NONE,
          zeroedSmBlockMB, zeroedSmMaxMB, g_cfg.subZeroed ? 1 : 0 },
        // GLIDEPATH: zero-filled CPU-visible upload and readback buffers (RE4 makes both mid-play)
        { "ZUPLOAD",   D3D12_HEAP_TYPE_UPLOAD,   D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS,
          g_cfg.hostBlockMB, g_cfg.subZeroed ? g_cfg.maxHostPoolMB / 2 : 0, g_cfg.subZeroed ? 1 : 0 },
        { "ZREADBACK", D3D12_HEAP_TYPE_READBACK, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS,
          g_cfg.hostBlockMB, zReadbackMaxMB, g_cfg.subZeroed ? 1 : 0 },
        // GLIDEPATH 0.6.9: buffers in system memory the CPU cannot map (CUSTOM heap, CPU page NOT_AVAILABLE,
        // memory pool L0): Wukong's 32 MB mesh-data pages. No block until the game asks for the first one.
        { "SYSBUF",    D3D12_HEAP_TYPE_CUSTOM,   D3D12_HEAP_FLAG_CREATE_NOT_ZEROED | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS,
          g_cfg.hostBlockMB, g_cfg.subSysBuffers ? g_cfg.maxHostPoolMB : 0, 0 },
    };
    for (int i = 0; i < POOL_COUNT; ++i)
    {
        SubPool& p = g_sub.pools[i];
        p.name = def[i].name; p.type = def[i].type; p.heapFlags = def[i].flags;
        p.blockBytes = (UINT64)def[i].blockMB << 20;
        p.maxBlocks = def[i].maxMB / def[i].blockMB;
        if (p.maxBlocks > SUB_MAX_BLOCKS) p.maxBlocks = SUB_MAX_BLOCKS;
        p.prewarm = def[i].prewarm < p.maxBlocks ? def[i].prewarm : p.maxBlocks;
        // a resource never takes more than half a block, so one never strands most of one
        UINT64 cap = (UINT64)g_cfg.maxResourceKB * 1024;
        p.maxResource = cap < p.blockBytes / 2 ? cap : p.blockBytes / 2;
        p.armed = i != POOL_SYSBUF;
        if (i == POOL_SYSBUF)
        {
            p.cpuPage = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE; p.memPool = D3D12_MEMORY_POOL_L0;
            p.maxResource = cap < p.blockBytes ? cap : p.blockBytes;   // its residents are whole pages: one may fill a block
        }
        if (g_pt.v && !(i == POOL_DEFAULT ? g_pt.v->def : g_pt.v->host)) p.maxBlocks = p.prewarm = 0;   // takes nothing
        if (g_pt.v && g_pt.v->zeroed) p.heapFlags &= ~D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
        if (g_pt.v && g_pt.v->noPrewarm) p.prewarm = 0;
        if (g_pt.v && i == POOL_DEFAULT && g_pt.v->heapOnly)
            p.heapFlags |= g_pt.v->heapOnly == 1 ? D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS : D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    }
}

static volatile LONG64 g_subDead[8];   // ZEROED dead pages per pool, counted by SubGiveBack under the lock (0.4.4)
static double PoolMB(LONG64 pages) { return pages * (double)SUB_PAGE / 1048576.0; }

// One line per pool, for STATS, the toggle and new blocks.
static void SubSummary(char* out, size_t n)
{
    int p = 0; out[0] = 0;
    bool any = false;
    for (int i = 0; i < POOL_COUNT; ++i)
    {
        const SubPool& s = g_sub.pools[i];
        if (!s.count && s.maxBlocks <= 0) continue;
        p += _snprintf_s(out + p, n - p, _TRUNCATE, "%s%s %ld x %llu MB, %.1f MB used",
                         any ? " | " : "", s.name, s.count, s.blockBytes >> 20, PoolMB(s.totalPages - s.freePages));
        if (SubIsZeroed(&s) && s.count) p += _snprintf_s(out + p, n - p, _TRUNCATE, " (%.1f MB of it freed, not reusable yet)", PoolMB(g_subDead[i]));
        any = true;
    }
    UINT64 gpu = 0;
    for (int i = 0; i < POOL_COUNT; ++i)
        if (g_sub.pools[i].type == D3D12_HEAP_TYPE_DEFAULT) gpu += (UINT64)g_sub.pools[i].count * g_sub.pools[i].blockBytes;
    p += _snprintf_s(out + p, n - p, _TRUNCATE, " | GPU pools hold %llu MB of VRAM", (unsigned long long)(gpu >> 20));
}

// The budget rules. A pool grows only if the new block leaves at least 20% of
// the budget free; empty blocks go back above 85% (SubGiveBack). The gap
// keeps a block from being handed back and made again in a loop. The card's
// budget for DEFAULT; system RAM's for UPLOAD and READBACK.
// 0.4.4: 80% / 85% (were 90% / 95%) - the game keeps a fifth of its budget for its own memory.
static const double SUB_GROW_BELOW = 0.80, SUB_GIVE_ABOVE = 0.85;
static bool SubBudgetRoom(const SubPool& p)
{
    DXGI_QUERY_VIDEO_MEMORY_INFO m = {};
    if (!MemoryInfo(p.type == D3D12_HEAP_TYPE_DEFAULT, m) || !m.Budget) return true;   // no numbers: the caps alone
    return m.CurrentUsage + p.blockBytes <= (UINT64)(m.Budget * SUB_GROW_BELOW);
}

// Makes one heap outside the lock, then adds it under the lock - if the pools
// are still on the device it was made on (they may have retired meanwhile).
// ZEROED blocks can't reuse pages the game has freed (they are no longer zero) until the whole
// block is empty. Pages freed but not reusable - the pool's dead space.
static LONG64 SubDeadPages(const SubPool& p)
{
    if (!SubIsZeroed(&p)) return 0;
    LONG64 dead = 0;
    for (LONG i = 0; i < p.count; ++i)
    {
        const SubBlock* b = p.blocks[i];
        LONG64 d = (LONG64)b->bump - (LONG64)(b->pages - b->freePages);
        if (d > 0) dead += d;
    }
    return dead;
}
static SubBlock* SubGrow(SubPool& p, const char* why)
{
    if (SubIsZeroed(&p) && p.count >= 4)
    {
        LONG64 dead = g_subDead[&p - g_sub.pools], total = p.totalPages;
        bool tight = false;
        DXGI_QUERY_VIDEO_MEMORY_INFO m = {};
        if (MemoryInfo(p.type == D3D12_HEAP_TYPE_DEFAULT, m) && m.Budget)
            tight = m.CurrentUsage > (UINT64)(m.Budget * 0.65);
        else
            tight = p.count >= p.maxBlocks / 2;
        static volatile LONG said = 0;
        if (tight && dead * 2 > total)   // over half dead under VRAM pressure - new requests go the game's way until blocks empty
        {
            if (!InterlockedExchange(&said, 1))
                Log2("SUB: %s pool not growing - %.0f of its %.0f MB are freed but not reusable yet; new zero-filled resources are made the normal way",
                     p.name, PoolMB(dead), PoolMB(total));
            return NULL;
        }
        else InterlockedExchange(&said, 0);
    }
    if (!SubBudgetRoom(p))
    {
        InterlockedIncrement(&g_sub.budgetHeld);
        if (!g_sub.heldLogged)
        {
            g_sub.heldLogged = true;
            char vram[160];
            VramText(vram, sizeof(vram));
            Log2("SUB: %s pool not growing - near the memory budget (%s); new resources are made the normal way", p.name, vram);
        }
        return NULL;
    }
    AcquireSRWLockExclusive(&g_sub.lock);
    ID3D12Device* dev = g_sub.dev;
    if (dev) dev->AddRef();   // alive while set (see SubState); held across the unlocked heap creation
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (!o_CH || !dev || p.count >= p.maxBlocks)
    {
        if (dev) dev->Release();
        return NULL;
    }
    D3D12_HEAP_DESC hd = {};
    hd.SizeInBytes = p.blockBytes;
    hd.Properties.Type = p.type;
    if (p.type == D3D12_HEAP_TYPE_CUSTOM) { hd.Properties.CPUPageProperty = p.cpuPage; hd.Properties.MemoryPoolPreference = p.memPool; }
    hd.Flags = p.heapFlags;   // DEFAULT on tier 2: buffers and all textures together
    ID3D12Heap* heap = NULL;
    LONGLONG t0 = Now();
    if (FAILED(o_CH(dev, &hd, IID_PPV_ARGS(&heap))) || !heap)
    {
        dev->Release();
        InterlockedIncrement(&g_sub.heapFails);
        Log("SUB: %s block FAILED to create (%llu MB) - that pool falls back to committed until one fits", p.name, p.blockBytes >> 20);
        return NULL;
    }
    double ms = Ms(Now() - t0);
    {
        static volatile LONG serial[POOL_COUNT];   // a name DRED can report if the GPU faults in a block
        wchar_t nm[64];
        swprintf_s(nm, L"Glidepath %hs block %ld", p.name, InterlockedIncrement(&serial[&p - g_sub.pools]));
        heap->SetName(nm);
    }
    SubBlock* b = new SubBlock();
    b->pool = &p;
    b->heap = heap;
    b->pages = (UINT)(p.blockBytes / SUB_PAGE);
    b->freePages = b->pages;
    b->bits = new UINT64[(b->pages + 63) / 64]();
    AcquireSRWLockExclusive(&g_sub.lock);
    bool room = g_sub.dev == dev && p.count < p.maxBlocks;
    if (room)
    {
        p.blocks[p.count] = b;
        InterlockedIncrement(&p.count);
        InterlockedAdd64(&p.totalPages, b->pages);
        InterlockedAdd64(&p.freePages, b->pages);
    }
    ReleaseSRWLockExclusive(&g_sub.lock);
    // two growers raced past the cap, or the pools retired meanwhile
    if (!room) { heap->Release(); delete[] b->bits; delete b; }
    dev->Release();
    if (!room) return NULL;
    if (why)
        Log2("SUB: %s block %ld added (%s, %.1f ms) | %.0f MB pooled, %.1f MB used", p.name, p.count, why, ms,
            PoolMB(p.totalPages), PoolMB(p.totalPages - p.freePages));
    return b;
}

static int SubFindRun(const SubBlock* b, UINT n)
{
    for (UINT p = 0; p + n <= b->pages; )
    {
        if ((p & 63) == 0 && b->bits[p >> 6] == ~0ull) { p += 64; continue; }
        UINT i = 0;
        while (i < n && !((b->bits[(p + i) >> 6] >> ((p + i) & 63)) & 1)) ++i;
        if (i == n) return (int)p;
        p += i + 1;
    }
    return -1;
}
static void SubMark(SubBlock* b, UINT first, UINT n, bool used)
{
    for (UINT p = first; p < first + n; ++p)
    {
        UINT64 m = 1ull << (p & 63);
        if (used) b->bits[p >> 6] |= m; else b->bits[p >> 6] &= ~m;
    }
}

// On success the slot's heap comes with a reference for the caller (heap),
// so a retirement racing the placement can't free it underneath.
static bool SubAllocFrom(SubPool& p, UINT n, SubSlot& out, ID3D12Heap*& heap)
{
    bool ok = false;
    AcquireSRWLockExclusive(&g_sub.lock);
    for (LONG i = 0; i < p.count && !ok; ++i)
    {
        SubBlock* b = p.blocks[i];
        int r;
        if (SubIsZeroed(&p))   // GLIDEPATH: only never-used pages are still zero
        {
            if (b->pages - b->bump < n) continue;
            r = (int)b->bump;
            b->bump += n;
        }
        else
        {
            if (b->freePages < n) continue;
            r = SubFindRun(b, n);
            if (r < 0) continue;
        }
        SubMark(b, (UINT)r, n, true);
        b->freePages -= n;
        ++b->residents;
        InterlockedAdd64(&p.freePages, -(LONG64)n);
        out.block = b; out.first = (UINT)r; out.pages = n;
        heap = b->heap;
        heap->AddRef();
        ok = true;
    }
    ReleaseSRWLockExclusive(&g_sub.lock);
    return ok;
}

static LONG64 SubTargetFreePages(const SubPool& p)
{
    LONG64 one = (LONG64)(p.blockBytes / SUB_PAGE);
    if (&p == &g_sub.pools[POOL_ZEROED]) return p.maxBlocks >= 16 ? one * 3 : one * 2;
    return one;
}

static bool SubAlloc(SubPool& p, UINT64 bytes, SubSlot& out, ID3D12Heap*& heap)
{
    UINT n = (UINT)((bytes + SUB_PAGE - 1) / SUB_PAGE);
    bool ok = SubAllocFrom(p, n, out, heap);
    if (!ok)
    {
        // Serialize synchronous growth per pool so multiple threads hitting an empty pool
        // mid-burst add ONE block instead of stampeding 8 concurrent CreateHeap calls.
        AcquireSRWLockExclusive(&p.growLock);
        ok = SubAllocFrom(p, n, out, heap);
        if (!ok)
        {
            if (p.count >= p.maxBlocks) { ReleaseSRWLockExclusive(&p.growLock); InterlockedIncrement(&g_sub.capped); return false; }
            ok = SubGrow(p, "ran dry mid-burst") && SubAllocFrom(p, n, out, heap);
        }
        ReleaseSRWLockExclusive(&p.growLock);
    }
    if (p.freePages < SubTargetFreePages(p) && p.count < p.maxBlocks && g_sub.growEvent)
        SetEvent(g_sub.growEvent);   // keep free headroom ahead of the next burst
    return ok;
}
// Under the lock: count one resident's priority in (d = 1) or out (d = -1); 0 = never set.
static void SubPrioCount(SubBlock* b, UINT p, int d)
{
    if (!p) return;
    for (auto& e : b->prios)
        if (e.count && e.prio == p) { e.count += d; return; }
    if (d < 0) return;   // it was counted at overflowMax: stays there until the block empties
    for (auto& e : b->prios)
        if (!e.count) { e.prio = p; e.count = 1; return; }
    if (p > b->overflowMax) b->overflowMax = p;
}
// Under the lock: the priority the block's heap should have.
static UINT SubPrioWanted(const SubBlock* b)
{
    UINT set = 0, top = b->overflowMax;
    for (const auto& e : b->prios)
        if (e.count) { set += e.count; if (e.prio > top) top = e.prio; }
    if (b->residents > set && (UINT)D3D12_RESIDENCY_PRIORITY_NORMAL > top) top = D3D12_RESIDENCY_PRIORITY_NORMAL;
    return top ? top : (UINT)D3D12_RESIDENCY_PRIORITY_NORMAL;
}
static int SubPrioLevel(UINT p)   // 0 minimum .. 4 maximum, for the log
{
    return p < D3D12_RESIDENCY_PRIORITY_LOW ? 0 : p < D3D12_RESIDENCY_PRIORITY_NORMAL ? 1 : p < D3D12_RESIDENCY_PRIORITY_HIGH ? 2
         : p < D3D12_RESIDENCY_PRIORITY_MAXIMUM ? 3 : 4;
}

static void SubFree(const SubSlot& s, UINT prio = 0)
{
    SubBlock* b = s.block;
    AcquireSRWLockExclusive(&g_sub.lock);
    SubMark(b, s.first, s.pages, false);
    b->freePages += s.pages;
    --b->residents;
    SubPrioCount(b, prio, -1);
    if (!b->residents) { memset(b->prios, 0, sizeof(b->prios)); b->overflowMax = 0; }
    // its priority may come down now: the grower thread sets it (no D3D12 call from inside a resource's release)
    bool lower = b->heap && b->applied && SubPrioWanted(b) != b->applied && g_sub.growEvent;
    bool done = b->retired && b->freePages == b->pages;   // a retired block's last resource is gone
    bool zeroed = SubIsZeroed(b->pool);   // GLIDEPATH: used pages aren't zero any more - never handed out again
    if (!b->retired && !zeroed) InterlockedAdd64(&b->pool->freePages, s.pages);
    if (zeroed && !b->retired && !b->residents && g_sub.growEvent) lower = true;   // the grower recycles it
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (lower) SetEvent(g_sub.growEvent);
    if (done) { delete[] b->bits; delete b; }
}

// The pools let go of their device: every heap reference is dropped, and
// blocks still holding pooled resources are kept, retired, until their last
// one goes. Heaps are released outside the lock (the last one may take the
// device with it).
static void SubRetire(const char* why)
{
    ID3D12Heap* heaps[POOL_COUNT * SUB_MAX_BLOCKS];   // 6 KB on the stack
    int count = 0, kept = 0;
    AcquireSRWLockExclusive(&g_sub.lock);
    if (!g_sub.dev) { ReleaseSRWLockExclusive(&g_sub.lock); return; }
    for (SubPool& p : g_sub.pools)
    {
        for (LONG i = 0; i < p.count; ++i)
        {
            SubBlock* b = p.blocks[i];
            heaps[count++] = b->heap;
            b->heap = NULL;
            if (b->freePages == b->pages) { delete[] b->bits; delete b; }
            else { b->retired = true; ++kept; }
            p.blocks[i] = NULL;
        }
        p.count = 0;
        p.totalPages = p.freePages = 0;
    }
    g_sub.dev = NULL;
    ReleaseSRWLockExclusive(&g_sub.lock);
    for (int i = 0; i < count; ++i) heaps[i]->Release();
    Log("SUB: pools retired (%s) - %d heaps let go, %d still in use by the game's resources until they go", why, count, kept);
}

// Moves the retired pools to d, if the game has live queues on it (a device
// it's using, not one it made and dropped). Blocks are made as needed.
static bool SubAdopt(ID3D12Device* d)
{
    AcquireSRWLockExclusive(&g_sub.lock);
    bool ok = false;
    if (!g_sub.dev)
        for (const DeviceQueues& dq : g_sub.devices)
            if (dq.dev == d && dq.live > 0) ok = true;
    if (ok) g_sub.dev = d;
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (ok) Log("SUB: pools moved to the game's new device %p - blocks are made as needed", d);
    return ok;
}

// A queue watcher: held by one of the game's queues as private data, released
// by D3D12 when it destroys the queue. When a device's last watched queue goes
// and the pools are on it, they retire.
// {3C8F2D14-6A9B-4E07-B5C1-8D2E4F6A9B30}
static const GUID QUEUE_WATCH_GUID = { 0x3c8f2d14, 0x6a9b, 0x4e07, { 0xb5, 0xc1, 0x8d, 0x2e, 0x4f, 0x6a, 0x9b, 0x30 } };

static void SubQueueGone(ID3D12Device* dev)
{
    AcquireSRWLockExclusive(&g_sub.lock);
    bool retire = false;
    for (DeviceQueues& dq : g_sub.devices)
        if (dq.dev == dev && dq.live > 0 && --dq.live == 0)
        {
            retire = dev == g_sub.dev;
            dq.dev = NULL;   // the entry is free again
        }
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (retire) SubRetire("the game destroyed its last queue on the device");
}

struct QueueWatch final : IUnknown
{
    volatile LONG ref = 1;
    ID3D12Device* dev;   // not a reference: compared only
    explicit QueueWatch(ID3D12Device* d) : dev(d) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown)) { *pp = this; AddRef(); return S_OK; }
        *pp = NULL; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        LONG r = InterlockedDecrement(&ref);
        if (r == 0)
        {
            SubQueueGone(dev);
            delete this;
        }
        return (ULONG)r;
    }
};

static thread_local bool t_probeQueue = false;   // set while the mod makes its own probe queue: not the game's

// A queue the game just made on dev: count it, and watch for its end.
static void SubWatchQueue(ID3D12Device* dev, ID3D12CommandQueue* q)
{
    AcquireSRWLockExclusive(&g_sub.lock);
    DeviceQueues* slot = NULL;
    for (DeviceQueues& dq : g_sub.devices) if (dq.dev == dev) slot = &dq;
    for (DeviceQueues& dq : g_sub.devices) if (!slot && !dq.dev) slot = &dq;
    if (slot) { slot->dev = dev; ++slot->live; }
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (!slot) { Log("SUB: more than %d devices with queues - this one isn't watched", SUB_MAX_DEVICES); return; }
    QueueWatch* w = new QueueWatch(dev);
    if (SUCCEEDED(q->SetPrivateDataInterface(QUEUE_WATCH_GUID, w))) w->Release();   // the queue holds it now
    else
    {
        delete w;   // never armed; take back its count
        AcquireSRWLockExclusive(&g_sub.lock);
        if (slot->dev == dev && slot->live > 0 && --slot->live == 0) slot->dev = NULL;
        ReleaseSRWLockExclusive(&g_sub.lock);
        Log("SUB: could not watch a queue - the pools stay on its device until the game closes");
    }
}

// Hands back a pool's empty blocks: near the budget (SUB_GIVE_ABOVE), or any
// time the fix is off, when the game's new memory is being made the normal
// way on top of the pools. Heaps are released outside the lock.
static void SubGiveBack(SubPool& p)
{
    bool off = !g_sub.on, tight = false;
    DXGI_QUERY_VIDEO_MEMORY_INFO m = {};
    if (MemoryInfo(p.type == D3D12_HEAP_TYPE_DEFAULT, m) && m.Budget)
        tight = m.CurrentUsage > (UINT64)(m.Budget * SUB_GIVE_ABOVE);
    // GLIDEPATH, ZEROED pool: an empty block with under a quarter of its pages
    // still fresh is recycled any time - the grower makes a fresh one in its place
    bool zeroed = SubIsZeroed(&p);
    // 0.4.4: blocks empty for 10 s go back too, all but one spare - the pools no longer stay at
    // their largest size after a big area
    // Upload pools (system memory) wait a minute and keep half their largest size as spares: on
    // Control Resonant giving one back after 10 s and making it again later cost a 42 ms frame,
    // while system memory is rarely short. Video memory pools keep the 10 s rule.
    bool host = p.type != D3D12_HEAP_TYPE_DEFAULT;
    static volatile LONG peak[POOL_COUNT];
    LONG& pk = (LONG&)peak[&p - g_sub.pools];
    if (p.count > pk) pk = p.count;
    LONGLONG now = Now(), idleTicks = (host ? 60 : 10) * g_qpcFreq;
    int idleOld = 0, emptyNow = 0;
    AcquireSRWLockExclusive(&g_sub.lock);
    for (LONG i = 0; i < p.count; ++i)
    {
        SubBlock* b = p.blocks[i];
        if (b->freePages != b->pages) { b->emptySince = 0; continue; }
        ++emptyNow;
        if (!b->emptySince) b->emptySince = now;
        else if (now - b->emptySince > idleTicks) ++idleOld;
    }
    if (zeroed) InterlockedExchange64(&g_subDead[&p - g_sub.pools], SubDeadPages(p));
    ReleaseSRWLockExclusive(&g_sub.lock);
    LONG64 targetFree = SubTargetFreePages(p);
    int keepEmpty = (&p == &g_sub.pools[POOL_ZEROED]) ? (p.maxBlocks >= 16 ? 3 : 2) : 1;
    if (host && pk / 2 > keepEmpty) keepEmpty = pk / 2;
    int idleGive = (emptyNow > keepEmpty) ? (idleOld < emptyNow - keepEmpty ? idleOld : emptyNow - keepEmpty) : 0;
    if (!off && !tight && !zeroed && !idleGive) return;
    ID3D12Heap* heaps[SUB_MAX_BLOCKS];
    int n = 0, recycled = 0;
    AcquireSRWLockExclusive(&g_sub.lock);
    for (LONG i = 0; i < p.count; )
    {
        SubBlock* b = p.blocks[i];
        if (b->freePages != b->pages) { ++i; continue; }
        bool used = zeroed && b->pages - b->bump < b->pages / 4;
        // Never give back an idle block if doing so would drop freePages below SubTargetFreePages(p),
        // or SubGrowThread would immediately allocate a replacement block on the very next pass.
        LONG64 avail = (LONG64)SubBlockAvail(b);
        bool idle = idleGive > 0 && b->emptySince && now - b->emptySince > idleTicks &&
                    (p.freePages - avail >= targetFree);
        if (!off && !tight && !used && !idle) { ++i; continue; }
        if (idle && !off && !tight) --idleGive;
        if (used && !off && !tight) ++recycled;
        heaps[n++] = b->heap;
        InterlockedAdd64(&p.totalPages, -(LONG64)b->pages);
        InterlockedAdd64(&p.freePages, -(LONG64)SubBlockAvail(b));
        delete[] b->bits; delete b;
        for (LONG k = i; k + 1 < p.count; ++k) p.blocks[k] = p.blocks[k + 1];
        p.blocks[p.count - 1] = NULL;
        InterlockedDecrement(&p.count);
        if (tight && !off) break;   // near the budget: one at a time, a second apart
    }
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (!n) return;
    for (int i = 0; i < n; ++i) heaps[i]->Release();
    if (recycled == n)
    {
        static volatile LONG total[POOL_COUNT];
        LONG t = InterlockedAdd(&total[&p - g_sub.pools], n);
        Log2("SUB: %s recycled %d used-up block%s (%ld so far)", p.name, n, n == 1 ? "" : "s", t);
        return;
    }
    InterlockedAdd(&g_sub.givenBack, n);
    char vram[160];
    VramText(vram, sizeof(vram));
    Log2("SUB: %s gave back %d empty block%s (%llu MB, %s) | %s", p.name, n, n == 1 ? "" : "s",
        (unsigned long long)(n * (p.blockBytes >> 20)), off ? "the fix is off" : tight ? "near the memory budget" : host ? "empty for 60 s" : "empty for 10 s", vram);
}

// Blocks whose wanted priority changed since it was set (resources freed): set
// now. Only blocks the game has set a priority in are ever touched.
static PFN_SRP o_SetResidencyPriority;
static void SubPrioSync()
{
    if (!o_SetResidencyPriority) return;
    ID3D12Pageable* heaps[64];
    D3D12_RESIDENCY_PRIORITY pr[64];
    int n = 0;
    AcquireSRWLockExclusive(&g_sub.lock);
    ID3D12Device* dev = g_sub.dev;
    for (SubPool& p : g_sub.pools)
        for (LONG i = 0; i < p.count && n < 64; ++i)
        {
            SubBlock* b = p.blocks[i];
            UINT want = SubPrioWanted(b);
            if (!b->heap || !b->applied || want == b->applied) continue;
            b->applied = want;
            b->heap->AddRef();
            heaps[n] = b->heap; pr[n++] = (D3D12_RESIDENCY_PRIORITY)want;
        }
    if (dev && n) dev->AddRef();
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (!n) return;
    if (dev) { o_SetResidencyPriority(dev, n, heaps, pr); dev->Release(); }
    for (int i = 0; i < n; ++i) heaps[i]->Release();
    InterlockedAdd(&g_sub.prioChanged, n);
}

static DWORD WINAPI SubGrowThread(LPVOID)
{
    for (;;)
    {
        WaitForSingleObject(g_sub.growEvent, 1000);
        OpenAdapter();
        if (SubBudgetRoom(g_sub.pools[POOL_DEFAULT])) g_sub.heldLogged = false;   // room again: say so next time
        for (int i = 0; i < POOL_COUNT; ++i) SubGiveBack(g_sub.pools[i]);
        SubPrioSync();
        for (int i = 0; i < POOL_COUNT; ++i)
        {
            SubPool& p = g_sub.pools[i];
            while (g_sub.on && g_sub.dev && p.armed && p.count < p.maxBlocks && !(g_pt.v && g_pt.v->noGrower) &&   // dev: not while retired
                   p.freePages < SubTargetFreePages(p))
            {
                AcquireSRWLockExclusive(&p.growLock);
                bool grew = (g_sub.on && g_sub.dev && p.count < p.maxBlocks &&
                             p.freePages < SubTargetFreePages(p))
                            ? (SubGrow(p, "ahead of need") != NULL) : false;
                ReleaseSRWLockExclusive(&p.growLock);
                if (!grew) break;
            }
        }
    }
}

// Held by the placed resource as private data; D3D12 releases it when it
// destroys the resource, and the pages go back to the pool then.
struct SubTracker final : IUnknown
{
    volatile LONG ref = 1;
    SubSlot       slot;
    UINT          priority = 0;   // the residency priority the game set on the resource (0: never)
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown)) { *pp = this; AddRef(); return S_OK; }
        *pp = NULL; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        LONG r = InterlockedDecrement(&ref);
        if (r == 0)
        {
            SubFree(slot, priority);
            InterlockedDecrement(&g_sub.live);
            delete this;
        }
        return (ULONG)r;
    }
};

// The shape the game's stutter is made of (see the header): the pool it
// goes to, or NULL to stay committed. DEFAULT takes buffers and textures
// with no render target or depth flags (placed ones of those need explicit
// initialization the game may not do), and no texture the GPU writes itself
// (UAV) unless [Advanced] SuballocateGpuWrittenTextures: such a texture can be
// compressed, and in reused memory its compression data can be an earlier
// resource's leftovers. GPU-written buffers have no compression data, so they
// are taken. UPLOAD and READBACK take plain buffers.
// GLIDEPATH: why requests stay with the game - counted per reason and logged with
// the SUB line every 30 s, so a game's remaining slow allocations can be told apart
// (RE4: 23-107 per hitch with the pool far from full, 2026-11-30).
// ----------------------------------------------------------------------------
// GLIDEPATH 0.4: pooled render targets ([Fix] SuballocateRenderTargets)
// ----------------------------------------------------------------------------
//  Khazan re-creates ~85 render targets (~1 GB) in one frame when its render
//  size flips, 32-40 ms of it Windows making that memory available
//  (2026-12-01). Placed in the pool's blocks they cost nothing to make, but a
//  placed render target or depth buffer must be initialized before use: each
//  one is queued here and DiscardResource'd on the mod's own queue, which is
//  waited for (once per burst) before the game's next ExecuteCommandLists on
//  any queue goes through - nothing of the game's can touch one earlier.
static volatile LONG g_rtPool = -1;
static thread_local bool t_rtOk = false;   // set by the committed variants that take a resource state (not barrier layouts)
static bool RtPoolOn()
{
    if (g_rtPool < 0)
        InterlockedExchange(&g_rtPool, GetPrivateProfileIntA("Fix", "SuballocateRenderTargets", 0, g_files.iniPath) ? 1 : 0);
    return g_rtPool > 0;
}
struct RtInit { ID3D12Resource* res; D3D12_RESOURCE_STATES state; bool depth; };
static SRWLOCK g_rtLock = SRWLOCK_INIT;
static RtInit  g_rtQueue[4096];
static volatile LONG g_rtQueued, g_rtPooled, g_rtFlushes, g_rtDropped;
static volatile LONG64 g_rtFlushTicks;
static ID3D12CommandQueue* g_rtQ;
static ID3D12Fence* g_rtFence; static HANDLE g_rtEvent; static UINT64 g_rtFenceValue;

static void RtInitQueue(void* object, D3D12_RESOURCE_STATES state, const D3D12_RESOURCE_DESC* rd)
{
    ID3D12Resource* res = NULL;
    if (!object || FAILED(((IUnknown*)object)->QueryInterface(IID_PPV_ARGS(&res))) || !res) return;
    InterlockedIncrement(&g_rtPooled);
    AcquireSRWLockExclusive(&g_rtLock);
    if (g_rtQueued < 4096)
    {
        g_rtQueue[g_rtQueued] = { res, state, (rd->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 };
        InterlockedIncrement(&g_rtQueued);
        res = NULL;
    }
    ReleaseSRWLockExclusive(&g_rtLock);
    if (res) { res->Release(); InterlockedIncrement(&g_rtDropped); }
}

// Called before every ExecuteCommandLists of the game's. What is queued is initialized on the
// queue that is about to run (a DIRECT one): its commands go first on that queue, so nothing
// waits. Another queue submitting before that has finished waits for it (rare); a first
// submission from a queue that can't discard (compute, copy) goes to the mod's own queue
// and is waited for. First version waited every time: 1,426 waits, 2 ms each, in a
// 165 s Khazan session (2026-12-01).
struct RtCtx { ID3D12CommandAllocator* alloc; ID3D12GraphicsCommandList* list; UINT64 value; };
static RtCtx g_rtCtx[16];
static int   g_rtCtxN;
static ID3D12CommandQueue* g_rtLastQueue;   // where the last batch went
static ID3D12CommandQueue* g_rtWaitedQ[8];  // other queues that already GPU-waited on g_rtFenceValue
static int                 g_rtWaitedN;
static thread_local bool t_rtFlushing = false;
static volatile LONG g_rtWaits;
static volatile LONG g_rtInFlight;          // a batch was submitted and hasn't been seen finished yet

static void RtGpuWait(ID3D12CommandQueue* q)
{
    for (int i = 0; i < g_rtWaitedN; ++i) if (g_rtWaitedQ[i] == q) return;
    t_rtFlushing = true;
    HRESULT hr = q->Wait(g_rtFence, g_rtFenceValue);
    t_rtFlushing = false;
    InterlockedIncrement(&g_rtWaits);
    if (SUCCEEDED(hr))
    {
        if (g_rtWaitedN < 8) g_rtWaitedQ[g_rtWaitedN++] = q;
    }
    else
    {   // fallback to CPU wait only if GPU queue Wait is rejected
        g_rtFence->SetEventOnCompletion(g_rtFenceValue, g_rtEvent);
        WaitForSingleObject(g_rtEvent, 5000);
        InterlockedExchange(&g_rtInFlight, 0);
        g_rtWaitedN = 0;
    }
}

static void RtInitFlush(ID3D12CommandQueue* q, bool direct)
{
    if (t_rtFlushing) return;
    AcquireSRWLockExclusive(&g_rtLock);
    LONG n = g_rtQueued;
    // an earlier batch still running on another queue: GPU-wait on this queue (no CPU stall)
    if (g_rtInFlight && g_rtFence)
    {
        if (g_rtFence->GetCompletedValue() >= g_rtFenceValue) { InterlockedExchange(&g_rtInFlight, 0); g_rtWaitedN = 0; }
        else if (g_rtLastQueue != q) RtGpuWait(q);
    }
    if (n > 0)
    {
        LONGLONG t0 = Now();
        ID3D12Device* dev = NULL;
        g_rtQueue[0].res->GetDevice(IID_PPV_ARGS(&dev));
        bool ok = dev != NULL;
        if (ok && !g_rtFence)
        {
            ok = SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_rtFence)));
            if (ok) g_rtEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
        }
        ID3D12CommandQueue* target = q;
        if (ok && !direct)
        {
            if (!g_rtQ)
            {
                D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                t_probeQueue = true;   // the mod's own queue: not counted, not watched
                ok = SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_rtQ)));
                t_probeQueue = false;
                if (ok) g_rtQ->SetName(L"Glidepath render target init");
            }
            target = g_rtQ;
        }
        // a command list whose last run has finished, or a new one
        RtCtx* c = NULL;
        if (ok)
        {
            UINT64 done = g_rtFence->GetCompletedValue();
            for (int i = 0; i < g_rtCtxN && !c; ++i) if (g_rtCtx[i].value <= done) c = &g_rtCtx[i];
            if (c) ok = SUCCEEDED(c->alloc->Reset()) && SUCCEEDED(c->list->Reset(c->alloc, NULL));
            else if (g_rtCtxN < 16)
            {
                c = &g_rtCtx[g_rtCtxN];
                ok = SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&c->alloc))) &&
                     SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, c->alloc, NULL, IID_PPV_ARGS(&c->list)));
                if (ok) ++g_rtCtxN; else c = NULL;
            }
            else
            {   // all sixteen still running: wait for the oldest batch, then reuse it
                int oldest = 0;
                for (int i = 1; i < g_rtCtxN; ++i) if (g_rtCtx[i].value < g_rtCtx[oldest].value) oldest = i;
                g_rtFence->SetEventOnCompletion(g_rtCtx[oldest].value, g_rtEvent);
                WaitForSingleObject(g_rtEvent, 5000);
                c = &g_rtCtx[oldest];
                ok = SUCCEEDED(c->alloc->Reset()) && SUCCEEDED(c->list->Reset(c->alloc, NULL));
            }
        }
        if (ok && c)
        {
            for (LONG i = 0; i < n; ++i)
            {
                RtInit& r = g_rtQueue[i];
                D3D12_RESOURCE_STATES want = r.depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
                D3D12_RESOURCE_BARRIER br = {};
                br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                br.Transition.pResource = r.res; br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                if (r.state != want) { br.Transition.StateBefore = r.state; br.Transition.StateAfter = want; c->list->ResourceBarrier(1, &br); }
                c->list->DiscardResource(r.res, NULL);
                if (r.state != want) { br.Transition.StateBefore = want; br.Transition.StateAfter = r.state; c->list->ResourceBarrier(1, &br); }
            }
            c->list->Close();
            ID3D12CommandList* l = c->list;
            t_rtFlushing = true;                       // these go through the hooks again
            target->ExecuteCommandLists(1, &l);
            target->Signal(g_rtFence, ++g_rtFenceValue);
            t_rtFlushing = false;
            c->value = g_rtFenceValue;
            g_rtLastQueue = target;
            g_rtWaitedN = 0;
            InterlockedExchange(&g_rtInFlight, 1);
            if (target != q) RtGpuWait(q);             // GPU-side sync on the game's queue (no CPU stall)
        }
        else if (!g_rtDropped) Log("RT: couldn't initialize pooled render targets - set SuballocateRenderTargets = 0 if anything looks wrong");
        for (LONG i = 0; i < n; ++i) g_rtQueue[i].res->Release();
        InterlockedExchange(&g_rtQueued, 0);
        if (dev) dev->Release();
        InterlockedIncrement(&g_rtFlushes);
        InterlockedAdd64(&g_rtFlushTicks, Now() - t0);
    }
    ReleaseSRWLockExclusive(&g_rtLock);
}

enum SkipWhy { SK_CLEAR, SK_NODE, SK_HEAPFLAGS, SK_MSAA, SK_RTDS, SK_UAVTEX, SK_HOSTKIND, SK_HEAPTYPE, SK_TOOBIG, SK_INFO, SK_COUNT };
static const char* const SKIP_NAMES[SK_COUNT] = { "render target/depth (clear value)", "multi-GPU node", "heap flags (zeroed etc.)",
    "MSAA", "render target/depth/simultaneous flags", "GPU-written texture", "CPU-visible non-buffer", "custom heap", "too large", "no size info" };
static volatile LONG g_skip[SK_COUNT];
#define SKIP(why) do { InterlockedIncrement(&g_skip[why]); return NULL; } while (0)

static SubPool* SubEligible(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                            const D3D12_RESOURCE_DESC* rd, const D3D12_CLEAR_VALUE* cv, void** pp,
                            UINT64& bytes)
{
    if (!g_sub.on || !g_sub.tierOk || !pp || !hp || !rd) return NULL;
    // GLIDEPATH: [Fix] SuballocateNotResident - strip CREATE_NOT_RESIDENT (0x800) so engines like
    // Northlight can be pooled into Glidepath's already-resident blocks; residency hooks skip pooled resources.
    if (g_cfg.subNotResident) hf &= ~D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT;
    // GLIDEPATH 0.4: [Fix] SuballocateRenderTargets - render targets and depth buffers are
    // placed in the DEFAULT pool too; the mod then does the initialization (DiscardResource)
    // Direct3D asks of a placed one before its first use (RtInit below)
    const D3D12_RESOURCE_FLAGS RTDS = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    bool rt = RtPoolOn() && t_rtOk && hp->Type == D3D12_HEAP_TYPE_DEFAULT && (rd->Flags & RTDS) && rd->SampleDesc.Count == 1 &&
              !(rd->Flags & ~(RTDS | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) &&
              (hf == D3D12_HEAP_FLAG_NONE || hf == D3D12_HEAP_FLAG_CREATE_NOT_ZEROED);
    if (rt) hf = D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;   // the DEFAULT pool: its content is discarded before use anyway
    if (cv && !rt) SKIP(SK_CLEAR);
    if (hp->CreationNodeMask > 1 || hp->VisibleNodeMask > 1) SKIP(SK_NODE);
    // GLIDEPATH: a zero-filled request (no CREATE_NOT_ZEROED) goes to a ZEROED pool - fresh pages only
    bool wantZero = hf == D3D12_HEAP_FLAG_NONE &&
                    (hp->Type == D3D12_HEAP_TYPE_DEFAULT || hp->Type == D3D12_HEAP_TYPE_UPLOAD || hp->Type == D3D12_HEAP_TYPE_READBACK) &&
                    g_cfg.subZeroed;
    if (hf != D3D12_HEAP_FLAG_CREATE_NOT_ZEROED && !wantZero)
    {
        // GLIDEPATH: name each new flag combination once, so the next fix can be aimed
        static volatile LONG seen[8]; static volatile LONG nSeen;
        bool known = false;
        for (LONG i = 0; i < nSeen && i < 8; ++i) if (seen[i] == (LONG)hf) known = true;
        if (!known && nSeen < 8)
        {
            LONG i = InterlockedIncrement(&nSeen) - 1;
            if (i < 8) { seen[i] = (LONG)hf; Log2("SUB: heap flags 0x%X (heap type %d) left with the game - first seen", (unsigned)hf, (int)hp->Type); }
        }
        SKIP(SK_HEAPFLAGS);
    }
    if (rd->SampleDesc.Count != 1 || rd->Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN) SKIP(SK_MSAA);
    if (d != g_sub.dev && !SubAdopt(d)) return NULL;   // pools live on one device at a time
    SubPool* p = NULL;
    // GLIDEPATH 0.6.9: [Fix] SuballocateSystemBuffers. Buffers a game keeps in a CUSTOM heap of system memory the CPU
    // cannot map (CPU page NOT_AVAILABLE, memory pool L0) - Wukong holds mesh data that way in 32 MB pages: 6 made
    // while loading, 1 mid-route whose committed create waited 11-24 ms on the paging fence on the render thread
    // (runs 79-81). They get a pool of their own, its blocks made with the same heap properties ahead of need.
    D3D12_HEAP_TYPE type = hp->Type;
    SubPool& sys = g_sub.pools[POOL_SYSBUF];
    if (type == D3D12_HEAP_TYPE_CUSTOM && sys.maxBlocks > 0 &&
        hp->CPUPageProperty == sys.cpuPage && hp->MemoryPoolPreference == sys.memPool &&
        rd->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && !(rd->Flags & ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
    {
        // (Run 85 tried video memory for them instead - the DEFAULT pool: no gain, builds and rays cost the same.)
        p = &sys;
        if (!InterlockedExchange(&sys.armed, 1))
            Log2("SUB: system-memory buffers in CUSTOM heaps (CPU page %d, pool %d) come from the SYSBUF pool from here on (first: %llu KB, state 0x%X)",
                 (int)hp->CPUPageProperty, (int)hp->MemoryPoolPreference, (unsigned long long)(rd->Width >> 10), (unsigned)t_createState);
    }
    else switch (type)
    {
    case D3D12_HEAP_TYPE_DEFAULT:
        if ((rd->Flags & ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && !rt)
        {
            static volatile LONG seenRtds[8]; static volatile LONG nSeenRtds;
            LONG key = ((LONG)rd->Dimension << 24) | (LONG)(rd->Flags & 0xFFFFFF);
            bool known = false;
            for (LONG i = 0; i < nSeenRtds && i < 8; ++i) if (seenRtds[i] == key) known = true;
            if (!known && nSeenRtds < 8)
            {
                LONG i = InterlockedIncrement(&nSeenRtds) - 1;
                if (i < 8) { seenRtds[i] = key; Log2("SUB: DEFAULT resource flags 0x%X (dim %d) left with the game - first seen", (unsigned)rd->Flags, (int)rd->Dimension); }
            }
            SKIP(SK_RTDS);
        }
        if (!rt && (rd->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && rd->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            !g_cfg.subGpuTextures && !(wantZero && g_cfg.subZeroedUavTex))   // GLIDEPATH: fresh zero pages hold no leftovers
            SKIP(SK_UAVTEX);
        if (g_pt.v && !(g_pt.v->kinds & (rd->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 1 : 2))) return NULL;
        if (g_pt.v && g_pt.v->noUav && (rd->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return NULL;
        p = &g_sub.pools[wantZero ? POOL_ZEROED : POOL_DEFAULT];
        break;
    case D3D12_HEAP_TYPE_UPLOAD:
    case D3D12_HEAP_TYPE_READBACK:
    {
        // Buffers with DENY_SHADER_RESOURCE (0x8) only say no shader reads them, which a CPU-visible
        // buffer never needs: Northlight's UPLOAD streaming bursts and the READBACK buffers it makes
        // during play (each a committed create that waited on the paging queue, up to 12 ms seen)
        D3D12_RESOURCE_FLAGS okHost = D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
        if (rd->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || (rd->Flags & ~okHost))
        {
            static volatile LONG seenHost[8]; static volatile LONG nSeenHost;
            LONG key = ((LONG)hp->Type << 28) | ((LONG)rd->Dimension << 24) | (LONG)(rd->Flags & 0xFFFFFF);
            bool known = false;
            for (LONG i = 0; i < nSeenHost && i < 8; ++i) if (seenHost[i] == key) known = true;
            if (!known && nSeenHost < 8)
            {
                LONG i = InterlockedIncrement(&nSeenHost) - 1;
                if (i < 8) { seenHost[i] = key; Log2("SUB: CPU-visible resource left with the game (heap type %d, dim %d, flags 0x%X) - first seen", (int)hp->Type, (int)rd->Dimension, (unsigned)rd->Flags); }
            }
            SKIP(SK_HOSTKIND);
        }
        p = &g_sub.pools[hp->Type == D3D12_HEAP_TYPE_UPLOAD ? (wantZero ? POOL_ZUPLOAD : POOL_UPLOAD)
                                                            : (wantZero ? POOL_ZREADBACK : POOL_READBACK)];
        break;
    }
    default:
        {   // GLIDEPATH 0.6.9: say what each one is (Wukong run 79: one 32 MB create of this kind waits 11-23 ms on the paging fence mid-route)
            static volatile LONG told;
            if (InterlockedIncrement(&told) <= 60)
                Log2("SUB: heap type %d (CPU page %d, pool %d) flags 0x%X left with the game: dim %d, %llu x %u, mips %u, format %d, resource flags 0x%X, layout %d, state 0x%X, %llu KB, thread %lu",
                     (int)hp->Type, (int)hp->CPUPageProperty, (int)hp->MemoryPoolPreference, (unsigned)hf, (int)rd->Dimension, (unsigned long long)rd->Width, (unsigned)rd->Height,
                     (unsigned)rd->MipLevels, (int)rd->Format, (unsigned)rd->Flags, (int)rd->Layout, (unsigned)t_createState,
                     (unsigned long long)(d->GetResourceAllocationInfo(0, 1, rd).SizeInBytes >> 10), GetCurrentThreadId());
        }
        SKIP(SK_HEAPTYPE);   // CUSTOM, GPU_UPLOAD: left as the game made them
    }
    if (p->maxBlocks <= 0) return NULL;
    D3D12_RESOURCE_ALLOCATION_INFO ai = d->GetResourceAllocationInfo(0, 1, rd);
    if (ai.SizeInBytes == UINT64_MAX || ai.SizeInBytes == 0) SKIP(SK_INFO);
    // Route small zeroed GPU allocations (<= 256 KB) into dedicated 16 MB blocks so tiny persistent
    // resources never pin 32 MB streaming texture blocks.
    if (p == &g_sub.pools[POOL_ZEROED] && ai.SizeInBytes <= (256u << 10) && g_sub.pools[POOL_ZEROED_SM].maxBlocks > 0)
        p = &g_sub.pools[POOL_ZEROED_SM];
    if (ai.SizeInBytes > p->maxResource || ai.Alignment > SUB_PAGE) SKIP(SK_TOOBIG);
    bytes = ai.SizeInBytes;
    return p;
}

// The placed resource exists: tie its pages to its lifetime. On failure the
// resource is released before its pages are, so they are never reused live.
static bool SubAttach(void** pp, const SubSlot& slot)
{
    ID3D12Object* obj = NULL;
    SubTracker* t = new SubTracker;
    t->slot = slot;
    HRESULT hr = ((IUnknown*)*pp)->QueryInterface(IID_PPV_ARGS(&obj));
    if (SUCCEEDED(hr))
    {
        hr = obj->SetPrivateDataInterface(SUB_TRACKER_GUID, t);
        obj->Release();
    }
    if (FAILED(hr))
    {
        ((IUnknown*)*pp)->Release();
        *pp = NULL;
        t->Release();   // frees the pages, now that nothing uses them
        return false;
    }
    InterlockedIncrement(&g_sub.live);
    InterlockedIncrement(&g_sub.made);
    t->Release();       // the resource holds the only reference now
    return true;
}

// One attempt for every committed variant: place(heap, offset) does the
// variant's own placed call. False = take the committed path as usual.
template <class F>
static bool SubTry(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                   const D3D12_RESOURCE_DESC* rd, const D3D12_CLEAR_VALUE* cv, void** pp,
                   UINT64& bytes, HRESULT& hr, F place)
{
    SubPool* pool = SubEligible(d, hp, hf, rd, cv, pp, bytes);
    if (!pool) return false;
    SubSlot slot;
    ID3D12Heap* heap = NULL;
    if (!SubAlloc(*pool, bytes, slot, heap)) { InterlockedIncrement(&g_sub.fellBack); return false; }
    hr = place(heap, (UINT64)slot.first * SUB_PAGE);
    heap->Release();   // a placed resource holds its heap itself
    if (FAILED(hr) || !*pp)
    {
        static volatile LONG told;   // GLIDEPATH: say once why placing failed
        if (!InterlockedExchange(&told, 1))
            Log("SUB: %s placed resource failed (0x%08X, dimension %d, flags 0x%X) - it and others like it are made the normal way",
                pool->name, (unsigned)hr, (int)rd->Dimension, (unsigned)rd->Flags);
        SubFree(slot);
        InterlockedIncrement(&g_sub.fellBack);
        return false;
    }
    if (!SubAttach(pp, slot)) { InterlockedIncrement(&g_sub.fellBack); return false; }
    return true;
}

// [Advanced] FakeVramMB (testing): a big card made small, to reproduce the
// low-memory crash at home. At setup the card is filled with 256 MB heaps
// until about FakeVramMB of the budget is left for the game, and they are set
// to the top residency priority, so when the game runs over, Windows moves the
// game's memory out rather than the filler - as on a small card. Kept until
// the game closes.
static volatile LONG g_fakeDone = 0;   // FillVram has run (the texture pool waits for it)
static UINT64 g_fakeFill = 0;          // its bytes: the game's budget is the card's less these
static void FillVram(ID3D12Device* dev)
{
    if (g_cfg.fakeVramMB <= 0) return;
    OpenAdapter();
    DXGI_QUERY_VIDEO_MEMORY_INFO m = {};
    UINT64 leave = (UINT64)g_cfg.fakeVramMB << 20, step = 256ull << 20;
    if (!MemoryInfo(true, m) || m.Budget <= m.CurrentUsage + leave)
    {
        Log("FAKE VRAM: not filled (no budget numbers, or less than %d MB free already)", g_cfg.fakeVramMB);
        InterlockedExchange(&g_fakeDone, 1);
        return;
    }
    int want = (int)((m.Budget - m.CurrentUsage - leave) / step), made = 0;
    ID3D12Pageable** heaps = new ID3D12Pageable*[want > 0 ? want : 1];
    D3D12_HEAP_DESC hd = {};
    hd.SizeInBytes = step;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Flags = D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
    for (; made < want; ++made)
    {
        ID3D12Heap* h = NULL;
        if (FAILED(o_CH ? o_CH(dev, &hd, IID_PPV_ARGS(&h)) : dev->CreateHeap(&hd, IID_PPV_ARGS(&h))) || !h) break;
        h->SetName(L"Glidepath FakeVramMB filler");
        heaps[made] = h;   // kept: released when the game closes
    }
    ID3D12Device1* d1 = NULL;
    bool top = false;
    if (made && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d1))))
    {
        D3D12_RESIDENCY_PRIORITY* pr = new D3D12_RESIDENCY_PRIORITY[made];
        for (int i = 0; i < made; ++i) pr[i] = D3D12_RESIDENCY_PRIORITY_MAXIMUM;
        top = SUCCEEDED(d1->SetResidencyPriority(made, heaps, pr));
        delete[] pr;
        d1->Release();
    }
    delete[] heaps;
    g_fakeFill = (UINT64)made * step;
    InterlockedExchange(&g_fakeDone, 1);
    char vram[160];
    VramText(vram, sizeof(vram));
    Log("FAKE VRAM: filled %d x 256 MB (%d MB)%s - about %d MB left for the game | %s", made, made * 256,
        top ? " at top residency priority" : " (priority not set)", g_cfg.fakeVramMB, vram);
}

static void SubPrewarm(ID3D12Device* dev)
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS o = {};
    bool tier = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))) &&
                o.ResourceHeapTier >= D3D12_RESOURCE_HEAP_TIER_2;
    g_sub.tierOk = tier;
    if (!tier)
    {
        Log("setup: suballocation UNAVAILABLE (resource heap tier %d; needs 2) - the game runs as shipped", (int)o.ResourceHeapTier);
        return;
    }
    SubSetupPools();
    // The caller holds dev for the prewarm; afterwards the blocks' heaps hold
    // it. With no block made, the pools wait to adopt it once the game's queues
    // are up (SubAdopt), rather than point at a device nothing of ours holds.
    AcquireSRWLockExclusive(&g_sub.lock);
    g_sub.dev = dev;
    ReleaseSRWLockExclusive(&g_sub.lock);
    LONGLONG t0 = Now();
    int blocks = 0;
    for (int i = 0; i < POOL_COUNT; ++i)
        for (int k = 0; k < g_sub.pools[i].prewarm; ++k, ++blocks)
            if (!SubGrow(g_sub.pools[i], NULL)) break;
    if (!blocks)
    {
        AcquireSRWLockExclusive(&g_sub.lock);
        g_sub.dev = NULL;
        ReleaseSRWLockExclusive(&g_sub.lock);
    }
    double ms = Ms(Now() - t0);
    g_sub.growEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, SubGrowThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    InterlockedExchange(&g_sub.on, g_cfg.suballocate);
    char sum[640];
    SubSummary(sum, sizeof(sum));
    Log("setup: suballocation %s | prewarmed in %.1f ms: %s | resources up to %d KB (host pools %d KB) | caps %d MB / %d MB",
        g_sub.on ? "ON" : "off (ToggleKey switches it)", ms, sum,
        (int)(g_sub.pools[POOL_DEFAULT].maxResource / 1024), (int)(g_sub.pools[POOL_UPLOAD].maxResource / 1024),
        (int)(g_sub.pools[POOL_DEFAULT].maxBlocks * (g_sub.pools[POOL_DEFAULT].blockBytes >> 20)), g_cfg.maxHostPoolMB);
    if (!g_cfg.maxPoolMB) Log("setup: GPU pool cap automatic (MaxPoolMB = 0): %s", g_autoPoolNote);
    if (g_smallCardNote[0]) Log("%s", g_smallCardNote);
    if (g_pt.v) { dev->AddRef(); if ((t = CreateThread(NULL, 0, PoolTestTimer, dev, 0, NULL))) CloseHandle(t); else dev->Release(); }
}

// GLIDEPATH 0.4: [Fix] RenderTargetsNotZeroed. Render targets and depth buffers stay with
// the game (committed), and Windows zero-fills each one. Khazan re-creates ~85 of them
// (~1 GB) in one frame, 32-37 ms of it waiting for that memory (2026-12-01). With this on
// they are asked for without the zero-fill, as the game's other memory already is.
static volatile LONG g_rtNotZeroed = -1, g_rtSeen, g_rtHadFlag, g_rtChanged;
static LONG64 volatile g_rtBytes;
static D3D12_HEAP_FLAGS RtNoZero(ID3D12Device* d, D3D12_HEAP_FLAGS hf, const D3D12_HEAP_PROPERTIES* hp, const D3D12_RESOURCE_DESC* rd)
{
    if (!hp || !rd || hp->Type != D3D12_HEAP_TYPE_DEFAULT ||
        !(rd->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) return hf;
    if (g_rtNotZeroed < 0)
        InterlockedExchange(&g_rtNotZeroed, GetPrivateProfileIntA("Fix", "RenderTargetsNotZeroed", 0, g_files.iniPath) ? 1 : 0);
    LONG n = InterlockedIncrement(&g_rtSeen);
    bool had = (hf & D3D12_HEAP_FLAG_CREATE_NOT_ZEROED) != 0;
    if (had) InterlockedIncrement(&g_rtHadFlag);
    if (n == 1)
        Log2("RT: the game's first render target / depth buffer: heap flags 0x%X (%s), %llux%u format %d - RenderTargetsNotZeroed = %ld",
             (unsigned)hf, had ? "already not zero-filled" : "zero-filled", (unsigned long long)rd->Width, rd->Height, (int)rd->Format, g_rtNotZeroed);
    if (had || !g_rtNotZeroed) return hf;
    InterlockedIncrement(&g_rtChanged);
    return hf | D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
}

static HRESULT STDMETHODCALLTYPE h_CCR(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
    const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp)
{
    hf = RtNoZero(d, hf, hp, rd);
    CallScope s;
    t_createState = (UINT)st;
    UINT64 bytes = 0; HRESULT hr;
    t_rtOk = true;
    bool sub = o_CPR && SubTry(d, hp, hf, rd, cv, pp, bytes, hr,
            [&](ID3D12Heap* h, UINT64 off) { return o_CPR(d, h, off, rd, st, cv, riid, pp); });
    t_rtOk = false;
    if (sub)
    {
        if (rd->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) RtInitQueue(*pp, st, rd);
        Finish(s, K_SUB, hr, bytes, hp, hf, rd, 0); return hr;
    }
    UINT64 want = ResourceBytes(d, rd);
    GpuDiagExpectBytes(want);   // GLIDEPATH 0.6.9: DriverCallLog sizing samples
    hr = o_CCR(d, hp, hf, rd, st, cv, riid, pp);
    GpuDiagExpectBytes(0);
    Finish(s, K_COMMITTED, hr, want, hp, hf, rd, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CCR1(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
    const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv,
    ID3D12ProtectedResourceSession* ps, REFIID riid, void** pp)
{
    hf = RtNoZero(d, hf, hp, rd);
    CallScope s;
    t_createState = (UINT)st;
    UINT64 bytes = 0; HRESULT hr;
    if (!ps && o_CPR && SubTry(d, hp, hf, rd, cv, pp, bytes, hr,
            [&](ID3D12Heap* h, UINT64 off) { return o_CPR(d, h, off, rd, st, NULL, riid, pp); }))
    { Finish(s, K_SUB1, hr, bytes, hp, hf, rd, 0); return hr; }
    hr = o_CCR1(d, hp, hf, rd, st, cv, ps, riid, pp);
    Finish(s, K_COMMITTED1, hr, ResourceBytes(d, rd), hp, hf, rd, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CCR2(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
    const D3D12_RESOURCE_DESC1* rd, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv,
    ID3D12ProtectedResourceSession* ps, REFIID riid, void** pp)
{
    hf = RtNoZero(d, hf, hp, DESC(rd));
    CallScope s;
    UINT64 bytes = 0; HRESULT hr;
    if (!ps && o_CPR1 && SubTry(d, hp, hf, DESC(rd), cv, pp, bytes, hr,
            [&](ID3D12Heap* h, UINT64 off) { return o_CPR1(d, h, off, rd, st, NULL, riid, pp); }))
    { Finish(s, K_SUB2, hr, bytes, hp, hf, DESC(rd), 0); return hr; }
    hr = o_CCR2(d, hp, hf, rd, st, cv, ps, riid, pp);
    Finish(s, K_COMMITTED2, hr, ResourceBytes(d, DESC(rd)), hp, hf, DESC(rd), 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CCR3(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
    const D3D12_RESOURCE_DESC1* rd, D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE* cv,
    ID3D12ProtectedResourceSession* ps, UINT32 nf, const DXGI_FORMAT* fmts, REFIID riid, void** pp)
{
    hf = RtNoZero(d, hf, hp, DESC(rd));
    CallScope s;
    UINT64 bytes = 0; HRESULT hr;
    if (!ps && o_CPR2 && SubTry(d, hp, hf, DESC(rd), cv, pp, bytes, hr,
            [&](ID3D12Heap* h, UINT64 off) { return o_CPR2(d, h, off, rd, lay, NULL, nf, fmts, riid, pp); }))
    { Finish(s, K_SUB3, hr, bytes, hp, hf, DESC(rd), 0); return hr; }
    hr = o_CCR3(d, hp, hf, rd, lay, cv, ps, nf, fmts, riid, pp);
    Finish(s, K_COMMITTED3, hr, ResourceBytes(d, DESC(rd)), hp, hf, DESC(rd), 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CH(ID3D12Device* d, const D3D12_HEAP_DESC* hd, REFIID riid, void** pp)
{
    CallScope s;
    GpuDiagExpectBytes(hd ? hd->SizeInBytes : 0);   // GLIDEPATH 0.6.9: DriverCallLog sizing samples
    HRESULT hr = o_CH(d, hd, riid, pp);
    GpuDiagExpectBytes(0);
    Finish(s, K_HEAP, hr, hd ? hd->SizeInBytes : 0, hd ? &hd->Properties : NULL, hd ? hd->Flags : 0, NULL, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CH1(ID3D12Device* d, const D3D12_HEAP_DESC* hd,
    ID3D12ProtectedResourceSession* ps, REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CH1(d, hd, ps, riid, pp);
    Finish(s, K_HEAP1, hr, hd ? hd->SizeInBytes : 0, hd ? &hd->Properties : NULL, hd ? hd->Flags : 0, NULL, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CPR(ID3D12Device* d, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC* rd,
    D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp)
{
    CallScope s;
    t_createState = (UINT)st;
    HRESULT hr = o_CPR(d, h, off, rd, st, cv, riid, pp);
    Finish(s, K_PLACED, hr, ResourceBytes(d, rd), NULL, 0, rd, 0);
    if (SUCCEEDED(hr) && pp) PlNote(h, off, rd);   // GLIDEPATH 0.7.0: [Diagnostics] PlacedCreates
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CPR1(ID3D12Device* d, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC1* rd,
    D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp)
{
    CallScope s;
    t_createState = (UINT)st;
    HRESULT hr = o_CPR1(d, h, off, rd, st, cv, riid, pp);
    Finish(s, K_PLACED1, hr, ResourceBytes(d, DESC(rd)), NULL, 0, DESC(rd), 0);
    if (SUCCEEDED(hr) && pp) PlNote(h, off, DESC(rd));
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CPR2(ID3D12Device* d, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC1* rd,
    D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE* cv, UINT32 nf, const DXGI_FORMAT* fmts, REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CPR2(d, h, off, rd, lay, cv, nf, fmts, riid, pp);
    Finish(s, K_PLACED2, hr, ResourceBytes(d, DESC(rd)), NULL, 0, DESC(rd), 0);
    if (SUCCEEDED(hr) && pp) PlNote(h, off, DESC(rd));
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CRR(ID3D12Device* d, const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES st,
    const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CRR(d, rd, st, cv, riid, pp);
    Finish(s, K_RESERVED, hr, 0, NULL, 0, rd, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CRR1(ID3D12Device* d, const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES st,
    const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CRR1(d, rd, st, cv, ps, riid, pp);
    Finish(s, K_RESERVED1, hr, 0, NULL, 0, rd, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CRR2(ID3D12Device* d, const D3D12_RESOURCE_DESC* rd, D3D12_BARRIER_LAYOUT lay,
    const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, UINT32 nf, const DXGI_FORMAT* fmts,
    REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CRR2(d, rd, lay, cv, ps, nf, fmts, riid, pp);
    Finish(s, K_RESERVED2, hr, 0, NULL, 0, rd, 0);
    return hr;
}
// The pool test: counts the game's residency calls on pooled resources and, in
// the variant that says so, leaves those out (keep: the list to pass on, n its
// length; free it after). Pooled = carries our tracker.
static bool PtPooled(ID3D12Pageable* o)
{
    UINT size = 0;
    return o && SUCCEEDED(o->GetPrivateData(SUB_TRACKER_GUID, &size, NULL));
}
static ID3D12Pageable* const* PtResidency(UINT& n, ID3D12Pageable* const* objs, ID3D12Pageable**& keep)
{
    keep = NULL;
    if (!objs || !n) return objs;
    UINT pooled = 0, proxies = 0;
    bool checkPooled = g_sub.made || g_pt.v;
    for (UINT i = 0; i < n; ++i)
    {
        if (PsoIsProxy(objs[i])) ++proxies;
        else if (checkPooled && PtPooled(objs[i])) ++pooled;
    }
    if (!pooled && !proxies) return objs;
    if (pooled && g_pt.v) InterlockedAdd(&g_pt.residencyPooled, (LONG)pooled);
    // D3D12 forbids MakeResident / Evict / EnqueueMakeResident on placed resources, and Glidepath's
    // pool blocks are already resident. Always filter pooled resources out except in a PoolTest run
    // that explicitly leaves skipResidency off. Stand-in PSO proxies must ALWAYS be unwrapped/filtered.
    bool filterPooled = pooled && !(g_pt.v && !g_pt.v->skipResidency);
    if (!filterPooled && !proxies) return objs;
    if (filterPooled) InterlockedAdd(&g_sub.residencySkipped, (LONG)pooled);
    if (!(keep = (ID3D12Pageable**)malloc(n * sizeof(*keep)))) return objs;
    UINT k = 0;
    for (UINT i = 0; i < n; ++i)
    {
        if (PsoIsProxy(objs[i]))
        {
            if (ID3D12Pageable* r = PsoRealPageable(objs[i])) keep[k++] = r;
            continue;
        }
        if (filterPooled && PtPooled(objs[i])) continue;
        keep[k++] = objs[i];
    }
    n = k;
    return keep;
}
static HRESULT STDMETHODCALLTYPE h_MakeResident(ID3D12Device* d, UINT n, ID3D12Pageable* const* objs)
{
    CallScope s;
    ID3D12Pageable** keep;
    UINT n2 = n;
    ID3D12Pageable* const* use = PtResidency(n2, objs, keep);
    HRESULT hr = n2 || !n ? o_MakeResident(d, n2, use) : S_OK;
    free(keep);
    Finish(s, K_MAKERESIDENT, hr, 0, NULL, 0, NULL, n);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_Evict(ID3D12Device* d, UINT n, ID3D12Pageable* const* objs)
{
    CallScope s;
    ID3D12Pageable** keep;
    UINT n2 = n;
    ID3D12Pageable* const* use = PtResidency(n2, objs, keep);
    HRESULT hr = n2 || !n ? o_Evict(d, n2, use) : S_OK;
    free(keep);
    Finish(s, K_EVICT, hr, 0, NULL, 0, NULL, n);
    return hr;
}
// EnqueueMakeResident where every object is already resident in Glidepath's blocks: the game's fence
// must still be signalled, and only after any earlier paging work the game queued on this device (it
// may wait on this value expecting those to be done). Signalling it from the CPU at once could jump
// ahead of them (the Control Resonant loading crash), and waiting on the CPU stalls the calling game
// thread. So the call goes to Windows' paging queue as usual, with one tiny heap of Glidepath's own
// that is always resident: Windows signals the fence in order after the earlier work, without a wait.
static SRWLOCK      g_enqHeapLock = SRWLOCK_INIT;
static ID3D12Heap*  g_enqHeap;          // 64 KB, kept for the session
static ID3D12Device* g_enqHeapDev;
static volatile LONG g_enqCarried, g_enqCpuSignals;

static ID3D12Pageable* EnqCarrier(ID3D12Device* d)
{
    AcquireSRWLockShared(&g_enqHeapLock);
    ID3D12Heap* h = g_enqHeapDev == d ? g_enqHeap : NULL;
    ReleaseSRWLockShared(&g_enqHeapLock);
    if (h) return h;
    AcquireSRWLockExclusive(&g_enqHeapLock);
    if (g_enqHeapDev != d || !g_enqHeap)
    {
        D3D12_HEAP_DESC hd = {};
        hd.SizeInBytes = 65536;
        hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
        ID3D12Heap* nh = NULL;
        if (SUCCEEDED(o_CH ? o_CH(d, &hd, IID_PPV_ARGS(&nh)) : d->CreateHeap(&hd, IID_PPV_ARGS(&nh))) && nh)
        {
            g_enqHeap = nh;   // an older device's heap is left as it is (rare; that device is gone)
            g_enqHeapDev = d;
        }
    }
    h = g_enqHeapDev == d ? g_enqHeap : NULL;
    ReleaseSRWLockExclusive(&g_enqHeapLock);
    return h;
}

static HRESULT STDMETHODCALLTYPE h_Enqueue(ID3D12Device* d, D3D12_RESIDENCY_FLAGS f, UINT n,
    ID3D12Pageable* const* objs, ID3D12Fence* fence, UINT64 value)
{
    CallScope s;
    ID3D12Pageable** keep;
    UINT n2 = n;
    ID3D12Pageable* const* use = PtResidency(n2, objs, keep);
    HRESULT hr;
    if (n2 || !n) hr = o_Enqueue(d, f, n2, use, fence, value);
    else if (ID3D12Pageable* carrier = fence ? EnqCarrier(d) : NULL)
    {
        hr = o_Enqueue(d, f, 1, &carrier, fence, value);
        InterlockedIncrement(&g_enqCarried);
    }
    else
    {
        hr = fence ? fence->Signal(value) : S_OK;   // no carrier heap (out of memory): the old way
        if (fence) InterlockedIncrement(&g_enqCpuSignals);
    }
    free(keep);
    Finish(s, K_ENQUEUE, hr, 0, NULL, (UINT32)f, NULL, n);
    return hr;
}

// Residency priority: D3D12 takes it only for heaps and committed resources -
// for a placed one it's an invalid call and the device is removed. The game
// sets priorities when the card runs short of memory, on resources it made
// committed, and the pools made some of them placed: the low-memory crash
// (DXGI_ERROR_INVALID_CALL on 8 GB cards; found with the D3D12 debug layer,
// 10-27). So each pooled resource's priority is remembered (its tracker) and
// its block's heap gets the highest of its residents' (SubPrioWanted), up and
// back down; the rest pass as asked.
// The game's priority calls: how many, and the time the mod's own bookkeeping adds to them (handhelds make
// ~1,300-4,000 a second all session, Q34) - D3D12's own time in the call is left out.
static void ModuleOf(const void* addr, char* out, size_t outSize, UINT_PTR* base);
static volatile LONG g_prioCalls = 0, g_prioFailed = 0, g_prioFailedEver = 0;
static volatile LONGLONG g_prioOwnTicks = 0;
static thread_local LONGLONG t_srpInner = 0;
static HRESULT SrpOrig(ID3D12Device* d, UINT n, ID3D12Pageable* const* objs, const D3D12_RESIDENCY_PRIORITY* pr)
{
    LONGLONG t0 = Now();
    HRESULT hr = o_SetResidencyPriority(d, n, objs, pr);
    t_srpInner += Now() - t0;
    return hr;
}
static HRESULT SrpBody(ID3D12Device* d, UINT n, ID3D12Pageable* const* objs, const D3D12_RESIDENCY_PRIORITY* pr)
{
    if (!objs || !pr || !n) return SrpOrig(d, n, objs, pr);
    UINT pooled = 0, proxies = 0;
    for (UINT i = 0; i < n; ++i)
    {
        if (PsoIsProxy(objs[i])) ++proxies;
        else if (PtPooled(objs[i])) ++pooled;
    }
    InterlockedAdd(&g_sub.prioOthers, (LONG)(n - pooled - proxies));
    if (!pooled && !proxies) return SrpOrig(d, n, objs, pr);
    ID3D12Pageable** keep = (ID3D12Pageable**)malloc(n * sizeof(*keep));
    D3D12_RESIDENCY_PRIORITY* keepPr = (D3D12_RESIDENCY_PRIORITY*)malloc(n * sizeof(*keepPr));
    ID3D12Pageable** heaps = (ID3D12Pageable**)malloc(n * sizeof(*heaps));
    D3D12_RESIDENCY_PRIORITY* heapPr = (D3D12_RESIDENCY_PRIORITY*)malloc(n * sizeof(*heapPr));
    if (!keep || !keepPr || !heaps || !heapPr)
    {
        free(keep); free(keepPr); free(heaps); free(heapPr);
        return S_OK;   // nothing to do it with: dropping it beats removing the device
    }
    UINT k = 0, h = 0;
    for (UINT i = 0; i < n; ++i)
    {
        if (PsoIsProxy(objs[i]))
        {
            if (ID3D12Pageable* r = PsoRealPageable(objs[i])) { keep[k] = r; keepPr[k++] = pr[i]; }
            continue;
        }
        IUnknown* u = NULL;
        UINT size = sizeof(u);
        if (!objs[i] || FAILED(objs[i]->GetPrivateData(SUB_TRACKER_GUID, &size, &u)) || !u)
        {
            keep[k] = objs[i]; keepPr[k++] = pr[i];
            continue;
        }
        SubTracker* t = static_cast<SubTracker*>(u);
        SubBlock* b = t->slot.block;
        InterlockedIncrement(&g_sub.prioAsked[SubPrioLevel((UINT)pr[i])]);
        AcquireSRWLockExclusive(&g_sub.lock);
        SubPrioCount(b, t->priority, -1);
        t->priority = (UINT)pr[i];
        SubPrioCount(b, t->priority, 1);
        UINT want = SubPrioWanted(b);
        if (b->heap && want != (b->applied ? b->applied : (UINT)D3D12_RESIDENCY_PRIORITY_NORMAL))
        {
            // the same heap twice in one call: the later entry overwrites the earlier (they get the same value)
            b->applied = want;
            b->heap->AddRef();   // released below, after the call
            heaps[h] = b->heap; heapPr[h++] = (D3D12_RESIDENCY_PRIORITY)want;
        }
        else if (!b->applied) b->applied = want;   // from now on the block follows its residents
        ReleaseSRWLockExclusive(&g_sub.lock);
        u->Release();
    }
    HRESULT hr = k ? SrpOrig(d, k, keep, keepPr) : S_OK;
    if (h) SrpOrig(d, h, heaps, heapPr);
    for (UINT i = 0; i < h; ++i) heaps[i]->Release();
    InterlockedAdd(&g_sub.prioChanged, (LONG)h);
    if (InterlockedAdd(&g_sub.priorityMoved, (LONG)pooled) == (LONG)pooled)
        Log2("SUB: the game set residency priorities on pooled resources - their blocks follow them (%u now, %u blocks changed)", pooled, h);
    free(keep); free(keepPr); free(heaps); free(heapPr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_SetResidencyPriority(ID3D12Device* d, UINT n, ID3D12Pageable* const* objs,
                                                        const D3D12_RESIDENCY_PRIORITY* pr)
{
    LONGLONG t0 = Now();
    t_srpInner = 0;
    HRESULT hr = SrpBody(d, n, objs, pr);
    // A failed call on memory that isn't the mod's goes back as success. With this hook in place some of these calls
    // come back E_INVALIDARG (cause unknown), and XeSS frame generation won't start on that: createSwapChain fails with
    // E_ACCESSDENIED (neuencho, RX 9070 XT, I15; test builds 11-02: 8 starts, every other form of the hook crashes). A
    // priority is only a hint to Windows, so nothing is lost. Calls with pooled resources in them keep their result.
    if (hr == E_INVALIDARG && objs)
    {
        bool ours = false;
        for (UINT i = 0; i < n; ++i) if (PtPooled(objs[i])) { ours = true; break; }
        if (!ours)
        {
            InterlockedIncrement(&g_prioFailed);
            if (InterlockedIncrement(&g_prioFailedEver) == 1)
            {
                char mod[MAX_PATH] = "?"; UINT_PTR base = 0;
                void* ret = _ReturnAddress();
                ModuleOf(ret, mod, sizeof(mod), &base);
                Log("PRIORITY: a call from %s+0x%llX failed (E_INVALIDARG) on memory that isn't the mod's - reported to the caller as OK, and from here on",
                    strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, (unsigned long long)((UINT_PTR)ret - base));
            }
            hr = S_OK;
        }
    }
    InterlockedIncrement(&g_prioCalls);
    InterlockedAdd64(&g_prioOwnTicks, Now() - t0 - t_srpInner);
    return hr;
}

// ----------------------------------------------------------------------------
// The kernel wait (MinHook): D3D12's residency fence wait goes through here
// ----------------------------------------------------------------------------
typedef LONG (APIENTRY* PFN_KMTWAIT)(const void*);
static PFN_KMTWAIT o_KmtWait;
bool GpuDriverLogOn();                                             // GLIDEPATH 0.6.9: gpudiag.cpp, [Diagnostics] DriverCallLog
LONG GpuDriverWait(LONG (APIENTRY* orig)(const void*), const void* args);
static LONG APIENTRY h_KmtWait(const void* args)
{
    LONGLONG t0 = Now();
    LONG r = GpuDriverLogOn() ? GpuDriverWait(o_KmtWait, args) : o_KmtWait(args);
    LONGLONG dt = Now() - t0;
    t_waitTicks += dt;
    if (!t_inCreate) InterlockedAdd64(&g_frame.otherWaitTicks, dt);
    return r;
}

// ----------------------------------------------------------------------------
// Code hooks (MinHook) are installed under a lock shared by name with other
// tools that take it too (FrameScope does), one per process: two hookers
// working on the same function at the same moment can cut each other out.
// An owner that died mid-install hands it over abandoned, which still
// counts; the wait is bounded so a stuck holder can't stop the game.
// ----------------------------------------------------------------------------
struct HookLock
{
    HANDLE mutex = NULL;
    HookLock()
    {
        char name[64];
        _snprintf_s(name, sizeof(name), _TRUNCATE, "Local\\D3D12HookInstall-%lu", GetCurrentProcessId());
        mutex = CreateMutexA(NULL, FALSE, name);
        DWORD r = mutex ? WaitForSingleObject(mutex, 5000) : WAIT_FAILED;
        if (r != WAIT_OBJECT_0 && r != WAIT_ABANDONED)
        {
            Log("hooks: install lock %s - installing anyway", r == WAIT_TIMEOUT ? "busy for 5 s" : "unavailable");
            if (mutex) CloseHandle(mutex);
            mutex = NULL;
        }
    }
    ~HookLock()
    {
        if (!mutex) return;
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
    HookLock(const HookLock&) = delete;
    HookLock& operator=(const HookLock&) = delete;
};

// ----------------------------------------------------------------------------
// Vtable patching: the original is stored before the entry is swapped, so a
// call racing the patch reaches either the original or a ready detour.
// ----------------------------------------------------------------------------
static bool PatchSlot(void** vt, int idx, void* detour, void** orig)
{
    DWORD old;
    if (!VirtualProtect(&vt[idx], sizeof(void*), PAGE_READWRITE, &old)) return false;
    *orig = vt[idx];
    InterlockedExchangePointer(&vt[idx], detour);
    VirtualProtect(&vt[idx], sizeof(void*), old, &old);
    return true;
}
bool GpPatchSlot(void** vt, int idx, void* detour, void** orig) { return PatchSlot(vt, idx, detour, orig); }   // GLIDEPATH: for pso.cpp
bool GpHookCode(void* target, void* detour, void** orig)   // GLIDEPATH: for input.cpp
{
    MH_STATUS st;
    {
        HookLock lock;
        st = MH_CreateHook(target, detour, orig);
        if (st == MH_OK) st = MH_EnableHook(target);
    }
    if (st != MH_OK) Log("hook at %p failed: %s", target, MH_StatusToString(st));
    return st == MH_OK;
}

static void ModuleOf(const void* addr, char* out, size_t outSize, UINT_PTR* base)
{
    HMODULE m = NULL;
    out[0] = 0; *base = 0;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)addr, &m) && m)
    {
        GetModuleFileNameA(m, out, (DWORD)outSize);
        *base = (UINT_PTR)m;
    }
}

static void FileVersion(const char* path, char* out, size_t outSize)
{
    _snprintf_s(out, outSize, _TRUNCATE, "?");
    DWORD h = 0, n = GetFileVersionInfoSizeA(path, &h);
    if (!n) return;
    void* buf = malloc(n);
    if (!buf) return;
    VS_FIXEDFILEINFO* fi = NULL; UINT len = 0;
    if (GetFileVersionInfoA(path, 0, n, buf) && VerQueryValueA(buf, "\\", (void**)&fi, &len) && fi)
        _snprintf_s(out, outSize, _TRUNCATE, "%u.%u.%u.%u",
                    HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                    HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
    free(buf);
}

// ----------------------------------------------------------------------------
// Frames: Present / Present1 on the swap chain's vtable
// ----------------------------------------------------------------------------
typedef HRESULT (STDMETHODCALLTYPE* PFN_PRESENT)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE* PFN_PRESENT1)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
static PFN_PRESENT  o_Present;
static PFN_PRESENT1 o_Present1;
static thread_local int t_inPresent = 0;

struct Stats
{
    LONGLONG windowStart = 0, last = 0;
    LONG     frames = 0, hitches = 0, creates = 0, psos = 0;
    double   frameMs = 0, worstMs = 0, mb = 0, createMs = 0, waitMs = 0, psoMs = 0, psoLongest = 0;
};
static Stats g_stats;   // touched by the presenting thread only

static void NoteFrame(LONGLONG end, double ms);   // crash info, below
void PsoFrame(LONGLONG end, double ms);            // GLIDEPATH 0.6.8: pso.cpp - no stand-ins while loading
static volatile LONG g_kmtFrames;   // GLIDEPATH 0.4: 1 = frames are counted at the kernel present calls
static void OnFrame();
// GLIDEPATH 0.4: the kernel present calls (win32u) - every DXGI present ends in one of
// these, below anything that hooks Present itself. Used for frame timing when the
// Present hook is overwritten or bypassed (Khazan, 2026-11-30).
typedef LONG (APIENTRY* PFN_KmtOne)(void*);
static const char* const KMT_PRESENT_FNS[] = { "NtGdiDdDDIPresent", "NtGdiDdDDIPresentMultiPlaneOverlay",
    "NtGdiDdDDIPresentMultiPlaneOverlay2", "NtGdiDdDDIPresentMultiPlaneOverlay3",
    "NtDxgkSubmitPresentToHwQueue", "NtDxgkSubmitPresentBltToHwQueue" };   // hardware flip queue (Windows 11)
static const int KMT_N = 6;
static PFN_KmtOne o_kmtP[KMT_N];
static volatile LONG g_kmtCalls[KMT_N];
static volatile LONG g_kmtKind = -1;   // the call frames are timed at: the first one seen once counting starts
template <int I> static LONG APIENTRY h_KmtP(void* a)
{
    InterlockedIncrement(&g_kmtCalls[I]);
    if (g_kmtFrames)
    {
        LONG k = g_kmtKind;
        if (k < 0) { InterlockedCompareExchange(&g_kmtKind, I, -1); k = g_kmtKind; }
        if (k == I) OnFrame();
    }
    return o_kmtP[I](a);
}
static void* const KMT_DETOURS[KMT_N] = { (void*)h_KmtP<0>, (void*)h_KmtP<1>, (void*)h_KmtP<2>, (void*)h_KmtP<3>, (void*)h_KmtP<4>, (void*)h_KmtP<5> };

// GLIDEPATH 0.6.9: how busy the logical processors were over each frame (one NtQuerySystemInformation call a
// frame), and how many processors' worth of time the game itself used - to tell a frame that waited for free
// cores (every core of the game's die busy) from one that waited on one thread. Windows counts this time at
// each timer tick (0.5 ms with Glidepath's timer resolution), so a 25 ms frame is measured to a few percent.
struct GpCpuTimes { LARGE_INTEGER idle, kernel, user, dpc, intr; ULONG intrCount; };
typedef LONG (NTAPI* PFN_NtQSI)(ULONG, PVOID, ULONG, PULONG);
static PFN_NtQSI  g_ntqsi;
static GpCpuTimes g_cpuPrev[64];
static ULONGLONG  g_cpuProcPrev;
static int        g_cpuN = -1;   // -1 = not set up, 0 = unavailable
static void CpuFrame(bool report, char* out, size_t n)
{
    out[0] = 0;
    if (g_cpuN < 0)
    {
        g_ntqsi = (PFN_NtQSI)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation");
        SYSTEM_INFO si; GetSystemInfo(&si);
        g_cpuN = (g_ntqsi && GetActiveProcessorGroupCount() == 1) ? (int)min(si.dwNumberOfProcessors, (DWORD)64) : 0;
    }
    if (!g_cpuN) return;
    GpCpuTimes cur[64]; ULONG got = 0;
    if (g_ntqsi(8 /* SystemProcessorPerformanceInformation */, cur, sizeof(GpCpuTimes) * g_cpuN, &got) < 0) return;
    int nc = (int)(got / sizeof(GpCpuTimes));
    FILETIME c0, e0, k0, u0; ULONGLONG proc = 0;
    if (GetProcessTimes(GetCurrentProcess(), &c0, &e0, &k0, &u0))
        proc = (((ULONGLONG)k0.dwHighDateTime << 32) | k0.dwLowDateTime) + (((ULONGLONG)u0.dwHighDateTime << 32) | u0.dwLowDateTime);
    if (report && g_cpuProcPrev)
    {
        double busyDie = 0, totDie = 0, busyOth = 0, totOth = 0, wall = 0; int full = 0, dieN = 0;
        for (int i = 0; i < nc; ++i)
        {
            double tot = (double)((cur[i].kernel.QuadPart - g_cpuPrev[i].kernel.QuadPart) + (cur[i].user.QuadPart - g_cpuPrev[i].user.QuadPart));
            double idl = (double)(cur[i].idle.QuadPart - g_cpuPrev[i].idle.QuadPart);
            if (tot <= 0) continue;
            double busy = tot - idl; if (busy < 0) busy = 0;
            if (tot > wall) wall = tot;
            bool die = !g_cacheDieMask || (g_cacheDieMask & ((DWORD_PTR)1 << i));
            if (die) { busyDie += busy; totDie += tot; ++dieN; if (busy >= 0.9 * tot) ++full; }
            else     { busyOth += busy; totOth += tot; }
        }
        double cores = wall > 0 ? (double)(proc - g_cpuProcPrev) / wall : 0;
        if (g_cacheDieMask)
            _snprintf_s(out, n, _TRUNCATE, " | cpu: V-Cache die %.0f%% busy (%d of %d over 90%%), other die %.0f%%, game used %.1f cores",
                        totDie > 0 ? 100.0 * busyDie / totDie : 0.0, full, dieN, totOth > 0 ? 100.0 * busyOth / totOth : 0.0, cores);
        else
            _snprintf_s(out, n, _TRUNCATE, " | cpu: %.0f%% busy (%d of %d over 90%%), game used %.1f cores",
                        totDie > 0 ? 100.0 * busyDie / totDie : 0.0, full, dieN, cores);
    }
    memcpy(g_cpuPrev, cur, sizeof(GpCpuTimes) * nc);
    g_cpuProcPrev = proc;
}

static void OnFrame()
{
    LONGLONG now = Now();
    if (!g_stats.last)
    {
        g_stats.last = g_stats.windowStart = now;
        for (int c = 0; c < C_COUNT; ++c) InterlockedExchange(&g_frame.count[c], 0);
        InterlockedExchange(&g_frame.kBuf, 0); InterlockedExchange(&g_frame.kTex, 0); InterlockedExchange(&g_frame.kAs, 0);
        InterlockedExchange64(&g_frame.kBufBytes, 0); InterlockedExchange64(&g_frame.kTexBytes, 0); InterlockedExchange64(&g_frame.kAsBytes, 0);
        InterlockedExchange64(&g_frame.createTicks, 0); InterlockedExchange64(&g_frame.waitTicks, 0);
        InterlockedExchange64(&g_frame.otherWaitTicks, 0); InterlockedExchange64(&g_frame.bytes, 0);
        InterlockedExchange(&g_pso.frameCount, 0); InterlockedExchange64(&g_pso.frameTicks, 0);
        InterlockedExchange64(&g_pso.frameLongest, 0);
        InterlockedExchange(&g_pso.rtCount, 0); InterlockedExchange64(&g_pso.rtTicks, 0); InterlockedExchange64(&g_pso.rtLongest, 0);
        InterlockedExchange(&g_pso.blasFrame, 0); InterlockedExchange(&g_pso.tlasFrame, 0); InterlockedExchange(&g_pso.rtPostFrame, 0);
        return;
    }
    LONGLONG ft = now - g_stats.last;
    g_stats.last = now;

    LONG cnt[C_COUNT], creates = 0;
    for (int c = 0; c < C_COUNT; ++c) { cnt[c] = InterlockedExchange(&g_frame.count[c], 0); creates += cnt[c]; }
    LONG kBuf = InterlockedExchange(&g_frame.kBuf, 0), kTex = InterlockedExchange(&g_frame.kTex, 0), kAs = InterlockedExchange(&g_frame.kAs, 0);
    LONG64 kBufB = InterlockedExchange64(&g_frame.kBufBytes, 0), kTexB = InterlockedExchange64(&g_frame.kTexBytes, 0), kAsB = InterlockedExchange64(&g_frame.kAsBytes, 0);
    InputOnFrame(Ms(ft), creates);
    LONGLONG ct = InterlockedExchange64(&g_frame.createTicks, 0);
    LONGLONG wt = InterlockedExchange64(&g_frame.waitTicks, 0);
    LONGLONG ot = InterlockedExchange64(&g_frame.otherWaitTicks, 0);
    LONGLONG by = InterlockedExchange64(&g_frame.bytes, 0);
    LONG psos = InterlockedExchange(&g_pso.frameCount, 0);
    double psoMs = Ms(InterlockedExchange64(&g_pso.frameTicks, 0));
    double psoLongest = Ms(InterlockedExchange64(&g_pso.frameLongest, 0));
    LONG rts = InterlockedExchange(&g_pso.rtCount, 0);
    double rtMs = Ms(InterlockedExchange64(&g_pso.rtTicks, 0));
    double rtLongest = Ms(InterlockedExchange64(&g_pso.rtLongest, 0));
    LONG blas = InterlockedExchange(&g_pso.blasFrame, 0);
    LONG tlas = InterlockedExchange(&g_pso.tlasFrame, 0);
    LONG rtPost = InterlockedExchange(&g_pso.rtPostFrame, 0);

    // the three threads that spent longest in create calls this frame
    struct Top { int slot; LONGLONG ticks, wait; LONG n; } top[3] = { {-1,0,0,0}, {-1,0,0,0}, {-1,0,0,0} };
    LONG ns = g_slotCount; if (ns > MAX_SLOTS) ns = MAX_SLOTS;
    for (int i = 0; i < ns; ++i)
    {
        LONGLONG t = InterlockedExchange64(&g_slots[i].createTicks, 0);
        LONGLONG w = InterlockedExchange64(&g_slots[i].waitTicks, 0);
        LONG n = InterlockedExchange(&g_slots[i].creates, 0);
        for (int k = 0; k < 3; ++k)
            if (t > top[k].ticks)
            {
                for (int j = 2; j > k; --j) top[j] = top[j - 1];
                top[k].slot = i; top[k].ticks = t; top[k].wait = w; top[k].n = n;
                break;
            }
    }

    double ms = Ms(ft);
    BenchFrame(ms, Ms(now - g_qpc0));   // GLIDEPATH 0.6.9: [Benchmark] Summary
    bool hitch = ms >= g_cfg.hitchMs;
    char cpuTxt[160];
    if (g_cfg.logging >= 2) CpuFrame(hitch, cpuTxt, sizeof(cpuTxt)); else cpuTxt[0] = 0;
    static char ccTxt[1400];
    CcFrame(hitch && g_cfg.logging >= 2, ccTxt, sizeof(ccTxt));
    static char plTxt[1400];
    PlFrame(hitch && g_cfg.logging >= 2, plTxt, sizeof(plTxt));
    NoteFrame(now, ms);
    PsoFrame(now, ms);
    GpuDiagFrame();   // GLIDEPATH 0.6.9: GPU timer harvest + RTBUILD line
    PacingOnFrame(ms, g_sub.on != 0, g_cfg.maxFps > 0 || (g_cfg.autoCap && PacingAutoFps() > 0));
    g_stats.frames++; g_stats.frameMs += ms; if (ms > g_stats.worstMs) g_stats.worstMs = ms;
    g_stats.creates += creates; g_stats.mb += by / 1048576.0;
    g_stats.createMs += Ms(ct); g_stats.waitMs += Ms(wt);
    g_stats.psos += psos; g_stats.psoMs += psoMs; if (psoLongest > g_stats.psoLongest) g_stats.psoLongest = psoLongest;
    if (hitch) g_stats.hitches++;
    if (OverlayWanted())
    {   // the overlay's "last hitch": the same causes as the Manager's "Why it stuttered"
        int cause = -1;
        if (hitch)
            cause = psoMs >= 5.0 && psoMs >= 0.3 * ms ? 1 : ms >= 250.0 ? 4
                  : Ms(ct) >= 5.0 && Ms(ct) >= 0.25 * ms ? 2 : Ms(ot) >= 5.0 && Ms(ot) >= 0.3 * ms ? 3 : 0;
        OverlayOnFrame(ms, cause);
    }
    SamplerNoteFrameThread();
    if (hitch) SamplerOnHitch(now, ft, Ms(now - g_qpc0));   // GLIDEPATH: what the game's threads were doing

    if (g_cfg.logging >= 3 && g_ring)
    {
        LONG64 idx;
        Event* e = RingClaim(idx);
        e->qpc = now - ft; e->dur = ft; e->wait = wt; e->extra = ot; e->bytes = (UINT64)by;
        e->width = (UINT64)ct; e->tid = GetCurrentThreadId(); e->slot = -1; e->kind = K_FRAME;
        e->count = (UINT32)creates; e->hr = S_OK;
        RingPublish(e, idx);
    }

    if (hitch && g_cfg.logging >= 2)
    {
        char tops[256]; int p = 0; tops[0] = 0;
        for (int k = 0; k < 3 && top[k].slot >= 0; ++k)
            p += _snprintf_s(tops + p, sizeof(tops) - p, _TRUNCATE, "%s%s %.1f ms/%ld (wait %.1f)",
                             k ? ", " : "", g_slots[top[k].slot].name, Ms(top[k].ticks), top[k].n, Ms(top[k].wait));
        char rtAs[96] = "";
        if (g_dxrAsHooked)
            _snprintf_s(rtAs, sizeof(rtAs), _TRUNCATE, " | rt accel blas %ld tlas %ld post %ld", blas, tlas, rtPost);
        Log2("HITCH %.1f ms | creates %ld (committed %ld, sub %ld, heap %ld, placed %ld, reserved %ld, residency %ld) %.1f MB"
            " | kinds: buffers %ld (%.1f MB; ray-tracing structures %ld, %.1f MB), textures %ld (%.1f MB)"
            " | thread-ms in creates %.1f (residency wait %.1f) | other KMT waits %.1f | pipelines %ld %.1f ms (longest %.1f)"
            " | ray tracing pipelines %ld %.1f ms (longest %.1f)%s%s | fix %s | top: %s | ends at %.1f ms",
            ms, creates, cnt[C_COMMITTED], cnt[C_SUB], cnt[C_HEAP], cnt[C_PLACED], cnt[C_RESERVED], cnt[C_RESIDENCY],
            by / 1048576.0, kBuf, kBufB / 1048576.0, kAs, kAsB / 1048576.0, kTex, kTexB / 1048576.0, Ms(ct), Ms(wt), Ms(ot), psos, psoMs, psoLongest, rts, rtMs, rtLongest, rtAs, cpuTxt, g_sub.on ? "on" : "off", tops[0] ? tops : "-",
            Ms(now - g_qpc0));
        if (ccTxt[0]) Log2("%s", ccTxt);
        if (plTxt[0]) Log2("%s", plTxt);
    }

    if (Ms(now - g_stats.windowStart) >= 30000.0)
    {
        char vram[160];
        VramText(vram, sizeof(vram));
        char rtAsSes[96] = "";
        if (g_dxrAsHooked)
            _snprintf_s(rtAsSes, sizeof(rtAsSes), _TRUNCATE, " | rt accel so far blas %ld tlas %ld post %ld", g_pso.blasSession, g_pso.tlasSession, g_pso.rtPostSession);
        Log2("STATS %.0f s: %ld frames, avg %.2f ms, worst %.1f ms, hitches %ld | creates %ld (%.1f/frame) %.1f MB"
            " | thread-ms in creates %.1f (residency wait %.1f) | pipelines %ld %.1f ms (longest %.1f)"
            " | command allocators made: direct %ld, compute %ld, copy %ld | ray tracing pipelines so far %ld (%.0f ms, %ld over 30 ms, %ld of them on a normal-priority thread)%s | %s",
            Ms(now - g_stats.windowStart) / 1000.0, g_stats.frames, g_stats.frameMs / (g_stats.frames ? g_stats.frames : 1),
            g_stats.worstMs, g_stats.hitches, g_stats.creates,
            g_stats.creates / (double)(g_stats.frames ? g_stats.frames : 1), g_stats.mb, g_stats.createMs, g_stats.waitMs,
            g_stats.psos, g_stats.psoMs, g_stats.psoLongest, g_pso.allocators[D3D12_COMMAND_LIST_TYPE_DIRECT],
            g_pso.allocators[D3D12_COMMAND_LIST_TYPE_COMPUTE], g_pso.allocators[D3D12_COMMAND_LIST_TYPE_COPY],
            g_pso.rtSession, Ms(g_pso.rtSessionTicks), g_pso.rtSlowSession, g_pso.rtBlockedSession, rtAsSes, vram);
        {
            char kt[400]; int q = 0; kt[0] = 0;
            for (int r = 0; r < RK_COUNT; ++r)
            {
                LONG n = InterlockedExchange(&g_rk[r], 0);
                LONG64 b = InterlockedExchange64(&g_rkBytes[r], 0);
                q += _snprintf_s(kt + q, sizeof(kt) - q, _TRUNCATE, "%s%s %ld (%.0f MB)", r ? ", " : "", RK_NAME[r], n, b / 1048576.0);
            }
            LONG mips = InterlockedExchange(&g_rkMips, 0), big = InterlockedExchange(&g_rkBig, 0);
            Log2("KINDS %.0f s: %s | plain textures with mips %ld, 2048+ wide %ld",
                 Ms(now - g_stats.windowStart) / 1000.0, kt, mips, big);
        }
        {
            char pl[700];
            PlWindow(pl, sizeof(pl));
            if (pl[0]) Log2("PLACED %.0f s: %s", Ms(now - g_stats.windowStart) / 1000.0, pl);
        }
        {
            char lows[192];
            PacingWindowLows(lows, sizeof(lows));
            if (lows[0]) Log2("LOWS %.0f s: %s", Ms(now - g_stats.windowStart) / 1000.0, lows);
        }
        if (g_sub.tierOk)
        {
            char sum[640];
            SubSummary(sum, sizeof(sum));
            Log2("SUB fix %s | %s | %ld live, %ld made, %ld fell back (%ld at a pool cap), %ld block failures"
                " | growth held at the memory budget %ld times, %ld empty blocks given back",
                g_sub.on ? "on" : "off", sum, g_sub.live, g_sub.made, g_sub.fellBack, g_sub.capped, g_sub.heapFails,
                g_sub.budgetHeld, g_sub.givenBack);
            {   // GLIDEPATH: why requests stayed with the game (since start)
                char why[512]; int w = 0; why[0] = 0;
                for (int k = 0; k < SK_COUNT; ++k)
                    if (g_skip[k]) w += _snprintf_s(why + w, sizeof(why) - w, _TRUNCATE, "%s%s %ld", w ? " | " : "", SKIP_NAMES[k], g_skip[k]);
                Log2("SUB left with the game (since start): %s", why[0] ? why : "none");
                if (g_rtSeen)
                    Log2("RT render targets / depth buffers made (since start): %ld | already without zero-fill %ld | zero-fill removed by the mod %ld"
                         " | placed in the pool %ld, initialized in %ld batches (%.1f ms in all, %ld waits), %ld not queued",
                         g_rtSeen, g_rtHadFlag, g_rtChanged, g_rtPooled, g_rtFlushes, Ms(g_rtFlushTicks), g_rtWaits, g_rtDropped);
            }
            if (g_sub.residencySkipped)
                Log2("RESIDENCY: %ld MakeResident/Evict/Enqueue calls on pooled resources skipped (blocks already resident) | "
                     "%ld paging requests with only pooled resources passed on in order (%ld signalled from the CPU)",
                    g_sub.residencySkipped, g_enqCarried, g_enqCpuSignals);
            VfStatsLog();
            DisplayCacheStatsLog();
            DeviceIoStatsLog();
            VramReportStatsLog();
            LONG asked = 0;
            for (int i = 0; i < 5; ++i) asked += g_sub.prioAsked[i];
            if (asked || g_sub.prioOthers || g_sub.prioChanged || g_prioCalls)
            {
                double mb[5] = {};   // the blocks' memory by the priority their heap has now
                AcquireSRWLockShared(&g_sub.lock);
                for (const SubPool& p : g_sub.pools)
                    for (LONG i = 0; i < p.count; ++i)
                        mb[SubPrioLevel(p.blocks[i]->applied ? p.blocks[i]->applied : (UINT)D3D12_RESIDENCY_PRIORITY_NORMAL)] +=
                            p.blocks[i]->pages * (double)SUB_PAGE / 1048576.0;
                ReleaseSRWLockShared(&g_sub.lock);
                long calls = (long)InterlockedExchange(&g_prioCalls, 0);
                Log2("PRIORITY 30 s: the game set %ld on pooled resources (minimum %ld, low %ld, normal %ld, high %ld, maximum %ld), "
                     "%ld on others | blocks changed %ld times | blocks now: minimum %.0f MB, low %.0f, normal %.0f, high %.0f, maximum %.0f"
                     " | %ld call%s, %.2f ms of the mod's own bookkeeping in them, %ld failed and reported as OK",
                     asked, g_sub.prioAsked[0], g_sub.prioAsked[1], g_sub.prioAsked[2], g_sub.prioAsked[3], g_sub.prioAsked[4],
                     g_sub.prioOthers, g_sub.prioChanged, mb[0], mb[1], mb[2], mb[3], mb[4],
                     calls, calls == 1 ? "" : "s", Ms(InterlockedExchange64(&g_prioOwnTicks, 0)), (long)InterlockedExchange(&g_prioFailed, 0));
                for (int i = 0; i < 5; ++i) InterlockedExchange(&g_sub.prioAsked[i], 0);
                InterlockedExchange(&g_sub.prioOthers, 0);
                InterlockedExchange(&g_sub.prioChanged, 0);
            }
        }
        LONGLONG keepLast = g_stats.last;
        g_stats = Stats();
        g_stats.last = keepLast; g_stats.windowStart = now;
    }
}

// ----------------------------------------------------------------------------
// The frame limiter ([FrameRate] MaxFps, the Mouse Fix design). PresentMon at
// the lift (10/19): the frames that reach the screen late are GPU frames,
// 7.5 ms of GPU work against 5.3 normally, while the frames that are late on
// the CPU side are hidden by the frame queue. At a 163 fps cap a frame has
// 6.13 ms and the GPU's 90th percentile is already 6.17, so the extra work a
// streaming boundary brings has nowhere to go. A lower cap gives the GPU that
// headroom. The wait happens right after Present returns, so the next frame
// starts (and reads input) after it; a high-resolution waitable timer carries
// most of the wait and a spin the last half millisecond. It only ever
// lengthens frames, and keeps an even cadence: a frame that runs late resets
// the schedule instead of letting the next ones rush to catch up.
// ----------------------------------------------------------------------------
struct FrameLimiter
{
    LONGLONG last = 0;          // when the last frame was released (QPC), 0 = unset
    HANDLE   timer = NULL;
    bool     timerTried = false;
};
static FrameLimiter g_lim;

static void LimitFrame()
{
    int fps = g_cfg.maxFps > 0 ? g_cfg.maxFps : g_cfg.autoCap ? PacingAutoFps() : 0;
    if (fps <= 0) { g_lim.last = 0; return; }
    LONGLONG period = g_qpcFreq / fps;
    LONGLONG now = Now();
    LONGLONG due = g_lim.last + period;
    if (g_lim.last && now < due)
    {
        if (!g_lim.timerTried)
        {
            g_lim.timerTried = true;
            g_lim.timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        }
        LONGLONG spin = g_qpcFreq / 2000;   // the last 0.5 ms
        LONGLONG sleepTicks = due - now - spin;
        if (sleepTicks > 0)
        {
            LONGLONG hns = sleepTicks * 10000000 / g_qpcFreq;   // 100 ns units
            if (g_lim.timer)
            {
                LARGE_INTEGER rel; rel.QuadPart = -hns;
                if (SetWaitableTimerEx(g_lim.timer, &rel, 0, NULL, NULL, NULL, 0))
                    WaitForSingleObject(g_lim.timer, INFINITE);
            }
            else Sleep((DWORD)(hns / 10000));
        }
        while (Now() < due) YieldProcessor();
        now = due;
    }
    // keep the cadence while on time; after a late frame, start afresh from now
    g_lim.last = (g_lim.last && now - due < period) ? due : Now();
}

// The size of the picture the game presents (the output resolution: an
// upscaler renders below it), logged at the start and whenever it changes.
// Checked every 120 frames; GetDesc is a read of the swap chain's own state.
static void NoteDisplay(IDXGISwapChain* sc)
{
    static UINT frames = 0, w = 0, h = 0;
    if (frames++ % 120) return;
    DXGI_SWAP_CHAIN_DESC d = {};
    if (FAILED(sc->GetDesc(&d))) return;
    PacingNoteWindow(d.OutputWindow);   // AutoCap: the screen the game is on
    if (d.BufferDesc.Width == w && d.BufferDesc.Height == h) return;
    w = d.BufferDesc.Width; h = d.BufferDesc.Height;
    BOOL full = FALSE;
    sc->GetFullscreenState(&full, NULL);
    Log("display: %ux%u, %s", w, h, full ? "exclusive fullscreen" : "windowed or borderless");
}

// The Present watchdog (QueueStatsThread): frames reach the mod through these two hooks; some logs stop counting
// them while the game keeps drawing (Q5/Q6). Counted here, with who called Present last.
static volatile LONG g_presentCalls = 0, g_submitsAll = 0;
LONG GpSubmits() { return g_submitsAll; }   // GLIDEPATH 0.7.2: preload.cpp waits until the game renders
static void* volatile g_lastPresentCaller = NULL;
static HRESULT STDMETHODCALLTYPE h_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    InterlockedIncrement(&g_presentCalls);
    g_lastPresentCaller = _ReturnAddress();
    if (!t_inPresent++ && !(flags & DXGI_PRESENT_TEST)) { if (!g_kmtFrames) OnFrame(); NoteDisplay(sc); OverlayOnPresent(sc); BenchPresent(sc); }
    HRESULT hr = o_Present(sc, sync, flags);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG) CrashSeen(hr);
    if (t_inPresent == 1 && !(flags & DXGI_PRESENT_TEST)) { LatencyAfterPresent(sc); LimitFrame(); }
    --t_inPresent;
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_Present1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp)
{
    InterlockedIncrement(&g_presentCalls);
    g_lastPresentCaller = _ReturnAddress();
    if (!t_inPresent++ && !(flags & DXGI_PRESENT_TEST)) { if (!g_kmtFrames) OnFrame(); NoteDisplay(sc); OverlayOnPresent(sc); BenchPresent(sc); }
    HRESULT hr = o_Present1(sc, sync, flags, pp);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG) CrashSeen(hr);
    if (t_inPresent == 1 && !(flags & DXGI_PRESENT_TEST)) { LatencyAfterPresent(sc); LimitFrame(); }
    --t_inPresent;
    return hr;
}

// GLIDEPATH 0.6.1: when another overlay takes Present's code over and cuts Glidepath out
// (RivaTuner: it puts the original bytes back, then its own jump, 2026-12-04), the in-game
// overlay still needs Present. These sit in the swap chain's vtable slot instead and call
// Present's code, which now runs the other overlay's hook and then DXGI's own code - never
// a pointer read back from the vtable, so two vtable hooks can't end up calling each other.
static void* g_presentCode[2];
static void** g_presentVt;
static HRESULT STDMETHODCALLTYPE h_PresentVt(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    if (!t_inPresent++ && !(flags & DXGI_PRESENT_TEST)) { NoteDisplay(sc); OverlayOnPresent(sc); }
    HRESULT hr = ((PFN_PRESENT)g_presentCode[0])(sc, sync, flags);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG) CrashSeen(hr);
    if (t_inPresent == 1 && !(flags & DXGI_PRESENT_TEST)) { LatencyAfterPresent(sc); LimitFrame(); }
    --t_inPresent;
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_Present1Vt(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp)
{
    if (!t_inPresent++ && !(flags & DXGI_PRESENT_TEST)) { NoteDisplay(sc); OverlayOnPresent(sc); }
    HRESULT hr = ((PFN_PRESENT1)g_presentCode[1])(sc, sync, flags, pp);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG) CrashSeen(hr);
    if (t_inPresent == 1 && !(flags & DXGI_PRESENT_TEST)) { LatencyAfterPresent(sc); LimitFrame(); }
    --t_inPresent;
    return hr;
}

// Every swap chain of the same class shares one vtable, so a throwaway 8x8
// one on a hidden window shows where Present lives. The code there is
// hooked (MinHook), not the vtable slot: overlays hook Present too, and a
// slot two hooks keep re-patching can end up with each one's "original"
// pointing at the other - the 0.1.0 first build overflowed the stack on the
// game's first Present that way (10/18, Steam overlay loaded). Hooks on the
// code chain one after another whatever order they go in.
// ----------------------------------------------------------------------------
// The data read cap ([Advanced] DataReadMBs). At a streaming boundary the engine
// decompresses the new area's bundles as jobs on the same 14 worker threads
// the frame needs (~7.3 cores of work against 4.9 normally, ETW 10/19), and
// the settings that would spread that work are read once at startup. This
// caps how fast the game's .cas archives are read instead, so the chunks
// arrive over more frames and their decompression is queued over more frames
// too. It is the measured mechanism behind installing the game on a slow
// drive, applied after the drive so nothing else is slowed.
//
// A read is only ever DELAYED: nothing is buffered, copied or reordered, and
// the original call is made with every argument unchanged, so the data the
// game receives cannot differ. 0 = off (the hook passes everything straight
// through). The rate is live: it is read per call.
// ----------------------------------------------------------------------------
struct IoStatusLite { union { LONG Status; PVOID Pointer; }; ULONG_PTR Information; };
typedef LONG (NTAPI* PFN_NtReadFile)(HANDLE, HANDLE, PVOID, PVOID, IoStatusLite*, PVOID, ULONG,
                                     LARGE_INTEGER*, ULONG*);
static PFN_NtReadFile o_NtReadFile = NULL;

static const int  THROTTLE_MIN_BYTES = 32 * 1024;   // metadata reads are left alone
static const int  THROTTLE_MAX_SLEEP = 25;          // ms, per read

static volatile LONGLONG g_thNextFree = 0;
static volatile LONGLONG g_thReads = 0, g_thBytes = 0, g_thDelayTicks = 0, g_thPassed = 0;
static __declspec(thread) int t_inReadHook = 0;

// Asked per read, not cached: a closed handle's value is reused, and a stale
// answer slowed an unrelated file in the out-of-game test (10/19). Only reads
// of at least THROTTLE_MIN_BYTES ask, so the cost is bounded.
static bool CasHandle(HANDLE h)
{
    char path[MAX_PATH];
    DWORD n = GetFinalPathNameByHandleA(h, path, MAX_PATH, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    return n > 4 && n < MAX_PATH && !_stricmp(path + n - 4, ".cas");
}

static LONG NTAPI h_NtReadFile(HANDLE file, HANDLE event, PVOID apc, PVOID apcCtx, IoStatusLite* iosb,
                               PVOID buffer, ULONG length, LARGE_INTEGER* offset, ULONG* key)
{
    PrefetchNoteRead(file, length, offset);   // GLIDEPATH 0.6.2: what the game reads, for the next launch
    int rate = g_cfg.dataReadMBs;
    if (rate > 0 && length >= THROTTLE_MIN_BYTES && !t_inReadHook)
    {
        ++t_inReadHook;                     // GetFinalPathNameByHandle must not re-enter
        bool cas = CasHandle(file);
        --t_inReadHook;
        if (cas)
        {
            // one shared schedule: each read is owed length/rate of wall time
            LONGLONG need = (LONGLONG)((double)length / (rate * 1048576.0) * (double)g_qpcFreq);
            LONGLONG start, now;
            for (;;)
            {
                now = Now();
                LONGLONG cur = g_thNextFree;
                start = cur > now ? cur : now;
                if (InterlockedCompareExchange64(&g_thNextFree, start + need, cur) == cur) break;
            }
            double ms = Ms(start - now);
            // Sleep rounds up to a whole millisecond, so ask for half a one
            // less; the schedule is cumulative, so the rest is made up on the
            // reads that follow.
            if (ms > 1.0)
            {
                if (ms > THROTTLE_MAX_SLEEP) ms = THROTTLE_MAX_SLEEP;
                Sleep((DWORD)(ms - 0.5));
                InterlockedAdd64(&g_thDelayTicks, start - now);
            }
            InterlockedIncrement64(&g_thReads);
            InterlockedAdd64(&g_thBytes, length);
        }
        else InterlockedIncrement64(&g_thPassed);
    }
    return o_NtReadFile(file, event, apc, apcCtx, iosb, buffer, length, offset, key);
}

// GLIDEPATH 0.6.2: a closed handle's value is reused, so prefetch.cpp forgets what it was
typedef LONG (NTAPI* PFN_NtClose)(HANDLE);
static PFN_NtClose o_NtClose = NULL;
static LONG NTAPI h_NtClose(HANDLE h)
{
    PrefetchNoteClose(h);
    return o_NtClose(h);
}

// GLIDEPATH 0.6.2: how the game ends (its exit code) decides whether the launch counts as a crash (safemode.cpp)
typedef LONG (NTAPI* PFN_NtTerminateProcess)(HANDLE, LONG);
static PFN_NtTerminateProcess o_NtTerminateProcess = NULL;
static LONG NTAPI h_NtTerminateProcess(HANDLE h, LONG status)
{
    if (!h || h == GetCurrentProcess() || GetProcessId(h) == GetCurrentProcessId()) { VfDisable(); LoaderConsoleDump(); BenchExit(); PreloadExit(); RtExit(); SafeModeNoteExit((DWORD)status); }
    return o_NtTerminateProcess(h, status);
}

// Expires the handle classifications and reports what the cap did.
static DWORD WINAPI ThrottleThread(LPVOID)
{
    LONGLONG reads = 0, bytes = 0, delay = 0;
    for (int tick = 0;; ++tick)
    {
        Sleep(5000);
        if (!g_cfg.dataReadMBs) continue;
        LONGLONG r = g_thReads, b = g_thBytes, d = g_thDelayTicks;
        if (r == reads) continue;
        Log2("THROTTLE at %.0f s: %lld MB of game data in %lld reads in the last 5 s, %.0f ms of waiting"
            " (cap %d MB/s); %lld larger reads of other files passed straight through",
            Ms(Now() - g_qpc0) / 1000.0, (b - bytes) >> 20, r - reads, Ms(d - delay), g_cfg.dataReadMBs, g_thPassed);
        reads = r; bytes = b; delay = d;
    }
}

// ----------------------------------------------------------------------------
// Reflex. The game runs NVIDIA Reflex through Streamline 1.3, which loads its
// plugins from the game folder (sl.reflex.dll among them). The game asks for
// low-latency mode 0, off (slSetFeatureConstants, logged by 0.3.2-dev, 10/19),
// but with sl.reflex.dll loaded the frames are still paced by a Reflex sleep
// each frame and the queue of finished frames stays empty, so small hitches
// reach the screen. Without it (lift A/B, 20 passes each, the file renamed):
// long frames on screen 7.0 -> 3.1 per pass, render-to-present latency
// 4.6 -> 5.1 ms, no other change seen. With [Reflex] Reflex = 0 the mod turns
// down the request to load sl.reflex.dll (ntdll!LdrLoadDll, the call every
// LoadLibrary variant ends in), the same as the file being absent; the file
// on disk is not touched.
// ----------------------------------------------------------------------------
struct UnicodeString { USHORT Length, MaximumLength; PWSTR Buffer; };
typedef LONG (NTAPI* PFN_LdrLoadDll)(PWSTR path, PULONG flags, UnicodeString* name, PVOID* handle);
static PFN_LdrLoadDll o_LdrLoadDll = NULL;

static bool IsReflexPlugin(const UnicodeString* name)
{
    static const wchar_t want[] = L"sl.reflex.dll";
    const size_t wl = sizeof(want) / sizeof(wchar_t) - 1;
    if (!name || !name->Buffer) return false;
    size_t n = name->Length / sizeof(wchar_t);
    if (n < wl) return false;
    const wchar_t* tail = name->Buffer + n - wl;
    if (n > wl && tail[-1] != L'\\' && tail[-1] != L'/') return false;
    return _wcsnicmp(tail, want, wl) == 0;
}

static LONG NTAPI h_LdrLoadDll(PWSTR path, PULONG flags, UnicodeString* name, PVOID* handle)
{
    if (!g_cfg.reflex && IsReflexPlugin(name))
    {
        static volatile LONG told = 0;
        if (!InterlockedExchange(&told, 1))
            Log("REFLEX: sl.reflex.dll not loaded ([Reflex] Reflex = 0), %.0f ms after the mod loaded", Ms(Now() - g_qpc0));
        if (handle) *handle = NULL;
        return (LONG)0xC0000135;   // STATUS_DLL_NOT_FOUND, as with the file absent
    }
    return o_LdrLoadDll(path, flags, name, handle);
}

// GLIDEPATH 0.4: Present's code and its first bytes once hooked - something in a game
// can write the original bytes back (Khazan: frames stopped reaching the hook after
// the first one, 2026-11-30); the watchdog notices and hooks it again
static BYTE  g_presentBytes[2][16];
static volatile LONG g_presentRehooks;
static void PresentHookCheck()
{
    for (int i = 0; i < 2; ++i)
    {
        BYTE* p = (BYTE*)g_presentCode[i];
        if (!p || memcmp(p, g_presentBytes[i], 5) == 0) continue;
        char was[64] = ""; int w = 0;
        for (int k = 0; k < 8; ++k) w += _snprintf_s(was + w, sizeof(was) - w, _TRUNCATE, "%02X ", p[k]);
        // not hooked again: something else hooks Present here (an overlay, the game's own
        // protection) and re-hooking would fight it. Frames are counted at the kernel
        // present calls instead (win32u, below DXGI) from now on.
        if (InterlockedIncrement(&g_presentRehooks) == 1)
        {
            Log("FRAMES: %s's hook was overwritten by something else in the game (first bytes now %s) - "
                "frames are timed at the kernel present call from here", i ? "Present1" : "Present", was);
            InterlockedExchange(&g_kmtFrames, 1);
        }
        // the in-game overlay, the frame rate cap and LowLatency run from the vtable slot from here
        // (frames stay timed at the kernel call). GLIDEPATH 0.6.2: not only for the overlay - with
        // RivaTuner running and the panel off, the cap never ran.
        if (g_presentVt)
        {
            int idx = i ? VT_Present1 : VT_Present;
            void* det = i ? (void*)h_Present1Vt : (void*)h_PresentVt;
            void** slot = &g_presentVt[idx];
            DWORD old;
            if (*slot == g_presentCode[i] && VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
            {
                InterlockedExchangePointer(slot, det);
                VirtualProtect(slot, sizeof(void*), old, &old);
                Log("PRESENT: %s runs from the swap chain's vtable now (the other hook runs after it) - the stats panel, "
                    "the frame rate cap and LowLatency go on working", i ? "Present1" : "Present");
            }
        }
        memcpy(g_presentBytes[i], p, sizeof(g_presentBytes[i]));
    }
}

static volatile LONG g_gameQueues = 0;   // real command queues created by the game (not Glidepath's probe queue)

// Present / Present1 hooked on their code, found through a probe swap chain's vtable. Shared by the Direct3D 12
// and (0.6.2) Direct3D 11 setups: DXGI's swap chain code is the same for both, so whichever comes second finds
// it hooked already and only takes over the vtable for the RivaTuner fallback.
static void HookPresentFrom(IDXGISwapChain1* sc, const char* api)
{
    void** vt = *(void***)sc;
    struct { int idx; void* det; void** orig; const char* name; } fns[] = {
        { VT_Present,  (void*)h_Present,  (void**)&o_Present,  "Present" },
        { VT_Present1, (void*)h_Present1, (void**)&o_Present1, "Present1" },
    };
    HookLock lock;
    for (int k = 0; k < 2; ++k)
    {
        auto& f = fns[k];
        void* target = vt[f.idx];
        if (target == g_presentCode[k])
        {
            g_presentVt = vt;
            Log("setup: %s already hooked - %s swap chains use the same code", f.name, api);
            continue;
        }
        MH_STATUS s = MH_CreateHook(target, f.det, f.orig);
        if (s == MH_OK) s = MH_EnableHook(target);
        if (s == MH_OK)
        {
            g_presentCode[k] = target;
            g_presentVt = vt;
            memcpy(g_presentBytes[k], target, sizeof(g_presentBytes[k]));
        }
        char mod[MAX_PATH]; UINT_PTR base;
        ModuleOf(target, mod, sizeof(mod), &base);
        Log("setup: %s %s for %s (code at %s+0x%llX%s)", f.name, s == MH_OK ? "hooked" : MH_StatusToString(s), api,
            strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, (unsigned long long)((UINT_PTR)target - base),
            _stricmp(strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, "dxgi.dll") ? "; the slot was already redirected" : "");
    }
}

static DWORD WINAPI PresentHookThread(LPVOID param)
{
    ID3D12Device* dev = (ID3D12Device*)param;
    const char* fail = NULL;
    // Wait until the game creates its first real command queue (not a throwaway FindAdapter
    // probe device), so we never create swapchains, suspend threads for Present hooks, or
    // prewarm VRAM heaps while Unreal Engine is still probing adapters.
    {
        int waited = 0;
        while (!g_gameQueues && waited < 10000) { Sleep(20); waited += 20; }
    }
    // GLIDEPATH: with LoadD3D12Early = 0 (a mod that is d3d12.dll, wrapping the device and
    // hooking swap chain creation - RE4RS / Streamline in RE4), the probe swap chain waits
    // until the game is rendering: made while the game was still setting its device up, it
    // froze RE4 (2026-11-30). 200 submitted command lists, or 30 s at most.
    if (!GetPrivateProfileIntA(INI_ADV, "LoadD3D12Early", 1, g_files.iniPath))
    {
        int waited = 0;
        while (g_submitsAll < 200 && waited < 30000) { Sleep(100); waited += 100; }
        Log("setup: frame timing set up after the game started rendering (%ld command lists submitted, %.1f s)",
            g_submitsAll, waited / 1000.0);
    }
    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = g_files.module;
    wc.lpszClassName = "glidepath_probe";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "", WS_POPUP, 0, 0, 8, 8, NULL, NULL, g_files.module, NULL);
    ID3D12CommandQueue* q = NULL;
    IDXGIFactory2* fac = NULL;
    IDXGISwapChain1* sc = NULL;
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    PFN_CreateDXGIFactory2 pCreate = (PFN_CreateDXGIFactory2)GetProcAddress(LoadLibraryA("dxgi.dll"), "CreateDXGIFactory2");
    t_probeQueue = true;   // goes through the queue hook, but isn't one of the game's
    HRESULT madeQueue = hwnd ? dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)) : E_FAIL;
    t_probeQueue = false;
    if (!hwnd) fail = "probe window";
    else if (FAILED(madeQueue)) fail = "probe command queue";
    else if (!pCreate || FAILED(pCreate(0, IID_PPV_ARGS(&fac)))) fail = "DXGI factory";
    else
    {
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = 8; sd.Height = 8; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(fac->CreateSwapChainForHwnd(q, hwnd, &sd, NULL, NULL, &sc))) fail = "probe swap chain";
    }
    if (!fail) HookPresentFrom(sc, "Direct3D 12");
    else Log("setup: Present hook NOT INSTALLED (%s failed) - no frame timing; PresentMon still lines up by QPC", fail);
    FillVram(dev);
    SubPrewarm(dev);
    if (sc) sc->Release();
    if (fac) fac->Release();
    if (q) q->Release();
    if (hwnd) DestroyWindow(hwnd);
    UnregisterClassA(wc.lpszClassName, g_files.module);
    dev->Release();
    return 0;
}

// ============================================================================
// GLIDEPATH 0.6.2: Direct3D 11 games
// ----------------------------------------------------------------------------
// The memory and shader fixes are DirectX 12 things (in DirectX 11 the driver
// manages both), but everything that hangs off Present works the same way: the
// frame rate cap, frame times and the session report, benchmark runs, the
// stats panel and LowLatency. When the game makes a Direct3D 11 device and no
// Direct3D 12 device follows, Present is hooked through a probe swap chain on a
// small device of Glidepath's own - the game's device is never used for it.
// ============================================================================
typedef HRESULT (WINAPI* PFN_D3D11CreateDevice)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*,
                                                UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
typedef HRESULT (WINAPI* PFN_D3D11CreateDeviceAndSwapChain)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*,
                                                UINT, UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**,
                                                D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
static volatile LONG g_devicePatched = 0;   // a Direct3D 12 device of the game's is patched
static PFN_D3D11CreateDevice o_D3D11CreateDevice;
static PFN_D3D11CreateDeviceAndSwapChain o_D3D11CreateDeviceAndSwapChain;
static volatile LONG g_d3d11Started = 0;
static thread_local int t_ownD3D11 = 0;
volatile LONG g_gpApi = 0;   // 11 or 12 once the game's renderer is known (the overlay's info line, the session report)

static DWORD WINAPI D3D11SetupThread(LPVOID param)
{
    D3D_FEATURE_LEVEL fl = (D3D_FEATURE_LEVEL)(UINT_PTR)param;
    // a Direct3D 12 game can make a Direct3D 11 device too (video playback, a launcher screen): give
    // its Direct3D 12 device time to show up first
    for (int waited = 0; waited < 3000 && !g_devicePatched; waited += 50) Sleep(50);
    if (g_devicePatched)
    {
        Log("setup: the game made a Direct3D 11 device too; it draws with Direct3D 12, so that's the one Glidepath follows");
        return 0;
    }
    InterlockedExchange(&g_gpApi, 11);
    Log("setup: DIRECT3D 11 - the game made a Direct3D 11 device (feature level %d_%d) and no Direct3D 12 one. "
        "The frame rate cap, frame times, benchmarks, the stats panel and LowLatency work here; the shader and "
        "memory fixes are for DirectX 12 games and stay idle", (fl >> 12) & 0xF, (fl >> 8) & 0xF);
    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = g_files.module;
    wc.lpszClassName = "glidepath_probe11";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "", WS_POPUP, 0, 0, 8, 8, NULL, NULL, g_files.module, NULL);
    const char* fail = NULL;
    ID3D11Device* dev = NULL;
    IDXGIFactory2* fac = NULL;
    IDXGISwapChain1* sc = NULL;
    HRESULT hr = E_FAIL;
    t_ownD3D11 = 1;   // Glidepath's own device: not the game's
    if (o_D3D11CreateDevice)
    {
        hr = o_D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, NULL);
        if (FAILED(hr)) hr = o_D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, NULL);
    }
    t_ownD3D11 = 0;
    PFN_CreateDXGIFactory2 pCreate = (PFN_CreateDXGIFactory2)GetProcAddress(LoadLibraryA("dxgi.dll"), "CreateDXGIFactory2");
    if (!hwnd) fail = "probe window";
    else if (FAILED(hr) || !dev) fail = "probe device";
    else if (!pCreate || FAILED(pCreate(0, IID_PPV_ARGS(&fac)))) fail = "DXGI factory";
    else
    {
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = 8; sd.Height = 8; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(fac->CreateSwapChainForHwnd(dev, hwnd, &sd, NULL, NULL, &sc))) fail = "probe swap chain";
    }
    if (!fail) HookPresentFrom(sc, "Direct3D 11");
    else Log("setup: Present hook NOT INSTALLED for Direct3D 11 (%s failed) - no frame timing", fail);
    if (sc) sc->Release();
    if (fac) fac->Release();
    if (dev) dev->Release();
    if (hwnd) DestroyWindow(hwnd);
    UnregisterClassA(wc.lpszClassName, g_files.module);
    return 0;
}

static void D3D11DeviceMade(ID3D11Device* dev)
{
    if (t_ownD3D11 || !dev || g_devicePatched) return;
    if (InterlockedCompareExchange(&g_d3d11Started, 1, 0) != 0) return;
    HANDLE t = CreateThread(NULL, 0, D3D11SetupThread, (LPVOID)(UINT_PTR)dev->GetFeatureLevel(), 0, NULL);
    if (t) CloseHandle(t);
}

static HRESULT WINAPI h_D3D11CreateDevice(IDXGIAdapter* a, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags, const D3D_FEATURE_LEVEL* fls,
                                          UINT nfl, UINT sdk, ID3D11Device** pp, D3D_FEATURE_LEVEL* got, ID3D11DeviceContext** ctx)
{
    HRESULT hr = o_D3D11CreateDevice(a, dt, sw, flags, fls, nfl, sdk, pp, got, ctx);
    if (SUCCEEDED(hr) && pp && *pp && dt != D3D_DRIVER_TYPE_NULL && dt != D3D_DRIVER_TYPE_REFERENCE) D3D11DeviceMade(*pp);
    return hr;
}

static HRESULT WINAPI h_D3D11CreateDeviceAndSwapChain(IDXGIAdapter* a, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags, const D3D_FEATURE_LEVEL* fls,
                                                      UINT nfl, UINT sdk, const DXGI_SWAP_CHAIN_DESC* sd, IDXGISwapChain** sc,
                                                      ID3D11Device** pp, D3D_FEATURE_LEVEL* got, ID3D11DeviceContext** ctx)
{
    HRESULT hr = o_D3D11CreateDeviceAndSwapChain(a, dt, sw, flags, fls, nfl, sdk, sd, sc, pp, got, ctx);
    if (SUCCEEDED(hr) && pp && *pp && dt != D3D_DRIVER_TYPE_NULL && dt != D3D_DRIVER_TYPE_REFERENCE) D3D11DeviceMade(*pp);
    return hr;
}

// ----------------------------------------------------------------------------
// [Engine] settings: once the game has its device (config parsed, settings
// objects built), each "Class.Field = value" is resolved (frostbite.h finds
// the live objects by shape) and written, retrying for two minutes while the
// objects appear. Then every 2 s each is checked and restored if the engine
// changed it back (logged; a setting restored 50 times is given up on).
// The list is live: a saved ini adds, changes or takes out settings within a
// second, and a setting taken out gets the game's own value back (each
// object's value from before our first write).
// Lift A/B, 10/18: with [Fix] on, ForceLoadStreamingImmediate = 0 took the
// worst frame per pass from 14.5-20.5 ms to 11.5-12.5 ms over five passes
// each; a 1 ms ForceLoadStreamingImmediateQuantumMs instead spiked to 22.9,
// and splitting mesh streaming work over 4 frames made no real difference.
// ----------------------------------------------------------------------------
static bool DeviceReady();   // the game's D3D12 device has been found (below)

// The [Engine] list lives in g_cfg; a live reload replaces it under this
// section and raises the flag, and EngineThread works out what changed.
static LazyCs        g_engineCs;
static volatile LONG g_engineDirty = 1;     // the boot list counts as a change
static HANDLE        g_engineWake = NULL;   // set by a reload, so it's seen at once

struct EngineSlot
{
    SettingRef r;
    bool resolved;
    int  tries, restored;
    int  addedTick;
};

static bool SameSetting(const SettingRef& r, const char* cls, const char* fld)
{
    return !strcmp(r.cls, cls) && !strcmp(r.fld, fld);
}

// The texture pool on small cards. The game sizes its texture pool
// (TextureStreamingSettings.PoolSize) from the card it detects: 3000000 on a
// 24 GB 4090. Near the memory budget the pools' blocks are held resident and
// the game drops to a slideshow; with ~6 GB left, 1800000 cured it (10/27,
// bench/lowmem-tuning.md R4: fewer hitches than the base game in the same
// squeeze). So with [Fix] on and no PoolSize line in [Engine], the pool is
// capped by the game's budget: 300 per MB up to 6 GB (R4's ratio), then
// rising to 3000000 at 8 GB, where the game's own value passed (S8a; 2100000
// at 6 GB played no better than 1800000, blind A/B 10/28). Only ever lowered,
// so cards over ~8 GB keep the game's value.
// The budget moves: other programs (OBS, a browser) take memory while the game
// runs - Nahte's 10 GB 3080 went from 9283 MB at launch to about 7000 and hung
// over it (0.3.11). So the budget is watched every second and the cap follows
// it down (the game honours a new PoolSize the next time it streams, 10/28),
// never up within a session. And the lowest budget is remembered per card in
// glidepath_memory.txt, so the next launch starts with the pool that fits:
//   [Memory] Card, LowMB (0 = none yet), Hold (sessions left before it may relax)
//   [Last session] LowMB, Minutes, CrashedOver
// Only while the game is the active window, from 30 s in (the launch reading
// is high), and only falls of 512 MB or more (smaller ones are noise).
// A low counts once the budget has stayed at or under it for 30 s (a moment's
// dip doesn't hold the next launches back); a crash over the budget counts the
// lowest second and holds that low for two sessions. A session of 10+ minutes
// that stayed above LowMB moves it halfway up to its low, at the next launch.
static const char  POOL_CLS[] = "TextureStreamingSettings", POOL_FLD[] = "PoolSize";
static const int   POOL_LOW_MB = 6000, POOL_LOW = 1800000, POOL_HIGH_MB = 8000, POOL_HIGH = 3000000;
static const int   POOL_DIP_MB = 512;       // a fall smaller than this is noise: it neither lowers the cap nor is remembered
static const int   POOL_START_S = 30;       // seconds in the game before the budget is read as settled
static const int   POOL_HOLD_S = 30;        // a low is remembered once the budget has stayed there this long
static const int   POOL_RELAX_MIN = 10;     // minutes a session needs before its low may relax the remembered one
static const int   POOL_SETTLE_S = 5;       // after the game is the active window again, seconds before the budget counts
static volatile LONG g_autoPool = 0;

static struct
{
    LazyCs cs;
    int lowMB, hold;               // remembered (the file's [Memory])
    int basisMB;                   // the budget the cap is set from
    int sessLow, sessLowNow;       // this session: the low held for 30 s, the lowest second
    int ring[POOL_HOLD_S], seen;   // the last 30 s of budget
    int activeFor;                 // seconds the game has been the active window (-1: not active)
    int settleFor, refMB;          // active seconds counted toward the settled budget; that budget (0 until then)
    LONGLONG t0;
} g_pm;

static int PoolCap(int mb)
{
    if (mb <= POOL_LOW_MB) return mb * (POOL_LOW / POOL_LOW_MB);
    return POOL_LOW + (int)((long long)(mb - POOL_LOW_MB) * (POOL_HIGH - POOL_LOW) / (POOL_HIGH_MB - POOL_LOW_MB));
}

// The game's budget in MB (the card's less FakeVramMB's filler), or 0 until
// the numbers are in (the adapter opens about a second after the game makes
// its device; with FakeVramMB, once the filler is made).
static int BudgetMB()
{
    DXGI_QUERY_VIDEO_MEMORY_INFO m = {};
    if (!g_adapter || (g_cfg.fakeVramMB > 0 && !g_fakeDone) || !MemoryInfo(true, m) || m.Budget <= g_fakeFill) return 0;
    return (int)((m.Budget - g_fakeFill) >> 20);
}

// The card as the file names it; a FakeVramMB test is a card of its own.
static void PoolCard(char* out, size_t n)
{
    if (g_cfg.fakeVramMB > 0) _snprintf_s(out, n, _TRUNCATE, "%s (FakeVramMB %d)", g_cardName, g_cfg.fakeVramMB);
    else strncpy_s(out, n, g_cardName, _TRUNCATE);
}

static void PoolSave(bool crashedOver)
{
    const char* p = g_files.memPath;
    if (!p[0]) return;
    char card[224], v[16];
    PoolCard(card, sizeof(card));
    int minutes = g_pm.t0 ? (int)((Now() - g_pm.t0) / (g_qpcFreq * 60)) : 0;
    WritePrivateProfileStringA("Memory", "Card", card, p);
    _snprintf_s(v, sizeof(v), _TRUNCATE, "%d", g_pm.lowMB);   WritePrivateProfileStringA("Memory", "LowMB", v, p);
    _snprintf_s(v, sizeof(v), _TRUNCATE, "%d", g_pm.hold);    WritePrivateProfileStringA("Memory", "Hold", v, p);
    _snprintf_s(v, sizeof(v), _TRUNCATE, "%d", g_pm.sessLow); WritePrivateProfileStringA("Last session", "LowMB", v, p);
    _snprintf_s(v, sizeof(v), _TRUNCATE, "%d", minutes);      WritePrivateProfileStringA("Last session", "Minutes", v, p);
    WritePrivateProfileStringA("Last session", "CrashedOver", crashedOver ? "1" : "0", p);
}

// At launch: the file's low for this card, after weighing the last session.
static void PoolRecall()
{
    const char* p = g_files.memPath;
    char card[224], had[224] = "";
    PoolCard(card, sizeof(card));
    if (p[0]) GetPrivateProfileStringA("Memory", "Card", "", had, sizeof(had), p);
    if (strcmp(had, card))
    {
        if (had[0]) Log("TEXTURE POOL: a different card than last time (%s) - nothing remembered", had);
        g_pm.lowMB = g_pm.hold = 0;
    }
    else
    {
        g_pm.lowMB = GetPrivateProfileIntA("Memory", "LowMB", 0, p);
        g_pm.hold = GetPrivateProfileIntA("Memory", "Hold", 0, p);
        int last = GetPrivateProfileIntA("Last session", "LowMB", 0, p);
        int minutes = GetPrivateProfileIntA("Last session", "Minutes", 0, p);
        bool crashed = GetPrivateProfileIntA("Last session", "CrashedOver", 0, p) != 0;
        if (g_pm.lowMB > 0 && last > g_pm.lowMB && minutes >= POOL_RELAX_MIN && !crashed)
        {
            if (g_pm.hold > 0)
            {
                --g_pm.hold;
                Log("TEXTURE POOL: last session (%d min) stayed above %d MB, but a crash over the budget holds it (%d more)", minutes, g_pm.lowMB, g_pm.hold);
            }
            else
            {
                int was = g_pm.lowMB;
                g_pm.lowMB += (last - was) / 2;
                Log("TEXTURE POOL: last session (%d min) stayed above %d MB (low %d) - remembered low relaxed to %d MB", minutes, was, last, g_pm.lowMB);
            }
        }
    }
    g_pm.t0 = Now();
    PoolSave(false);
}

// The cap, or 0 until the card's numbers are in. The first call sets it from
// the budget or the remembered low, whichever is lower.
static int AutoPoolSize()
{
    if (g_autoPool) return g_autoPool;
    int mb = BudgetMB();
    if (mb <= 0) return 0;
    EnsureCs(g_pm.cs);
    EnterCriticalSection(&g_pm.cs.cs);
    if (!g_autoPool)
    {
        PoolRecall();
        g_pm.basisMB = g_pm.lowMB > 0 && g_pm.lowMB < mb ? g_pm.lowMB : mb;
        g_pm.sessLowNow = mb;
        char low[32] = "none";
        if (g_pm.lowMB > 0) _snprintf_s(low, sizeof(low), _TRUNCATE, "%d MB", g_pm.lowMB);
        Log("TEXTURE POOL: %d MB budget%s, remembered low %s - the game's %s.%s capped at %d", mb,
            g_cfg.fakeVramMB > 0 ? " (FakeVramMB)" : "", low, POOL_CLS, POOL_FLD, PoolCap(g_pm.basisMB));
        InterlockedExchange(&g_autoPool, PoolCap(g_pm.basisMB));
    }
    LeaveCriticalSection(&g_pm.cs.cs);
    return g_autoPool;
}

// Every second while the cap applies: true when the budget fell far enough to
// lower it (EngineThread then writes the new value). Also keeps the remembered
// low and the session in the file (a new low at once, else once a minute).
static bool PoolWatch(int tick)
{
    int mb = BudgetMB();
    if (mb <= 0 || !g_autoPool) return false;
    EnterCriticalSection(&g_pm.cs.cs);
    bool lowered = false, save = tick % 60 == 0;
    if (mb < g_pm.sessLowNow) g_pm.sessLowNow = mb;
    // Only while the game is the active window, and a few seconds after it becomes so: alt-tabbed, other
    // programs draw and the game's budget shrinks for a moment (the user's 4090, 11-02: 8266 -> 7377 MB).
    // Something that keeps eating memory (OBS, a browser) is still there once the game is back.
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId())
    {
        if (g_pm.activeFor >= 0) Log("TEXTURE POOL: the game isn't the active window - budget changes ignored until it's back");
        g_pm.activeFor = -1;
        g_pm.seen = 0;   // the 30 s hold starts over once it's back
        if (save) PoolSave(false);
        LeaveCriticalSection(&g_pm.cs.cs);
        return false;
    }
    if (g_pm.activeFor < 0) Log("TEXTURE POOL: the game is the active window again - budget counts in %d s", POOL_SETTLE_S);
    if (g_pm.activeFor < POOL_SETTLE_S)
    {
        if (g_pm.activeFor < 0) g_pm.activeFor = 0;
        ++g_pm.activeFor;
        if (save) PoolSave(false);
        LeaveCriticalSection(&g_pm.cs.cs);
        return false;
    }
    // The budget at launch reads high: Windows takes ~500 MB more once the game's full-size window is up (the
    // user's 4090, 11-02: 8266 -> ~7840 MB in every session, before any play). So falls count from the budget
    // after POOL_START_S s in the game, and only POOL_DIP_MB or more (play itself drifts ~300 MB).
    if (!g_pm.refMB)
    {
        if (++g_pm.settleFor < POOL_START_S)
        {
            if (save) PoolSave(false);
            LeaveCriticalSection(&g_pm.cs.cs);
            return false;
        }
        g_pm.refMB = mb;
        if (mb < g_pm.basisMB) g_pm.basisMB = mb;   // the cap stays where it is; falls count from here
        g_pm.seen = 0;
        Log("TEXTURE POOL: budget settled at %d MB after %d s in the game - a fall of %d MB or more lowers the cap",
            mb, POOL_START_S, POOL_DIP_MB);
    }
    if (mb <= g_pm.basisMB - POOL_DIP_MB && PoolCap(mb) < g_autoPool)
    {
        Log("TEXTURE POOL: budget fell to %d MB - cap %ld -> %d", mb, g_autoPool, PoolCap(mb));
        g_pm.basisMB = mb;
        InterlockedExchange(&g_autoPool, PoolCap(mb));
        lowered = true;
    }
    g_pm.ring[g_pm.seen++ % POOL_HOLD_S] = mb;
    if (g_pm.seen >= POOL_HOLD_S)
    {
        int held = 0;
        for (int i = 0; i < POOL_HOLD_S; ++i) if (g_pm.ring[i] > held) held = g_pm.ring[i];
        if (!g_pm.sessLow || held < g_pm.sessLow)
        {
            g_pm.sessLow = held;
            int ref = g_pm.lowMB > 0 && g_pm.lowMB < g_pm.refMB ? g_pm.lowMB : g_pm.refMB;
            if (held <= ref - POOL_DIP_MB)
            {
                Log("TEXTURE POOL: budget at or under %d MB for %d s - remembered for the next launches", held, POOL_HOLD_S);
                g_pm.lowMB = held;
                save = true;
            }
        }
    }
    if (save) PoolSave(false);
    LeaveCriticalSection(&g_pm.cs.cs);
    return lowered;
}

// The crash file: a crash over the budget remembers the session's lowest
// second and holds it for two sessions.
static void PoolCrashed()
{
    DXGI_QUERY_VIDEO_MEMORY_INFO m = {};
    if (!g_autoPool || !MemoryInfo(true, m) || m.CurrentUsage <= m.Budget) return;
    EnterCriticalSection(&g_pm.cs.cs);
    if (g_pm.sessLowNow > 0 && (!g_pm.lowMB || g_pm.sessLowNow < g_pm.lowMB)) g_pm.lowMB = g_pm.sessLowNow;
    g_pm.hold = 2;
    PoolSave(true);
    LeaveCriticalSection(&g_pm.cs.cs);
    Log("TEXTURE POOL: crashed over the budget - %d MB remembered, held for two sessions", g_pm.lowMB);
}

// Whether the cap applies to this [Engine] list: [Fix] on and no PoolSize line.
static bool AutoPoolWanted(const decltype(g_cfg.engine)& list, int n)
{
    if (!g_cfg.suballocate || !g_cfg.autoPool) return false;
    for (int i = 0; i < n; ++i) if (!strcmp(list[i].cls, POOL_CLS) && !strcmp(list[i].fld, POOL_FLD)) return false;
    return n < 16;
}

static DWORD WINAPI EngineThread(LPVOID)
{
    static EngineSlot slots[16], next[16];
    int n = 0;
    bool poolPending = false;   // the cap is wanted but the card's numbers aren't in yet
    for (int w = 0; w < 600 && !DeviceReady(); ++w) Sleep(100);
    Sleep(5000);
    ImgInit();
    for (int tick = 0;; ++tick)
    {
        if (InterlockedExchange(&g_engineDirty, 0))
        {
            decltype(g_cfg.engine) want;
            EnsureCs(g_engineCs);
            EnterCriticalSection(&g_engineCs.cs);
            int nw = g_cfg.nEngine;
            memcpy(want, g_cfg.engine, sizeof(want));
            LeaveCriticalSection(&g_engineCs.cs);
            poolPending = false;
            if (AutoPoolWanted(want, nw))
            {
                if (int cap = AutoPoolSize())
                {
                    auto& e = want[nw++];
                    strcpy_s(e.cls, sizeof(e.cls), POOL_CLS);
                    strcpy_s(e.fld, sizeof(e.fld), POOL_FLD);
                    _snprintf_s(e.val, sizeof(e.val), _TRUNCATE, "%d", cap);
                    e.cap = true;
                }
                else poolPending = true;
            }
            bool taken[16] = {};
            int nn = 0;
            for (int i = 0; i < nw; ++i)
            {
                EngineSlot& s = next[nn++];
                int j = 0;
                while (j < n && (taken[j] || !SameSetting(slots[j].r, want[i].cls, want[i].fld))) ++j;
                if (j < n)
                {
                    // kept: a new value is written at once; objects and originals stay
                    taken[j] = true;
                    s = slots[j];
                    s.r.cap = want[i].cap;
                    if (strcmp(s.r.val, want[i].val))
                    {
                        strncpy_s(s.r.val, sizeof(s.r.val), want[i].val, _TRUNCATE);
                        s.restored = 0;
                        Log2("ENGINE: %s.%s = %s (live)", s.r.cls, s.r.fld, s.r.val);
                        if (s.resolved && EncodeSetting(s.r)) ApplySetting(s.r, "ENGINE: set");
                    }
                    continue;
                }
                s = EngineSlot();
                strncpy_s(s.r.cls, sizeof(s.r.cls), want[i].cls, _TRUNCATE);
                strncpy_s(s.r.fld, sizeof(s.r.fld), want[i].fld, _TRUNCATE);
                strncpy_s(s.r.val, sizeof(s.r.val), want[i].val, _TRUNCATE);
                s.r.cap = want[i].cap;
                s.addedTick = tick;
                if (tick) Log2("ENGINE: %s.%s = %s added (live)", s.r.cls, s.r.fld, s.r.val);
            }
            for (int j = 0; j < n; ++j)
            {
                if (taken[j]) continue;
                bool ours = SettingWritten(slots[j].r);
                Log2("ENGINE: %s.%s taken out (live)%s", slots[j].r.cls, slots[j].r.fld,
                    ours ? " - the game's own value goes back" : " - it was never changed");
                if (ours) PutBackSetting(slots[j].r, "ENGINE: put back");
            }
            memcpy(slots, next, sizeof(slots));
            n = nn;
        }
        if (poolPending && AutoPoolSize()) InterlockedExchange(&g_engineDirty, 1);   // added next tick
        if (!poolPending && g_autoPool && PoolWatch(tick)) InterlockedExchange(&g_engineDirty, 1);   // lowered: written next tick
        for (int i = 0; i < n; ++i)
        {
            EngineSlot& s = slots[i];
            int age = tick - s.addedTick;
            if (!s.resolved)
            {
                // objects can appear late: every 5 s for two minutes
                if (s.tries >= 24 || age % 5) continue;
                bool last = ++s.tries == 24;
                if (ResolveSetting(s.r, "ENGINE", !last))
                {
                    s.resolved = true;
                    if (ApplySetting(s.r, "ENGINE: set") == 0 && !s.r.cap) Log("ENGINE: %s.%s already %s", s.r.cls, s.r.fld, s.r.val);
                }
                else if (last || !s.r.width)   // !width: no such class, field or writable type
                {
                    s.tries = 24;
                    Log("ENGINE: %s.%s NOT applied - the game keeps its own value", s.r.cls, s.r.fld);
                }
                continue;
            }
            // kept: the engine may write its own value back
            if (age % 2 || s.restored >= 50) continue;
            int done = ApplySetting(s.r, "ENGINE: restored");
            if (done < 0)
            {
                Log("ENGINE: %s.%s object no longer readable - finding it again", s.r.cls, s.r.fld);
                if (ResolveSetting(s.r, "ENGINE")) ApplySetting(s.r, "ENGINE: set");
                continue;
            }
            if (done > 0 && ++s.restored >= 50)
                Log("ENGINE: %s.%s keeps being reset by the game - no longer enforced", s.r.cls, s.r.fld);
        }
        WaitForSingleObject(g_engineWake, 1000);
    }
}

// Some engine settings are read once, while the engine starts (the loader's
// FlurryLoaderSettings.MaxAsyncIoReads: a live write changed nothing, 10/19),
// so [Engine] is also enforced from the moment the mod loads: find the objects
// as soon as they exist, then rewrite any value the engine's config sets over
// ours, every millisecond for the first minute (logged with times). After
// that EngineThread keeps them as usual.
static DWORD WINAPI EarlyEngineThread(LPVOID)
{
    static SettingRef refs[16];
    int n = g_cfg.nEngine;
    bool found[16] = {}, failed[16] = {}, haveRec[16] = {};
    for (int i = 0; i < n; ++i)
    {
        refs[i] = SettingRef();
        strncpy_s(refs[i].cls, sizeof(refs[i].cls), g_cfg.engine[i].cls, _TRUNCATE);
        strncpy_s(refs[i].fld, sizeof(refs[i].fld), g_cfg.engine[i].fld, _TRUNCATE);
        strncpy_s(refs[i].val, sizeof(refs[i].val), g_cfg.engine[i].val, _TRUNCATE);
    }
    if (AutoPoolWanted(g_cfg.engine, n))
    {
        // the texture pool cap: its value comes once the card's numbers are in
        refs[n] = SettingRef();
        strcpy_s(refs[n].cls, sizeof(refs[n].cls), POOL_CLS);
        strcpy_s(refs[n].fld, sizeof(refs[n].fld), POOL_FLD);
        refs[n++].cap = true;
    }
    ImgInit();
    LONGLONG t0 = Now(), until = t0 + g_qpcFreq * 60;
    int rewrites[16] = {}, scans[16] = {};
    LONGLONG lastScan[16] = {};
    while (Now() < until)
    {
        bool searching = false;
        for (int i = 0; i < n; ++i)
        {
            if (failed[i]) continue;
            if (refs[i].cap && (!refs[i].val[0] || atoi(refs[i].val) > g_autoPool))
            {
                int cap = AutoPoolSize();
                if (!cap) continue;
                _snprintf_s(refs[i].val, sizeof(refs[i].val), _TRUNCATE, "%d", cap);
                if (found[i]) EncodeSetting(refs[i]);   // lowered since: the new value from now on
            }
            if (!found[i])
            {
                searching = true;
                if (!haveRec[i])
                {
                    if (!(haveRec[i] = FindTypeRecord(refs[i].cls) != NULL)) continue;   // type info not filled in yet
                    Log("EARLY: %s type info readable at %.0f ms", refs[i].cls, Ms(Now() - g_qpc0));
                }
                LONGLONG s0 = Now();
                bool ok = ResolveSetting(refs[i], "EARLY", true);
                if (++scans[i] <= 3 || ok)
                    Log("EARLY: %s scan %d took %.0f ms (%s)", refs[i].cls, scans[i], Ms(Now() - s0), ok ? "found" : "not yet");
                if (!ok)
                {
                    if (!refs[i].width && refs[i].type[0]) failed[i] = true;   // a type we don't write
                    continue;
                }
                found[i] = true;
                Log("EARLY: %s.%s found %d object%s %.0f ms after the mod loaded", refs[i].cls, refs[i].fld, refs[i].k,
                    refs[i].k == 1 ? "" : "s", Ms(Now() - g_qpc0));
            }
            // more copies can appear later (Dx12DisplaySettings: one at 0.3 s, the
            // one the game uses after that, 10/19): look again 4x a second
            if (refs[i].k < 4 && Now() - lastScan[i] > g_qpcFreq / 4 && Now() - t0 < g_qpcFreq * 30)
            {
                lastScan[i] = Now();
                SettingRef more = refs[i];
                if (ResolveSetting(more, "EARLY", true) && more.k > refs[i].k)
                {
                    Log("EARLY: %s.%s now %d objects (%.0f ms)", refs[i].cls, refs[i].fld, more.k, Ms(Now() - g_qpc0));
                    refs[i] = more;
                }
            }
            int done = ApplySetting(refs[i], "EARLY: set");
            if (done > 0 && ++rewrites[i] <= 20)
                Log("EARLY: %s.%s written at %.1f ms", refs[i].cls, refs[i].fld, Ms(Now() - g_qpc0));
            if (done < 0) found[i] = false;
        }
        Sleep(searching ? 5 : 1);
    }
    for (int i = 0; i < n; ++i)
    {
        Log("EARLY: %s.%s %s, %d write%s in the first minute", refs[i].cls, refs[i].fld,
            found[i] ? "kept" : "never found", rewrites[i], rewrites[i] == 1 ? "" : "s");
        if (refs[i].cap && !found[i] && !rewrites[i])
            Log("TEXTURE POOL: NOT applied - the game's %s.%s was never found, so the cap above didn't take effect", refs[i].cls, refs[i].fld);
    }
    return 0;
}

// ----------------------------------------------------------------------------
// The development probe: glidepath_probe.dll beside the .asi holds
// reverse-engineering code that changes often (now: the settings inspector,
// see probe.cpp). This thread watches the file; each new version is copied
// to %TEMP%, loaded, run once (ProbeRun) and unloaded, so a probe runs in
// the live game without a restart. [Advanced] Probe = 1 turns it on.
// ----------------------------------------------------------------------------
struct ProbeApi
{
    void (*log)(const char* line);
    LONGLONG qpcFreq;
};
typedef void (*PFN_ProbeRun)(const ProbeApi*);
static void ProbeLog(const char* line) { Log("%s", line); }

static DWORD WINAPI ProbeWatchThread(LPVOID)
{
    char src[MAX_PATH];
    strncpy_s(src, sizeof(src), g_files.logPath, _TRUNCATE);
    char* slash = strrchr(src, '\\');
    if (!slash) return 0;
    strcpy_s(slash + 1, src + sizeof(src) - slash - 1, "glidepath_probe.dll");
    Sleep(20000);   // past the boot-time config parse
    FILETIME last = {};
    int gen = 0;
    for (;; Sleep(1000))
    {
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (!GetFileAttributesExA(src, GetFileExInfoStandard, &fa) || !CompareFileTime(&fa.ftLastWriteTime, &last)) continue;
        Sleep(500);   // let whoever is writing it finish
        if (!GetFileAttributesExA(src, GetFileExInfoStandard, &fa)) continue;
        last = fa.ftLastWriteTime;
        char dst[MAX_PATH];
        GetTempPathA(MAX_PATH, dst);
        char name[64];
        _snprintf_s(name, sizeof(name), _TRUNCATE, "glidepath_probe_%lu_%d.dll", GetCurrentProcessId(), ++gen);
        strcat_s(dst, sizeof(dst), name);
        if (!CopyFileA(src, dst, FALSE)) { Log("PROBE: copy FAILED (%lu)", GetLastError()); continue; }
        HMODULE h = LoadLibraryA(dst);
        PFN_ProbeRun run = h ? (PFN_ProbeRun)GetProcAddress(h, "ProbeRun") : NULL;
        Log("PROBE: generation %d %s", gen, run ? "loaded, running" : "could not be loaded");
        LONGLONG t0 = Now();
        if (run)
        {
            ProbeApi api = { ProbeLog, g_qpcFreq };
            run(&api);
        }
        if (h) FreeLibrary(h);
        DeleteFileA(dst);
        Log("PROBE: generation %d finished in %.0f ms, unloaded", gen, Ms(Now() - t0));
    }
}

// ----------------------------------------------------------------------------
// The device: found when the game creates it, or created by us if the game
// beat the hook (D3D12 returns the one device per adapter either way).
// ----------------------------------------------------------------------------
typedef HRESULT (WINAPI* PFN_D3D12CreateDevice)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
static PFN_D3D12CreateDevice o_D3D12CreateDevice;      // the d3d12.dll the mod's LoadLibrary found
static PFN_D3D12CreateDevice o_D3D12CreateDeviceSys;   // Windows' own, when that was a replacement (I16)
static volatile LONG g_foreignCalls = 0;               // calls the replacement's export saw
// g_devicePatched: defined before the Direct3D 11 setup (0.6.2), which checks it
static bool DeviceReady() { return g_devicePatched != 0; }

// ----------------------------------------------------------------------------
// GPU queues (diagnostic). ETW at the lift (10/19): with the same submission
// rate, the three main render contexts' work took 0.62 ms per packet at the
// boundary against 0.12 in quiet play, while one other context went from 30
// to 88 submissions a second. Which queues those are, and whether one waits on
// another, is not in the trace. So every command queue the game creates is
// logged (type, priority), and ExecuteCommandLists, Signal and Wait are counted
// per queue; a QUEUES line every half second gives each queue's submissions, command
// lists and GPU-side waits, and which queue's fence each wait was for.
// The queue methods are hooked on their code (MinHook), as Present is: overlays
// patch command queue vtables too.
// ----------------------------------------------------------------------------
static const int MAX_QUEUES = 16;
struct QueueInfo
{
    void*         q;
    int           type, prio;
    volatile LONG submits, lists, signals, waits;
    volatile LONG waitOn[MAX_QUEUES + 1];   // waits per signalling queue (last = unknown)
};
static QueueInfo     g_queues[MAX_QUEUES];
static volatile LONG g_nQueues = 0;
static volatile LONG g_queueHooks = 0;

// fence -> the queue that signalled it last (a small open table)
struct FenceOwner { void* fence; volatile LONG queue; };
static FenceOwner g_fences[256];

typedef HRESULT (STDMETHODCALLTYPE* PFN_CreateCommandQueue)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CreateCommandQueue1)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, REFIID, void**);
typedef void    (STDMETHODCALLTYPE* PFN_ExecuteCommandLists)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
typedef HRESULT (STDMETHODCALLTYPE* PFN_QueueFence)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
static PFN_CreateCommandQueue  o_CreateCommandQueue = NULL;
static PFN_CreateCommandQueue1 o_CreateCommandQueue1 = NULL;
static PFN_ExecuteCommandLists o_ExecuteCommandLists = NULL;
static PFN_QueueFence          o_Signal = NULL, o_Wait = NULL;

static int QueueIndex(void* q)
{
    LONG n = g_nQueues; if (n > MAX_QUEUES) n = MAX_QUEUES;
    for (int i = 0; i < n; ++i) if (g_queues[i].q == q) return i;
    return -1;
}

static FenceOwner* FenceSlot(void* fence, bool add)
{
    UINT64 h = ((UINT64)fence >> 4) * 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 256; ++i)
    {
        FenceOwner& f = g_fences[(h + i) & 255];
        if (f.fence == fence) return &f;
        if (!f.fence)
        {
            if (!add) return NULL;
            if (InterlockedCompareExchangePointer((void* volatile*)&f.fence, fence, NULL) == NULL) { f.queue = -1; return &f; }
            if (f.fence == fence) return &f;
        }
    }
    return NULL;
}

static void STDMETHODCALLTYPE h_ExecuteCommandLists(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    int i = QueueIndex(q);
    InterlockedIncrement(&g_submitsAll);
    if (i >= 0) { InterlockedIncrement(&g_queues[i].submits); InterlockedAdd(&g_queues[i].lists, (LONG)n); }
    if (OverlayWanted() && (i < 0 || g_queues[i].type == D3D12_COMMAND_LIST_TYPE_DIRECT)) OverlayNoteQueue(q);
    if (LatencyWanted() && (i < 0 || g_queues[i].type == D3D12_COMMAND_LIST_TYPE_DIRECT)) LatencyNoteQueue(q);   // GLIDEPATH 0.6.2
    if (i < 0 || g_queues[i].type == D3D12_COMMAND_LIST_TYPE_DIRECT) BenchNoteDirectQueue(q);   // GLIDEPATH 0.6.9: [Benchmark] frame dumps wait for this queue
    if ((g_rtQueued > 0 || g_rtInFlight) && q != g_rtQ)   // GLIDEPATH 0.4: pooled render targets are initialized first
        RtInitFlush(q, i >= 0 && g_queues[i].type == D3D12_COMMAND_LIST_TYPE_DIRECT);
    GpuDiagSubmitScope(+1);   // GLIDEPATH 0.6.9: [Diagnostics] DriverCallLog tells the driver's calls made here apart
    if (i >= 0 && GpuTimeWanted()) GpuTimeExecute(q, (D3D12_COMMAND_LIST_TYPE)g_queues[i].type, i, n, lists, o_ExecuteCommandLists);   // GLIDEPATH 0.6.9: [Diagnostics] GpuTimer
    else o_ExecuteCommandLists(q, n, lists);
    GpuDiagSubmitScope(-1);
}

static HRESULT STDMETHODCALLTYPE h_Signal(ID3D12CommandQueue* q, ID3D12Fence* fence, UINT64 v)
{
    int i = QueueIndex(q);
    if (i >= 0)
    {
        InterlockedIncrement(&g_queues[i].signals);
        if (FenceOwner* f = FenceSlot(fence, true)) InterlockedExchange(&f->queue, i);
    }
    return o_Signal(q, fence, v);
}

static HRESULT STDMETHODCALLTYPE h_Wait(ID3D12CommandQueue* q, ID3D12Fence* fence, UINT64 v)
{
    int i = QueueIndex(q);
    if (i >= 0)
    {
        InterlockedIncrement(&g_queues[i].waits);
        FenceOwner* f = FenceSlot(fence, false);
        LONG from = f ? f->queue : -1;
        InterlockedIncrement(&g_queues[i].waitOn[from >= 0 && from < MAX_QUEUES ? from : MAX_QUEUES]);
    }
    return o_Wait(q, fence, v);
}

static const char* QueueType(int t)
{
    switch (t)
    {
    case D3D12_COMMAND_LIST_TYPE_DIRECT:  return "DIRECT";
    case D3D12_COMMAND_LIST_TYPE_COMPUTE: return "COMPUTE";
    case D3D12_COMMAND_LIST_TYPE_COPY:    return "COPY";
    default:                              return "OTHER";
    }
}

static void HookQueueMethods(void* queue)
{
    if (InterlockedExchange(&g_queueHooks, 1)) return;
    void** vt = *(void***)queue;
    struct { int idx; void* det; void** orig; const char* name; } m[] = {
        { VT_Q_ExecuteCommandLists, (void*)h_ExecuteCommandLists, (void**)&o_ExecuteCommandLists, "ExecuteCommandLists" },
        { VT_Q_Signal,              (void*)h_Signal,              (void**)&o_Signal,              "Signal" },
        { VT_Q_Wait,                (void*)h_Wait,                (void**)&o_Wait,                "Wait" },
    };
    char ok[160] = {};
    HookLock lock;
    for (auto& x : m)
    {
        MH_STATUS s = MH_CreateHook(vt[x.idx], x.det, x.orig);
        if (s == MH_OK) s = MH_EnableHook(vt[x.idx]);
        strcat_s(ok, sizeof(ok), ok[0] ? ", " : "");
        strcat_s(ok, sizeof(ok), x.name);
        if (s != MH_OK) { strcat_s(ok, sizeof(ok), " ("); strcat_s(ok, sizeof(ok), MH_StatusToString(s)); strcat_s(ok, sizeof(ok), ")"); }
    }
    Log("QUEUE: hooked %s on the queues' code", ok);
}

static void NoteQueue(ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* d, void* q)
{
    if (!q || !d) return;
    // the pools follow the game's queues (SubWatchQueue); the mod's probe isn't one
    ID3D12CommandQueue* queue = NULL;
    if (!t_probeQueue && SUCCEEDED(((IUnknown*)q)->QueryInterface(IID_PPV_ARGS(&queue))))
    {
        InterlockedIncrement(&g_gameQueues);
        PsoGameQueueReady();
        SubWatchQueue(dev, queue);
        queue->Release();
    }
    LONG i = InterlockedIncrement(&g_nQueues) - 1;
    if (i >= MAX_QUEUES) { Log("QUEUE: more than %d queues; the rest are not counted", MAX_QUEUES); return; }
    g_queues[i].type = d->Type; g_queues[i].prio = d->Priority;
    g_queues[i].q = q;
    Log("QUEUE %ld: %s, priority %d, flags 0x%X, node mask 0x%X", i, QueueType(d->Type), d->Priority,
        (unsigned)d->Flags, d->NodeMask);
    HookQueueMethods(q);
}

// [Advanced] RaiseDirectQueue / [Fix] RaiseCopyQueue = 1 create the game's DIRECT
// (graphics) / COPY queues at HIGH priority (experiments; priority is fixed
// when a queue is created). The QUEUES lines at the lift (10/19): at the
// boundary the copy queue goes from 0 to 60-160 submissions a second and the
// graphics queue's GPU-side waits rise by about one per upload, so a faster
// copy queue may mean less waiting for the frame.
static const D3D12_COMMAND_QUEUE_DESC* QueueDesc(const D3D12_COMMAND_QUEUE_DESC* d, D3D12_COMMAND_QUEUE_DESC& copy)
{
    if (!d || d->Priority != D3D12_COMMAND_QUEUE_PRIORITY_NORMAL) return d;
    bool raise = (d->Type == D3D12_COMMAND_LIST_TYPE_DIRECT && g_cfg.raiseDirectQueue) ||
                 (d->Type == D3D12_COMMAND_LIST_TYPE_COPY && g_cfg.raiseCopyQueue);
    if (!raise) return d;
    copy = *d;
    copy.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    return &copy;
}

static HRESULT STDMETHODCALLTYPE h_CreateCommandQueue(ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* d, REFIID riid, void** pp)
{
    D3D12_COMMAND_QUEUE_DESC copy;
    d = QueueDesc(d, copy);
    HRESULT hr = o_CreateCommandQueue(dev, d, riid, pp);
    if (SUCCEEDED(hr) && pp) NoteQueue(dev, d, *pp);
    return hr;
}

static HRESULT STDMETHODCALLTYPE h_CreateCommandQueue1(ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* d, REFIID creator, REFIID riid, void** pp)
{
    D3D12_COMMAND_QUEUE_DESC copy;
    d = QueueDesc(d, copy);
    HRESULT hr = o_CreateCommandQueue1(dev, d, creator, riid, pp);
    if (SUCCEEDED(hr) && pp) NoteQueue(dev, d, *pp);
    return hr;
}

// Two lines a second: each active queue's submissions, command lists, signals
// and GPU-side waits (and whose fence they waited for).
static DWORD WINAPI QueueStatsThread(LPVOID)
{
    LONG seenPresents = 0, seenSubmits = 0;
    int quiet = 0;          // half-seconds with work submitted but no Present through the hooks
    bool warned = false;
    for (;;)
    {
        Sleep(500);
        PresentHookCheck();   // GLIDEPATH 0.4: Present's hook overwritten -> kernel frame timing
        {
            static bool told = false;
            LONG k = g_kmtKind;
            if (!told && g_kmtFrames && k >= 0)
            {
                told = true;
                Log("FRAMES: timing frames at %s (calls so far: Present %ld, MPO %ld, MPO2 %ld, MPO3 %ld, HwQueue %ld, BltHwQueue %ld)",
                    KMT_PRESENT_FNS[k], g_kmtCalls[0], g_kmtCalls[1], g_kmtCalls[2], g_kmtCalls[3], g_kmtCalls[4], g_kmtCalls[5]);
            }
        }
        {   // the Present watchdog: the game keeps submitting work but no frame reaches the hooks
            LONG pc = g_presentCalls, sc = g_submitsAll;
            if (pc != seenPresents)
            {
                if (warned)
                    Log("FRAMES: Present is reaching the mod again (after %.0f s without) - frame lines resume", quiet / 2.0);
                warned = false; quiet = 0;
            }
            else if (pc > 0 && sc != seenSubmits && ++quiet == 20 && !warned)   // armed by the first frame: startup work comes before it
            {
                char mod[MAX_PATH] = "none"; UINT_PTR base = 0;
                void* last = g_lastPresentCaller;
                if (last) ModuleOf(last, mod, sizeof(mod), &base);
                const char* m = strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod;
                Log("FRAMES: no Present through the mod's hooks for 10 s while the game keeps submitting work (%ld Presents "
                    "seen in all) - no frame lines from here; the last Present came from %s+0x%llX", pc, m,
                    (unsigned long long)(last ? (UINT_PTR)last - base : 0));
                warned = true;
                if (!InterlockedExchange(&g_kmtFrames, 1)) Log("FRAMES: frames are timed at the kernel present call from here");
            }
            seenPresents = pc; seenSubmits = sc;
        }
        LONG n = g_nQueues; if (n > MAX_QUEUES) n = MAX_QUEUES;
        if (!n || g_cfg.logging < 2) continue;
        char line[1024]; int p = 0; line[0] = 0;
        for (int i = 0; i < n; ++i)
        {
            QueueInfo& q = g_queues[i];
            LONG s = InterlockedExchange(&q.submits, 0), l = InterlockedExchange(&q.lists, 0);
            LONG sg = InterlockedExchange(&q.signals, 0), w = InterlockedExchange(&q.waits, 0);
            char on[160]; int op = 0; on[0] = 0;
            for (int k = 0; k <= MAX_QUEUES; ++k)
            {
                LONG c = InterlockedExchange(&q.waitOn[k], 0);
                if (!c) continue;
                if (k < MAX_QUEUES) op += _snprintf_s(on + op, sizeof(on) - op, _TRUNCATE, "%s%ld on Q%d", op ? " " : "", c, k);
                else op += _snprintf_s(on + op, sizeof(on) - op, _TRUNCATE, "%s%ld on a fence no queue signalled", op ? " " : "", c);
            }
            if (!s && !sg && !w) continue;
            p += _snprintf_s(line + p, sizeof(line) - p, _TRUNCATE, "%sQ%d %.1s %ld/%ld s%ld w%ld%s%s%s",
                             p ? " | " : "", i, QueueType(q.type), s, l, sg, w, on[0] ? " (" : "", on, on[0] ? ")" : "");
        }
        if (p) Log2("QUEUES at %.0f s (submits/lists, signals, waits): %s", Ms(Now() - g_qpc0) / 1000.0, line);
    }
}

// ----------------------------------------------------------------------------
// The test mode: glidepath_test.txt in the game folder lists runs, one
// per launch, so a tester's whole test is that file and the released mod:
//   [Test]  Next = 1, Seconds = 300 (a launch without a crash ends then),
//           optional Folder (where results go; the desktop otherwise), and any
//           settings for every run
//   [Run1]  Name = what it tries, then its settings: any ini key (Suballocate,
//           RaiseCopyQueue, CrashInfo, DebugLayer, ...), Class.Field = value
//           lines (replacing the ini's), Engine = 0 (no [Engine] lines and no
//           texture pool cap), and the pools' insides: PoolGpu, PoolCpu,
//           PoolKinds, PoolNoUav, PoolHeapOnly, SkipResidency, ZeroedHeaps,
//           NoPrewarm, NoGrower (TestRun); Seconds (this launch's length);
//           AfterMark: end this many seconds after the mark key instead (a
//           later press restarts it; Seconds is the limit until a first press);
//           SqueezeMB + SqueezeAt: take that much graphics memory that many
//           seconds in, as another program (OBS, a browser) would - the game's
//           budget falls by it (the texture pool test)
// Settings go [Test] then [RunN] over the player's ini, which isn't changed.
// A GPU crash, or Seconds without one, ends a launch with a box saying what
// to do next, and the result, the log and any crash report go to "Glidepath
// Patch test" on the desktop. A launch that ends without a result (the game
// closed early) runs again, once. After the last run Next is 0, the folder is
// zipped and the mod runs as the ini says. A run with DebugLayer = 1 is
// skipped where Windows' Graphics Tools aren't installed.
// ----------------------------------------------------------------------------
static void PtCopy(const char* from, const char* name)
{
    char to[MAX_PATH];
    _snprintf_s(to, sizeof(to), _TRUNCATE, "%s%s", g_pt.out, name);
    FILE* in = _fsopen(from, "rb", _SH_DENYNO);   // the log is open for writing
    FILE* out = NULL;
    if (in && fopen_s(&out, to, "wb") == 0 && out)
    {
        char buf[65536];
        size_t got;
        while ((got = fread(buf, 1, sizeof(buf), in)) > 0) fwrite(buf, 1, got, out);
    }
    if (out) fclose(out);
    if (in) fclose(in);
}

// A run's name and its keys that aren't ini settings, from the file.
static TestRun PtRunName(int n)
{
    TestRun r;
    char sec[16];
    _snprintf_s(sec, sizeof(sec), _TRUNCATE, "Run%d", n);
    GetPrivateProfileStringA(sec, "Name", sec, r.name, sizeof(r.name), g_pt.state);
    auto key = [&](const char* k, int def) {
        return GetPrivateProfileIntA(sec, k, GetPrivateProfileIntA("Test", k, def, g_pt.state), g_pt.state);
    };
    r.def = key("PoolGpu", 1) != 0;
    r.host = key("PoolCpu", 1) != 0;
    r.kinds = key("PoolKinds", 3) & 3;
    r.noUav = key("PoolNoUav", 0) != 0;
    r.heapOnly = key("PoolHeapOnly", 0);
    r.skipResidency = key("SkipResidency", 0) != 0;
    r.zeroed = key("ZeroedHeaps", 0) != 0;
    r.noPrewarm = key("NoPrewarm", 0) != 0;
    r.noGrower = key("NoGrower", 0) != 0;
    r.seconds = GetPrivateProfileIntA(sec, "Seconds", 0, g_pt.state);
    r.afterMark = key("AfterMark", 0);
    r.squeezeMB = key("SqueezeMB", 0);
    r.squeezeAt = key("SqueezeAt", 120);
    return r;
}

// One test's result: a line in results.txt and the state file, the files copied, and on to the next test.
static void PtRecord(int n, const char* result, const char* crashPath, bool copyLog = true)
{
    char line[1200], key[8], name[64];
    _snprintf_s(line, sizeof(line), _TRUNCATE, "Test %d of %d (%s): %s", n, g_pt.count, PtRunName(n).name, result);
    char path[MAX_PATH];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%sresults.txt", g_pt.out);
    FILE* f = _fsopen(path, "a", _SH_DENYNO);
    if (f) { fprintf(f, "%s\n", line); fclose(f); }
    _snprintf_s(key, sizeof(key), _TRUNCATE, "%d", n);
    WritePrivateProfileStringA("Results", key, result, g_pt.state);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "test %d log.txt", n);
    if (copyLog) PtCopy(g_files.logPath, name);
    if (crashPath)
    {
        _snprintf_s(name, sizeof(name), _TRUNCATE, "test %d crash report.txt", n);
        PtCopy(crashPath, name);
    }
    _snprintf_s(key, sizeof(key), _TRUNCATE, "%d", n < g_pt.count ? n + 1 : 0);
    WritePrivateProfileStringA("Test", "Next", key, g_pt.state);
    WritePrivateProfileStringA("Test", "Running", "0", g_pt.state);
    WritePrivateProfileStringA("Test", "Tries", "0", g_pt.state);
    Log("POOL TEST: %s", line);
}

static void PtBox(const char* text)
{
    MessageBoxA(NULL, text, "Glidepath test", MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
}
// After the last test: the folder zipped beside itself with Windows' own tar
// (in Windows 10 1803 and later), so the tester sends one file. False: no zip.
static bool PtZip(char* zip, size_t size)
{
    char parent[MAX_PATH];
    strcpy_s(parent, sizeof(parent), g_pt.out);
    size_t n = strlen(parent);
    if (n && parent[n - 1] == '\\') parent[n - 1] = 0;
    char* name = strrchr(parent, '\\');
    if (!name) return false;
    *name++ = 0;   // parent: the desktop; name: the folder's
    _snprintf_s(zip, size, _TRUNCATE, "%s\\%s.zip", parent, name);
    DeleteFileA(zip);
    char sys[MAX_PATH], cmd[4 * MAX_PATH];
    if (!GetSystemDirectoryA(sys, MAX_PATH)) return false;
    _snprintf_s(cmd, sizeof(cmd), _TRUNCATE, "\"%s\\tar.exe\" -a -c -f \"%s\" -C \"%s\" \"%s\"", sys, zip, parent, name);
    STARTUPINFOA si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return false;
    DWORD waited = WaitForSingleObject(pi.hProcess, 30000), code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    bool ok = waited == WAIT_OBJECT_0 && code == 0 && GetFileAttributesA(zip) != INVALID_FILE_ATTRIBUTES;
    Log("POOL TEST: results %s", ok ? "zipped" : "NOT zipped (the folder is still there)");
    return ok;
}

// The last box's text, once the results are zipped (or not).
static void PtDoneText(char* text, size_t size)
{
    char zip[MAX_PATH];
    bool zipped = PtZip(zip, sizeof(zip));
    _snprintf_s(text, size, _TRUNCATE, "That was the last test - thank you!\n\n%s\n\nThe mod is back to your normal settings now.",
        zipped ? "Everything is in \"Glidepath test.zip\" on your desktop. Please send that file."
               : "Everything is in the \"Glidepath test\" folder on your desktop. Please send that folder "
                 "(right-click it > Send to > Compressed (zipped) folder, and send the zip).");
}
static DWORD WINAPI PtDoneBox(LPVOID)
{
    char text[768];
    PtDoneText(text, sizeof(text));
    PtBox(text);
    return 0;
}

// The debug-layer test: D3D12's validation, switched on before the game makes
// its device. Its errors and warnings go to the log every 100 ms and before a
// crash report, each kind of message 5 times at most (one bad call a frame
// would bury the rest). results.txt gets the first error about heaps or placed
// resources - the pools' side - and the first error of any kind.
struct PtDebug
{
    SRWLOCK          lock = SRWLOCK_INIT;
    ID3D12InfoQueue* q = NULL;
    bool             on = false;
    volatile LONG    errors = 0, warnings = 0;
    char             first[200] = "", firstPool[200] = "";   // for results.txt
    struct { D3D12_MESSAGE_ID id; int n; } seen[256] = {};    // lines logged per kind of message
};
static PtDebug g_ptd;

static bool PtGraphicsTools()
{
    char path[MAX_PATH];
    UINT n = GetSystemDirectoryA(path, MAX_PATH);
    if (!n || n >= MAX_PATH - 24) return false;
    strcat_s(path, sizeof(path), "\\d3d12SDKLayers.dll");
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

static void PtEnableDebugLayer()
{
    typedef HRESULT (WINAPI* PFN_DEBUG)(REFIID, void**);
    PFN_DEBUG getDebug = (PFN_DEBUG)GetProcAddress(GetModuleHandleA("d3d12.dll"), "D3D12GetDebugInterface");
    ID3D12Debug* d = NULL;
    if (getDebug && SUCCEEDED(getDebug(IID_PPV_ARGS(&d))) && d)
    {
        d->EnableDebugLayer();
        d->Release();
        g_ptd.on = true;
        Log("POOL TEST: D3D12 debug layer on");
    }
    else Log("POOL TEST: the D3D12 debug layer could not be switched on");
}

static void PtDrain()
{
    AcquireSRWLockExclusive(&g_ptd.lock);
    if (ID3D12InfoQueue* q = g_ptd.q)
    {
        UINT64 n = q->GetNumStoredMessages();
        for (UINT64 i = 0; i < n; ++i)
        {
            SIZE_T len = 0;
            if (FAILED(q->GetMessage(i, NULL, &len)) || !len) continue;
            D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
            if (m && SUCCEEDED(q->GetMessage(i, m, &len)))
            {
                bool err = m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR, warn = m->Severity == D3D12_MESSAGE_SEVERITY_WARNING;
                if (err) InterlockedIncrement(&g_ptd.errors); else if (warn) InterlockedIncrement(&g_ptd.warnings);
                if (err && !g_ptd.first[0]) strncpy_s(g_ptd.first, sizeof(g_ptd.first), m->pDescription, _TRUNCATE);
                if (err && !g_ptd.firstPool[0] && (strstr(m->pDescription, "Heap") || strstr(m->pDescription, "Placed") ||
                                                   strstr(m->pDescription, "Glidepath")))
                    strncpy_s(g_ptd.firstPool, sizeof(g_ptd.firstPool), m->pDescription, _TRUNCATE);
                int k = 0;
                while (k < 256 && g_ptd.seen[k].n && g_ptd.seen[k].id != m->ID) ++k;
                bool show = k == 256 || g_ptd.seen[k].n < 5;
                if (k < 256) { g_ptd.seen[k].id = m->ID; ++g_ptd.seen[k].n; }
                if ((err || warn) && show)
                    Log("DEBUG LAYER %s (id %d): %s", m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ? "CORRUPTION" : err ? "ERROR" : "warning",
                        (int)m->ID, m->pDescription);
            }
            free(m);
        }
        q->ClearStoredMessages();
    }
    ReleaseSRWLockExclusive(&g_ptd.lock);
}
static DWORD WINAPI PtDebugThread(LPVOID)
{
    for (;;) { PtDrain(); Sleep(100); }
}

// The box after a test: what happened and what's next. OK closes the game
// (at the menu, or already crashed: nothing to lose), so the tester only
// relaunches. Everything is on disk by now; the log is flushed per line.
static void PtNextBox(const char* what)
{
    char text[768];
    if (g_pt.n == g_pt.count)
    {
        PtDoneText(text, sizeof(text) - 40);
        strcat_s(text, sizeof(text), "\n\nPress OK to close the game.");
    }
    else
        _snprintf_s(text, sizeof(text), _TRUNCATE, "Test %d of %d is done%s.\n\nPress OK to close the game, then launch it again for test %d.",
            g_pt.n, g_pt.count, what, g_pt.n + 1);
    PtBox(text);
    Log("POOL TEST: closing the game (the tester pressed OK)");
    TerminateProcess(GetCurrentProcess(), 0);
}

// At launch (LoadConfig, before the ini is read): is a test on, and which run?
static void PoolTestStart(const char* gameDir)
{
    _snprintf_s(g_pt.state, sizeof(g_pt.state), _TRUNCATE, "%sglidepath_test.txt", gameDir);
    int next = GetPrivateProfileIntA("Test", "Next", 0, g_pt.state);
    if (next < 1) return;
    char sec[16], probe[8];
    for (g_pt.count = 0;; ++g_pt.count)   // the runs: [Run1], [Run2], ... while they have keys
    {
        _snprintf_s(sec, sizeof(sec), _TRUNCATE, "Run%d", g_pt.count + 1);
        if (!GetPrivateProfileSectionA(sec, probe, sizeof(probe), g_pt.state)) break;
    }
    if (next > g_pt.count) return;
    g_pt.seconds = GetPrivateProfileIntA("Test", "Seconds", 300, g_pt.state);
    if (g_pt.seconds < 10) g_pt.seconds = 10;
    char desk[MAX_PATH];   // where the folder goes: the desktop, or [Test] Folder (for trying the test out)
    GetPrivateProfileStringA("Test", "Folder", "", desk, sizeof(desk), g_pt.state);
    if (!desk[0] && FAILED(SHGetFolderPathA(NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, desk))) strcpy_s(desk, sizeof(desk), gameDir);
    _snprintf_s(g_pt.out, sizeof(g_pt.out), _TRUNCATE, "%s\\Glidepath test\\", desk);
    SHCreateDirectoryExA(NULL, g_pt.out, NULL);
    int running = GetPrivateProfileIntA("Test", "Running", 0, g_pt.state);
    int tries = running == next ? GetPrivateProfileIntA("Test", "Tries", 0, g_pt.state) : 0;
    bool tools = PtGraphicsTools();
    for (;;)   // past a run that ended twice without a result, or one this PC can't run
    {
        _snprintf_s(sec, sizeof(sec), _TRUNCATE, "Run%d", next);
        bool debug = GetPrivateProfileIntA(sec, "DebugLayer", GetPrivateProfileIntA("Test", "DebugLayer", 0, g_pt.state), g_pt.state) != 0;
        if (tries >= 2)
            PtRecord(next, "no result, twice (the game closed before the test ended: closed early, or a crash the mod didn't catch)", NULL);
        else if (debug && !tools)
            PtRecord(next, "skipped (Windows' Graphics Tools aren't installed)", NULL, false);
        else break;
        tries = 0;
        if (++next > g_pt.count)
        {
            HANDLE t = CreateThread(NULL, 0, PtDoneBox, NULL, 0, NULL);
            if (t) CloseHandle(t);
            return;
        }
    }
    char v[8];
    _snprintf_s(v, sizeof(v), _TRUNCATE, "%d", next);
    WritePrivateProfileStringA("Test", "Running", v, g_pt.state);
    _snprintf_s(v, sizeof(v), _TRUNCATE, "%d", tries + 1);
    WritePrivateProfileStringA("Test", "Tries", v, g_pt.state);
    g_pt.n = next;
    g_pt.tries = tries + 1;
    g_pt.run = PtRunName(next);
    g_pt.v = &g_pt.run;
}

// The end of this launch's test: a GPU crash (crashName set), or the timer.
static void PoolTestEnd(const char* crashName, HRESULT reason, const char* crashPath)
{
    if (!g_pt.v || InterlockedCompareExchange(&g_pt.ended, 1, 0) != 0) return;
    char result[1024];
    double upS = Ms(Now() - g_qpc0) / 1000.0;
    if (crashName)
        _snprintf_s(result, sizeof(result), _TRUNCATE, "CRASHED %.0f s in (%s 0x%08lX)", upS, crashName, (unsigned long)reason);
    else
        _snprintf_s(result, sizeof(result), _TRUNCATE, "no crash in %.0f s", upS);
    _snprintf_s(result + strlen(result), sizeof(result) - strlen(result), _TRUNCATE,
        " | %ld resources pooled, %ld fell back | %ld priority calls on pooled resources, %ld MakeResident/Evict | texture pool cap %ld, remembered low %d MB",
        g_sub.made, g_sub.fellBack, g_sub.priorityMoved, g_pt.residencyPooled, g_autoPool, g_pm.lowMB);
    if (g_ptd.on)
    {
        PtDrain();
        _snprintf_s(result + strlen(result), sizeof(result) - strlen(result), _TRUNCATE,
            " | debug layer: %ld errors, %ld warnings%s%s%s%s", g_ptd.errors, g_ptd.warnings,
            g_ptd.firstPool[0] ? "; first about heaps: " : "", g_ptd.firstPool, g_ptd.first[0] ? "; first: " : "", g_ptd.first);
    }
    PtRecord(g_pt.n, result, crashPath);
    // a crash: the game waits for the OK, so it can't quit under the box
    PtNextBox(crashName ? " (the game crashed)" : " (no crash)");
}

// The game couldn't make its device with the debug layer on (it can't be
// switched off again): this test can't run here.
static void PoolTestDebugFailed(HRESULT hr)
{
    if (!g_pt.v || InterlockedCompareExchange(&g_pt.ended, 1, 0) != 0) return;
    char result[128];
    _snprintf_s(result, sizeof(result), _TRUNCATE, "couldn't run: the game's device failed with the debug layer on (0x%08lX)", (unsigned long)hr);
    PtRecord(g_pt.n, result, NULL);
    PtNextBox(" (it couldn't run on this PC - that's fine)");
}

// SqueezeMB: graphics memory taken mid-session, as another program would. The
// heaps are the game's own, so like FakeVramMB's filler they come off the
// budget the mod reads (g_fakeFill); kept until the game closes.
static void PtSqueeze(ID3D12Device* dev, int mb)
{
    UINT64 step = 256ull << 20;
    int want = (mb + 255) / 256, made = 0;
    ID3D12Pageable** heaps = new ID3D12Pageable*[want];
    D3D12_HEAP_DESC hd = {};
    hd.SizeInBytes = step;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Flags = D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
    for (; made < want; ++made)
    {
        ID3D12Heap* h = NULL;
        if (FAILED(o_CH ? o_CH(dev, &hd, IID_PPV_ARGS(&h)) : dev->CreateHeap(&hd, IID_PPV_ARGS(&h))) || !h) break;
        h->SetName(L"Glidepath test squeeze");
        heaps[made] = h;
    }
    ID3D12Device1* d1 = NULL;
    if (made && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d1))))
    {
        D3D12_RESIDENCY_PRIORITY* pr = new D3D12_RESIDENCY_PRIORITY[made];
        for (int i = 0; i < made; ++i) pr[i] = D3D12_RESIDENCY_PRIORITY_MAXIMUM;
        d1->SetResidencyPriority(made, heaps, pr);
        delete[] pr;
        d1->Release();
    }
    delete[] heaps;
    g_fakeFill += (UINT64)made * step;
    char vram[160];
    VramText(vram, sizeof(vram));
    Log("POOL TEST: took %d MB of graphics memory (SqueezeMB), as another program would - the budget the mod reads falls by it | %s",
        made * 256, vram);
}

// No crash in Seconds since the device was set up: this test passes.
static DWORD WINAPI PoolTestTimer(LPVOID param)
{
    ID3D12Device* dev = (ID3D12Device*)param;
    int total = g_pt.run.seconds > 0 ? g_pt.run.seconds : g_pt.seconds, waited = 0;
    if (g_pt.run.squeezeMB > 0 && g_pt.run.squeezeAt < total)
    {
        Sleep(g_pt.run.squeezeAt * 1000);
        waited = g_pt.run.squeezeAt;
        PtSqueeze(dev, g_pt.run.squeezeMB);
    }
    dev->Release();
    if (g_pt.run.afterMark > 0)
    {
        LONGLONG t0 = Now();
        for (;;)
        {
            Sleep(250);
            LONGLONG mark = g_pt.lastMark, now = Now();
            if (mark ? now - mark >= g_pt.run.afterMark * g_qpcFreq : now - t0 >= (total - waited) * g_qpcFreq) break;
        }
    }
    else Sleep((total - waited) * 1000);
    PoolTestEnd(NULL, S_OK, NULL);
    return 0;
}

// ----------------------------------------------------------------------------
// Crash info ([Advanced] CrashInfo). Windows' DRED is switched on just before
// the game makes its device (CrashInfo 2: for a bad memory access, the address
// and what was allocated there; 3: also the GPU work in flight). At 1 there is
// no DRED and no GPU cost: the report has the reason, the mod's side and the frames. If the device is
// removed (a GPU hang or fault: the game's "DirectX error" box), all of it
// goes to glidepath_crash_<date>_<time>.log, which a relaunch doesn't
// overwrite, with the mod's own state. The pools' heaps carry names
// ("Glidepath DEFAULT block 3"), so a fault in one of them says so.
// ----------------------------------------------------------------------------
struct CrashState
{
    bool          dredOn = false;
    ID3D12Device* dev = NULL;            // a reference, held for the watcher
    volatile LONG written = 0;
    // the last frames, for the report: when each ended (QPC) and how long it took
    static const int RECENT = 8192;
    LONGLONG      at[RECENT];
    float         ms[RECENT];
    volatile LONG n = 0;
};
static CrashState g_crash;

static void EnableDred()
{
    static bool tried = false;
    if (tried || !g_cfg.crashInfo) return;
    tried = true;
    if (g_cfg.crashInfo < 2)
    {
        Log("CRASH INFO: on (a GPU crash is saved to glidepath_crash_<date>_<time>.log; CrashInfo 2 adds Windows' DRED)");
        return;
    }
    typedef HRESULT (WINAPI* PFN_DEBUG)(REFIID, void**);
    PFN_DEBUG getDebug = (PFN_DEBUG)GetProcAddress(GetModuleHandleA("d3d12.dll"), "D3D12GetDebugInterface");
    ID3D12DeviceRemovedExtendedDataSettings* s = NULL;
    if (getDebug && SUCCEEDED(getDebug(IID_PPV_ARGS(&s))) && s)
    {
        // breadcrumbs mark every GPU command (about 2% of GPU time at the lift, uncapped): CrashInfo 3 only
        s->SetAutoBreadcrumbsEnablement(g_cfg.crashInfo >= 3 ? D3D12_DRED_ENABLEMENT_FORCED_ON : D3D12_DRED_ENABLEMENT_FORCED_OFF);
        s->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s->Release();
        g_crash.dredOn = true;
        Log("CRASH INFO: on (DRED page faults%s; a GPU crash is saved to glidepath_crash_<date>_<time>.log)",
            g_cfg.crashInfo >= 3 ? " and breadcrumbs" : "");
    }
    else Log("CRASH INFO: DRED not available on this system - a GPU crash still gets a crash file, without the GPU's side");
}

static void NoteFrame(LONGLONG end, double ms)
{
    LONG i = g_crash.n % CrashState::RECENT;
    g_crash.at[i] = end; g_crash.ms[i] = (float)ms;
    InterlockedIncrement(&g_crash.n);
}

static const char* RemovedReason(HRESULT r, const char** meaning)
{
    switch ((unsigned long)r)
    {
    case 0x887A0006: *meaning = "the GPU took too long on its work and Windows reset it (a hang / TDR)"; return "DXGI_ERROR_DEVICE_HUNG";
    case 0x887A0005: *meaning = "the driver removed the device (a driver crash or the GPU dropping out)"; return "DXGI_ERROR_DEVICE_REMOVED";
    case 0x887A0007: *meaning = "the GPU was given an invalid command and had to be reset"; return "DXGI_ERROR_DEVICE_RESET";
    case 0x887A0020: *meaning = "the driver hit an internal error"; return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case 0x887A0001: *meaning = "an invalid call"; return "DXGI_ERROR_INVALID_CALL";
    default:         *meaning = "see the code"; return "other";
    }
}
static const char* BreadcrumbOp(int op)
{
    static const char* names[] = { "SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced", "ExecuteIndirect",
        "Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource", "ClearRenderTargetView",
        "ClearUnorderedAccessView", "ClearDepthStencilView", "ResourceBarrier", "ExecuteBundle", "Present", "ResolveQueryData",
        "BeginSubmission", "EndSubmission", "DecodeFrame", "ProcessFrames", "AtomicCopyBufferUint", "AtomicCopyBufferUint64",
        "ResolveSubresourceRegion", "WriteBufferImmediate", "DecodeFrame1", "SetProtectedResourceSession", "DecodeFrame2",
        "ProcessFrames1", "BuildRaytracingAccelerationStructure", "EmitRaytracingAccelerationStructurePostbuildInfo",
        "CopyRaytracingAccelerationStructure", "DispatchRays", "InitializeMetaCommand", "ExecuteMetaCommand", "EstimateMotion",
        "ResolveMotionVectorHeap", "SetPipelineState1", "InitializeExtensionCommand", "ExecuteExtensionCommand", "DispatchMesh",
        "EncodeFrame", "ResolveEncoderOutputMetadata", "Barrier", "BeginCommandList", "DispatchGraph", "SetProgram" };
    return op >= 0 && op < (int)(sizeof(names) / sizeof(names[0])) ? names[op] : "?";
}
static const char* AllocType(int t)
{
    switch (t)
    {
    case 19: return "command queue"; case 20: return "command allocator"; case 21: return "pipeline state"; case 22: return "command list";
    case 23: return "fence"; case 24: return "descriptor heap"; case 25: return "heap"; case 27: return "query heap";
    case 28: return "command signature"; case 29: return "pipeline library"; case 34: return "resource"; case 42: return "state object";
    default: return "other";
    }
}
static void Wide(char* out, size_t n, const char* a, const wchar_t* w)
{
    if (a && *a) { strncpy_s(out, n, a, _TRUNCATE); return; }
    if (w && *w) { _snprintf_s(out, n, _TRUNCATE, "%ls", w); return; }
    strncpy_s(out, n, "(no name)", _TRUNCATE);
}

// The reports are named by date and time, so name order is age order: delete
// all but the newest `keep`.
static void CrashKeepNewest(const char* newest, int keep)
{
    char dir[MAX_PATH], pat[MAX_PATH];
    strncpy_s(dir, sizeof(dir), newest, _TRUNCATE);
    char* slash = strrchr(dir, '\\');
    if (!slash) return;
    slash[1] = 0;
    _snprintf_s(pat, sizeof(pat), _TRUNCATE, "%sglidepath_crash_*.log", dir);
    char names[64][64]; int n = 0;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do { if (n < 64) strncpy_s(names[n++], sizeof(names[0]), fd.cFileName, _TRUNCATE); } while (FindNextFileA(h, &fd));
    FindClose(h);
    qsort(names, n, sizeof(names[0]), [](const void* a, const void* b) { return strcmp((const char*)a, (const char*)b); });
    for (int i = 0; i < n - keep; ++i)
    {
        char old[MAX_PATH];
        _snprintf_s(old, sizeof(old), _TRUNCATE, "%s%s", dir, names[i]);
        DeleteFileA(old);
    }
}

static void WriteCrashFile(HRESULT reason, const char* seenBy)
{
    if (InterlockedCompareExchange(&g_crash.written, 1, 0) != 0) return;
    if (g_ptd.on) PtDrain();   // the debug layer's last words into the log, for the report's end of the log
    SYSTEMTIME st; GetLocalTime(&st);
    char path[MAX_PATH];
    strncpy_s(path, sizeof(path), g_files.logPath, _TRUNCATE);
    char* dot = strrchr(path, '.');
    if (!dot) return;
    _snprintf_s(dot, path + sizeof(path) - dot, _TRUNCATE, "_crash_%04d%02d%02d_%02d%02d%02d.log",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    FILE* f = NULL;
    if (fopen_s(&f, path, "wb") != 0 || !f) { Log("CRASH: the GPU device was removed, but %s could not be written", path); return; }
    setvbuf(f, NULL, _IONBF, 0);   // straight to disk: if the game quits mid-report, what was written stays, most important first
    double upS = Ms(Now() - g_qpc0) / 1000.0;
    const char* meaning;
    const char* name = RemovedReason(reason, &meaning);
    fprintf(f, "Glidepath v%s%s (build %s) - crash report\n", MOD_VERSION, BUILD_KIND, BUILD_STAMP);
    fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d, %.0f s after the game started (seen by %s)\n\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, upS, seenBy);
    fprintf(f, "WHAT HAPPENED\nThe game's graphics device was removed: %s (0x%08lX): %s.\n\n", name, (unsigned long)reason, meaning);

    // the mod's side
    char sum[640] = "", vram[160] = "";
    if (g_sub.tierOk) SubSummary(sum, sizeof(sum));
    VramText(vram, sizeof(vram));
    PoolCrashed();
    fprintf(f, "THE MOD\nMemory fix (Suballocate): %s | %s\n%ld live, %ld made, %ld fell back, %ld block failures, growth held at the budget %ld times, %ld empty blocks given back, %ld residency priorities moved to blocks\n%s\n",
            g_sub.on ? "on" : "off", sum[0] ? sum : "no pools", g_sub.live, g_sub.made, g_sub.fellBack, g_sub.heapFails,
            g_sub.budgetHeld, g_sub.givenBack, g_sub.priorityMoved, vram);
    fprintf(f, "Logging %d | RaiseCopyQueue %d | Reflex %d | MaxFps %d | engine settings %d | CrashInfo %d (DRED %s)\n\n",
            g_cfg.logging, g_cfg.raiseCopyQueue, g_cfg.reflex, g_cfg.maxFps, g_cfg.nEngine, g_cfg.crashInfo, g_crash.dredOn ? "on" : "off");

    // DRED: the bad memory access, if that's what it was, and the GPU work in flight
    ID3D12DeviceRemovedExtendedData1* dred = NULL;
    if (g_crash.dev && g_crash.dredOn && SUCCEEDED(g_crash.dev->QueryInterface(IID_PPV_ARGS(&dred))) && dred)
    {
        D3D12_DRED_PAGE_FAULT_OUTPUT1 pf = {};
        if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&pf)) && pf.PageFaultVA)
        {
            bool ours = false;
            fprintf(f, "BAD MEMORY ACCESS (page fault) at GPU address 0x%016llX\n", (unsigned long long)pf.PageFaultVA);
            for (int pass = 0; pass < 2; ++pass)
            {
                const D3D12_DRED_ALLOCATION_NODE1* node = pass ? pf.pHeadRecentFreedAllocationNode : pf.pHeadExistingAllocationNode;
                fprintf(f, "  %s there:%s\n", pass ? "Recently freed" : "Allocated", node ? "" : " none");
                for (int k = 0; node && k < 40; node = node->pNext, ++k)
                {
                    char nm[160]; Wide(nm, sizeof(nm), node->ObjectNameA, node->ObjectNameW);
                    if (strncmp(nm, "Glidepath", 14) == 0) ours = true;
                    fprintf(f, "    %s: %s\n", AllocType(node->AllocationType), nm);
                }
            }
            fprintf(f, "  => %s\n\n", ours ? "the address is IN ONE OF THE MOD'S MEMORY BLOCKS"
                                          : "no memory block of the mod's is listed at the address");
        }
        else fprintf(f, "BAD MEMORY ACCESS: none recorded (not a page fault)\n\n");

        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 bc = {};
        if (g_cfg.crashInfo < 3) fprintf(f, "GPU WORK IN FLIGHT: not recorded (CrashInfo = 3 records it)\n\n");
        else if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput1(&bc)))
        {
            int lists = 0, shown = 0;
            for (const D3D12_AUTO_BREADCRUMB_NODE1* n = bc.pHeadAutoBreadcrumbNode; n; n = n->pNext) ++lists;
            fprintf(f, "GPU WORK IN FLIGHT (DRED breadcrumbs, %d command lists recorded; unfinished ones below)\n", lists);
            for (const D3D12_AUTO_BREADCRUMB_NODE1* n = bc.pHeadAutoBreadcrumbNode; n && shown < 12; n = n->pNext)
            {
                UINT done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
                if (done >= n->BreadcrumbCount) continue;
                ++shown;
                char q[96], l[96]; Wide(q, sizeof(q), n->pCommandQueueDebugNameA, n->pCommandQueueDebugNameW);
                Wide(l, sizeof(l), n->pCommandListDebugNameA, n->pCommandListDebugNameW);
                fprintf(f, "  queue %s, list %s: %u of %u operations done\n", q, l, done, n->BreadcrumbCount);
                UINT from = done > 4 ? done - 4 : 0, to = done + 6 < n->BreadcrumbCount ? done + 6 : n->BreadcrumbCount;
                for (UINT i = from; i < to; ++i)
                    fprintf(f, "    %s %u %s\n", i < done ? "done" : i == done ? ">>>>" : "    ", i, BreadcrumbOp(n->pCommandHistory[i]));
            }
            if (!shown) fprintf(f, "  none unfinished\n");
            fputc('\n', f);
        }
        dred->Release();
    }
    else if (g_cfg.crashInfo < 2) fprintf(f, "GPU SIDE: not recorded (CrashInfo = 2 adds what was at a bad memory access, 3 also the GPU's work)\n\n");
    else fprintf(f, "GPU SIDE: DRED %s, so there is no record of the GPU's work.\n\n", g_crash.dredOn ? "data unavailable" : "was off");

    // the last 30 seconds of frames
    LONG n = g_crash.n, have = n < CrashState::RECENT ? n : CrashState::RECENT;
    LONGLONG endAt = n ? g_crash.at[(n - 1) % CrashState::RECENT] : 0;
    int frames = 0, slow = 0; double sum2 = 0, worst = 0;
    for (LONG k = 0; k < have; ++k)
    {
        LONG i = (n - 1 - k) % CrashState::RECENT;
        if (Ms(endAt - g_crash.at[i]) > 30000.0) break;
        ++frames; sum2 += g_crash.ms[i]; if (g_crash.ms[i] > worst) worst = g_crash.ms[i];
        if (g_crash.ms[i] >= g_cfg.hitchMs) ++slow;
    }
    fprintf(f, "THE LAST 30 SECONDS OF FRAMES\n%d frames, avg %.2f ms, worst %.1f ms, %d at %d ms or more; the last frame ended %.1f s before this report\n",
            frames, frames ? sum2 / frames : 0.0, worst, slow, g_cfg.hitchMs, n ? Ms(Now() - endAt) / 1000.0 : 0.0);
    for (LONG k = have - 1, listed = 0; k >= 0; --k)
    {
        LONG i = (n - 1 - k) % CrashState::RECENT;
        if (Ms(endAt - g_crash.at[i]) > 30000.0 || g_crash.ms[i] < g_cfg.hitchMs) continue;
        if (++listed > 60) break;
        fprintf(f, "  %.1f ms, %.1f s before the last frame\n", g_crash.ms[i], Ms(endAt - g_crash.at[i]) / 1000.0);
    }
    fputc('\n', f);

    // the end of the log
    FILE* in = _fsopen(g_files.logPath, "rb", _SH_DENYNO);
    if (in)
    {
        fseek(in, 0, SEEK_END);
        long len = ftell(in), take = len < 48 * 1024 ? len : 48 * 1024;
        fseek(in, len - take, SEEK_SET);
        char* buf = (char*)malloc((size_t)take + 1);
        size_t got = buf ? fread(buf, 1, (size_t)take, in) : 0;
        fclose(in);
        if (buf)
        {
            buf[got] = 0;
            char* start = take < len ? strchr(buf, '\n') : NULL;
            fprintf(f, "THE END OF glidepath.log\n%s", start ? start + 1 : buf);
            free(buf);
        }
    }
    fclose(f);
    Log("CRASH: the GPU device was removed (%s, 0x%08lX) - details saved to %s", name, (unsigned long)reason, path);
    CrashKeepNewest(path, 10);
    PoolTestEnd(name, reason, path);
}

// Polls the device every 50 ms (one cheap call), for a removal the game reports
// with its own error box, or by quitting, without presenting another frame.
// The game asking why its device failed (Dead Space's "DirectX error" box comes
// from this call): the report is written before the answer goes back, so before
// the game can show its box or quit.
typedef HRESULT (STDMETHODCALLTYPE* PFN_GDRR)(ID3D12Device*);
static PFN_GDRR o_GetDeviceRemovedReason;
static HRESULT DeviceReason() { return o_GetDeviceRemovedReason ? o_GetDeviceRemovedReason(g_crash.dev) : g_crash.dev->GetDeviceRemovedReason(); }
static HRESULT STDMETHODCALLTYPE h_GetDeviceRemovedReason(ID3D12Device* d)
{
    HRESULT r = o_GetDeviceRemovedReason(d);
    if (r != S_OK && g_cfg.crashInfo && g_crash.dev && !g_crash.written) WriteCrashFile(r, "the game asking why its device failed");
    return r;
}

// A failed Present: write the report right here, before the game can exit on it.
static void CrashSeen(HRESULT presentHr)
{
    SafeModeNoteGpuCrash();   // GLIDEPATH 0.6.2: counts toward safe mode
    if (OverlayWanted()) OverlayDeviceLost();   // its objects must not keep the lost device alive
    if (!g_cfg.crashInfo || !g_crash.dev || g_crash.written) return;
    HRESULT r = DeviceReason();
    WriteCrashFile(r != S_OK ? r : presentHr, "a failed Present");
}

static DWORD WINAPI CrashWatchThread(LPVOID)
{
    while (!g_crash.written)
    {
        Sleep(50);
        HRESULT r = DeviceReason();
        if (r != S_OK) { SafeModeNoteGpuCrash(); WriteCrashFile(r, "the crash watcher"); break; }
    }
    return 0;
}

#ifdef CRASH_TEST
// Test builds only (cl /DCRASH_TEST=n): crash the GPU 12 s in, to check the crash file.
//   1 = remove the device (ID3D12Device5::RemoveDevice)
//   2 = a bad memory access: WriteBufferImmediate to an address nothing owns
//   3 = evict the pools' DEFAULT blocks while a buffer in one of them is copied from
//   4 = the same under memory pressure: 32 GB of other heaps first, so the evicted blocks really leave the card
static DWORD WINAPI CrashTestThread(LPVOID param)
{
    ID3D12Device* dev = (ID3D12Device*)param;
    Sleep(12000);
    Log("CRASH TEST %d: starting", CRASH_TEST);
#if CRASH_TEST == 6
    // residency priority on pooled resources: the block follows its residents, up and back down, with no invalid call
    {
        D3D12_HEAP_PROPERTIES hp6 = {}; hp6.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd6 = {}; rd6.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd6.Width = 65536; rd6.Height = 1; rd6.DepthOrArraySize = 1;
        rd6.MipLevels = 1; rd6.SampleDesc.Count = 1; rd6.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r1 = NULL; ID3D12Resource* r2 = NULL;
        dev->CreateCommittedResource(&hp6, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &rd6, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&r1));
        dev->CreateCommittedResource(&hp6, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &rd6, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&r2));
        auto blockOf = [](ID3D12Resource* r) -> SubBlock* {
            IUnknown* u = NULL; UINT sz = sizeof(u);
            if (!r || FAILED(r->GetPrivateData(SUB_TRACKER_GUID, &sz, &u)) || !u) return NULL;
            SubBlock* b = static_cast<SubTracker*>(u)->slot.block; u->Release(); return b; };
        SubBlock* b1 = blockOf(r1); SubBlock* b2 = blockOf(r2);
        Log("CRASH TEST 6: two pooled buffers, %s block", b1 && b1 == b2 ? "same" : "NOT the same");
        ID3D12Device1* d1 = NULL;
        if (b1 && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d1))))
        {
            ID3D12Pageable* one[] = { r1 }; ID3D12Pageable* two[] = { r2 };
            D3D12_RESIDENCY_PRIORITY hi = D3D12_RESIDENCY_PRIORITY_HIGH, lo = D3D12_RESIDENCY_PRIORITY_LOW;
            HRESULT h1 = d1->SetResidencyPriority(1, one, &hi);
            Log("CRASH TEST 6: r1 HIGH -> 0x%08lX, block 0x%08X (want HIGH 0x%08X)", (unsigned long)h1, b1->applied, (unsigned)hi);
            HRESULT h2 = d1->SetResidencyPriority(1, two, &lo);
            Log("CRASH TEST 6: r2 LOW -> 0x%08lX, block 0x%08X (still HIGH: r1 is high)", (unsigned long)h2, b1->applied);
            r1->Release(); r1 = NULL;
            Sleep(1500);   // the grower thread brings the block down
            Log("CRASH TEST 6: r1 freed, block 0x%08X (want the rest's highest: NORMAL 0x%08X, other residents unset)", b1->applied, (unsigned)D3D12_RESIDENCY_PRIORITY_NORMAL);
            d1->Release();
        }
        Log("CRASH TEST 6: device reason 0x%08lX (0 = no removal)", (unsigned long)dev->GetDeviceRemovedReason());
        if (r2) r2->Release();
    }
#elif CRASH_TEST == 5
    // the game's residency calls on a resource the memory fix placed in a block: legal or a device removal?
    {
        D3D12_HEAP_PROPERTIES hp5 = {}; hp5.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd5 = {}; rd5.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd5.Width = 65536; rd5.Height = 1; rd5.DepthOrArraySize = 1;
        rd5.MipLevels = 1; rd5.SampleDesc.Count = 1; rd5.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r = NULL;
        dev->CreateCommittedResource(&hp5, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &rd5, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&r));
        Log("CRASH TEST 5: pooled buffer %s (%ld pooled)", r ? "made" : "FAILED", g_sub.made);
        ID3D12Pageable* pg[] = { r };
        HRESULT e1 = dev->Evict(1, pg);
        Log("CRASH TEST 5: Evict on it -> 0x%08lX, device reason 0x%08lX", (unsigned long)e1, (unsigned long)dev->GetDeviceRemovedReason());
        HRESULT m1 = dev->MakeResident(1, pg);
        Log("CRASH TEST 5: MakeResident on it -> 0x%08lX, device reason 0x%08lX", (unsigned long)m1, (unsigned long)dev->GetDeviceRemovedReason());
        ID3D12Device3* d3 = NULL; ID3D12Fence* f5 = NULL;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d3))) && SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f5))))
        {
            HRESULT q1 = d3->EnqueueMakeResident(D3D12_RESIDENCY_FLAG_NONE, 1, pg, f5, 1);
            Sleep(500);
            Log("CRASH TEST 5: EnqueueMakeResident on it -> 0x%08lX, device reason 0x%08lX", (unsigned long)q1, (unsigned long)dev->GetDeviceRemovedReason());
        }
    }
#elif CRASH_TEST == 1
    ID3D12Device5* d5 = NULL;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d5)))) { d5->RemoveDevice(); d5->Release(); }
#else
    D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* q = NULL; ID3D12CommandAllocator* al = NULL; ID3D12GraphicsCommandList2* cl = NULL; ID3D12Fence* fe = NULL;
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, IID_PPV_ARGS(&cl));
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe));
    q->SetName(L"crash test queue"); cl->SetName(L"crash test list");
#if CRASH_TEST == 2
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wp = { 0x7FFF00000000ull, 0xDEADBEEF };
    cl->WriteBufferImmediate(1, &wp, NULL);
#else
    // a small buffer made the game's way, so the memory fix places it in a DEFAULT block
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = 65536; rd.Height = 1; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* src = NULL; ID3D12Resource* dst = NULL;
    dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &rd, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&src));
    Log("CRASH TEST 3: source buffer %s (%ld pooled so far)", src ? "made" : "FAILED", g_sub.made);
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&dst));
    ID3D12Pageable* heaps[SUB_MAX_BLOCKS]; UINT nh = 0;
    AcquireSRWLockShared(&g_sub.lock);
    SubPool& p = g_sub.pools[POOL_DEFAULT];
    for (LONG i = 0; i < p.count; ++i) if (p.blocks[i] && p.blocks[i]->heap) heaps[nh++] = p.blocks[i]->heap;
    ReleaseSRWLockShared(&g_sub.lock);
    HRESULT he = dev->Evict(nh, heaps);
    Log("CRASH TEST 3: evicted %u DEFAULT blocks (0x%08lX); copying from a buffer in one", nh, (unsigned long)he);
#if CRASH_TEST == 4
    // memory pressure: fill the card past its budget, so Windows has to page the evicted blocks out
    {
        D3D12_HEAP_DESC fill = {}; fill.SizeInBytes = 512ull << 20; fill.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        int made = 0;
        for (int i = 0; i < 64; ++i)
        {
            ID3D12Heap* h = NULL;
            if (FAILED(dev->CreateHeap(&fill, IID_PPV_ARGS(&h))) || !h) break;
            ++made;   // kept on purpose: the test ends in a crash or the app's exit
        }
        char vram[160]; VramText(vram, sizeof(vram));
        Log("CRASH TEST 4: added %d x 512 MB of other heaps | %s", made, vram);
        Sleep(2000);
    }
#endif
    if (src && dst) cl->CopyBufferRegion(dst, 0, src, 0, 65536);
#endif
    cl->Close();
    ID3D12CommandList* lists[] = { cl };
    q->ExecuteCommandLists(1, lists);
    q->Signal(fe, 1);
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    fe->SetEventOnCompletion(1, ev);
    DWORD w = WaitForSingleObject(ev, 10000);
    Log("CRASH TEST %d: GPU work %s; device reason now 0x%08lX", CRASH_TEST, w == WAIT_OBJECT_0 ? "finished" : "timed out",
        (unsigned long)dev->GetDeviceRemovedReason());
#endif
    return 0;
}
#endif

static void PatchDevice(ID3D12Device* dev, const char* how)
{
    if (InterlockedCompareExchange(&g_devicePatched, 1, 0) != 0) return;
    InterlockedExchange(&g_gpApi, 12);
    void** vt = *(void***)dev;
    int level = 0;
    {
        IUnknown* u = NULL;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12Device3), (void**)&u))) { level = 3; u->Release(); }
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12Device4), (void**)&u))) { level = 4; u->Release(); }
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12Device8), (void**)&u))) { level = 8; u->Release(); }
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12Device10), (void**)&u))) { level = 10; u->Release(); }
    }
    char mod[MAX_PATH], ver[64]; UINT_PTR base;
    ModuleOf(vt, mod, sizeof(mod), &base);
    FileVersion(mod, ver, sizeof(ver));
    Log("setup: device found via %s | vtable %s+0x%llX (version %s) | interfaces up to ID3D12Device%d",
        how, mod, (unsigned long long)((UINT_PTR)vt - base), ver, level ? level : 1);
    g_adapterLuid = dev->GetAdapterLuid();
    InterlockedExchange(&g_adapterKnown, 1);
    if (g_cfg.crashInfo)
    {
        if (g_cfg.crashInfo >= 2 && !g_crash.dredOn) Log("CRASH INFO: the device was made before DRED could be switched on - a crash file has no GPU side");
        dev->AddRef();
        g_crash.dev = dev;
        HANDLE ct = CreateThread(NULL, 0, CrashWatchThread, NULL, 0, NULL);
        if (ct) CloseHandle(ct);
    }
    if (g_ptd.on)
    {
        ID3D12InfoQueue* q = NULL;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&q))) && q)
        {
            AcquireSRWLockExclusive(&g_ptd.lock);
            g_ptd.q = q;   // kept: the device lives as long as the game
            ReleaseSRWLockExclusive(&g_ptd.lock);
            HANDLE dt = CreateThread(NULL, 0, PtDebugThread, NULL, 0, NULL);
            if (dt) CloseHandle(dt);
        }
        else Log("POOL TEST: the debug layer's message queue isn't there - no messages this session");
    }
#ifdef CRASH_TEST
    dev->AddRef();
    { HANDLE tt = CreateThread(NULL, 0, CrashTestThread, dev, 0, NULL); if (tt) CloseHandle(tt); }
#endif

    struct { int idx; void* det; void** orig; int need; const char* name; } slots[] = {
        { VT_CreateCommandQueue,       (void*)h_CreateCommandQueue,  (void**)&o_CreateCommandQueue,  0, "CreateCommandQueue" },
        { VT_CreateCommandQueue1,      (void*)h_CreateCommandQueue1, (void**)&o_CreateCommandQueue1, 9, "CreateCommandQueue1" },
        { VT_CreateCommittedResource,  (void*)h_CCR,  (void**)&o_CCR,  0,  "CreateCommittedResource" },
        { VT_CreateHeap,               (void*)h_CH,   (void**)&o_CH,   0,  "CreateHeap" },
        { VT_CreatePlacedResource,     (void*)h_CPR,  (void**)&o_CPR,  0,  "CreatePlacedResource" },
        { VT_CreateReservedResource,   (void*)h_CRR,  (void**)&o_CRR,  0,  "CreateReservedResource" },
        { VT_MakeResident,             (void*)h_MakeResident, (void**)&o_MakeResident, 0, "MakeResident" },
        { VT_Evict,                    (void*)h_Evict, (void**)&o_Evict, 0, "Evict" },
        { VT_GetDeviceRemovedReason,   (void*)h_GetDeviceRemovedReason, (void**)&o_GetDeviceRemovedReason, 0, "GetDeviceRemovedReason" },
        { VT_EnqueueMakeResident,      (void*)h_Enqueue, (void**)&o_Enqueue, 3, "EnqueueMakeResident" },
        { VT_SetResidencyPriority,     (void*)h_SetResidencyPriority, (void**)&o_SetResidencyPriority, 1, "SetResidencyPriority" },
        { VT_CreateCommittedResource1, (void*)h_CCR1, (void**)&o_CCR1, 4,  "CreateCommittedResource1" },
        { VT_CreateHeap1,              (void*)h_CH1,  (void**)&o_CH1,  4,  "CreateHeap1" },
        { VT_CreateReservedResource1,  (void*)h_CRR1, (void**)&o_CRR1, 4,  "CreateReservedResource1" },
        { VT_CreateCommittedResource2, (void*)h_CCR2, (void**)&o_CCR2, 8,  "CreateCommittedResource2" },
        { VT_CreatePlacedResource1,    (void*)h_CPR1, (void**)&o_CPR1, 8,  "CreatePlacedResource1" },
        { VT_CreateCommittedResource3, (void*)h_CCR3, (void**)&o_CCR3, 10, "CreateCommittedResource3" },
        { VT_CreatePlacedResource2,    (void*)h_CPR2, (void**)&o_CPR2, 10, "CreatePlacedResource2" },
        { VT_CreateReservedResource2,  (void*)h_CRR2, (void**)&o_CRR2, 10, "CreateReservedResource2" },
        { VT_CreateGraphicsPipelineState, (void*)h_CGPS, (void**)&o_CGPS, 0, "CreateGraphicsPipelineState" },
        { VT_CreateComputePipelineState,  (void*)h_CCPS, (void**)&o_CCPS, 0, "CreateComputePipelineState" },
        { VT_CreatePipelineLibrary,    (void*)h_CPL,  (void**)&o_CPL,  3,  "CreatePipelineLibrary" },
        { VT_CreatePipelineState,      (void*)h_CPS,  (void**)&o_CPS,  3,  "CreatePipelineState" },
        { VT_CreateCommandAllocator,   (void*)h_CCA,  (void**)&o_CCA,  0,  "CreateCommandAllocator" },
        { VT_CreateRootSignature,      (void*)h_CRS,  (void**)&o_CRS,  0,  "CreateRootSignature" },
        { VT_CreateStateObject,        (void*)h_CSO,  (void**)&o_CSO,  5,  "CreateStateObject" },
        { VT_AddToStateObject,         (void*)h_ATSO, (void**)&o_ATSO, 7,  "AddToStateObject" },
    };
    char okList[1024] = {}, skipList[512] = {};
    for (auto& s : slots)
    {
        bool have = s.need == 0 || level >= s.need;
        char* list = have ? okList : skipList;
        size_t size = have ? sizeof(okList) : sizeof(skipList);
        bool ok = have && PatchSlot(vt, s.idx, s.det, s.orig);
        if (have && !ok) list = skipList, size = sizeof(skipList);
        strcat_s(list, size, list[0] ? ", " : "");
        strcat_s(list, size, s.name);
        if (have && !ok) strcat_s(list, size, " (patch FAILED)");
    }
    Log("setup: hooked %s", okList);
    if (skipList[0]) Log("setup: not hooked (interface not offered) %s", skipList);
    // GLIDEPATH: the pipeline preload starts as soon as the device is there
    if (o_CPS && o_CRS) PsoDeviceReady(dev, o_CPS, o_CRS);
    else Log("SHADERS: CreatePipelineState or CreateRootSignature not hooked - no recording or preload");
    if (o_CSO && o_CRS) RtDeviceReady(dev, o_CSO, o_ATSO);   // 0.7.4: ray tracing pipelines
    // Off by default ([Diagnostics] RtAccelCounters = 1 turns it on): every Wukong launch with these hooks on hung
    // the GPU right after the save loaded (DEVICE_HUNG, 2026-12-06 19:02, 19:04, 19:26); without them, none did.
    if (level >= 5 && GetPrivateProfileIntA("Diagnostics", "RtAccelCounters", 0, g_files.iniPath)) HookDxrAccel(dev);
    GpuListOpsDevice(dev, GpPatchSlot);   // [Diagnostics] GpuListOps: what each GPU submission's command lists held (off unless asked)
    AsBatchDevice(dev, GpPatchSlot, Log, g_files.iniPath);   // [Fix] BatchAccelBuilds: after GpuListOps, so its counts see the builds where they run
    if (g_cfg.deferVirtualFree) VfActivate();
    if (strncmp(how, "fallback", 8) == 0) { InterlockedIncrement(&g_gameQueues); PsoGameQueueReady(); }

    dev->AddRef();
    HANDLE t = CreateThread(NULL, 0, PresentHookThread, dev, 0, NULL);
    if (t) CloseHandle(t); else dev->Release();
}

// GLIDEPATH 0.4.1: Unreal Engine makes a throwaway test device on every graphics adapter at
// startup, then the real one. Latching onto the first left the fix on the wrong device for
// the whole session (Hellblade II, 2026-12-01): first the Ryzen's integrated Radeon, then -
// with that skipped - one of the three extra entries Windows listed for the same RTX 4090
// (four "RTX 4090" adapters, each its own LUID); the game used adapter 0. Stand-ins never
// applied, and preloaded pipelines built on a test device could have been handed to the
// game's. So: when adapter 0 (the primary GPU) is a discrete GPU (4 GB+ of its own memory),
// only a device on adapter 0 is taken; otherwise (laptops: the integrated GPU first) a device
// on an integrated (UMA) GPU is skipped while a bigger GPU is in the PC.
static bool SkipIntegratedDevice(ID3D12Device* dev)
{
    typedef HRESULT (WINAPI* PFN_CF1)(REFIID, void**);
    PFN_CF1 cf = (PFN_CF1)GetProcAddress(LoadLibraryA("dxgi.dll"), "CreateDXGIFactory1");
    IDXGIFactory1* f = NULL;
    if (!cf || FAILED(cf(IID_PPV_ARGS(&f))) || !f) return false;
    LUID mine = dev->GetAdapterLuid();
    SIZE_T mineMem = 0, bigMem = 0, firstMem = 0;
    char mineName[128] = "the software renderer", bigName[128] = "", firstName[128] = "";
    LUID first = {};
    bool haveFirst = false, mineIsFirst = false;
    IDXGIAdapter1* a = NULL;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i)
    {
        DXGI_ADAPTER_DESC1 d;
        if (SUCCEEDED(a->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
        {
            char n[128]; WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, n, sizeof(n), NULL, NULL);
            bool isMine = d.AdapterLuid.LowPart == mine.LowPart && d.AdapterLuid.HighPart == mine.HighPart;
            if (!haveFirst)
            {
                haveFirst = true; first = d.AdapterLuid; firstMem = d.DedicatedVideoMemory;
                strcpy_s(firstName, sizeof(firstName), n); mineIsFirst = isMine;
            }
            if (isMine) { mineMem = d.DedicatedVideoMemory; strcpy_s(mineName, sizeof(mineName), n); }
            else if (d.DedicatedVideoMemory > bigMem) { bigMem = d.DedicatedVideoMemory; strcpy_s(bigName, sizeof(bigName), n); }
        }
        a->Release();
    }
    f->Release();
    if (haveFirst && firstMem >= (4ull << 30))
    {
        if (mineIsFirst) return false;
        Log("setup: a device on another adapter (%s, %08lX:%08lX) skipped - waiting for the game's device on the primary GPU (%s, %08lX:%08lX)",
            mineName, (unsigned long)mine.HighPart, (unsigned long)mine.LowPart, firstName, (unsigned long)first.HighPart, (unsigned long)first.LowPart);
        return true;
    }
    D3D12_FEATURE_DATA_ARCHITECTURE arch = {};
    if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch))) || !arch.UMA) return false;
    bool skip = bigMem >= (4ull << 30) && bigMem > mineMem;
    if (skip)
        Log("setup: a device on the integrated GPU (%s) skipped - waiting for the game's device on %s", mineName, bigName);
    return skip;
}

static HRESULT CreateDeviceBody(PFN_D3D12CreateDevice orig, const char* how, IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** pp)
{
    if (!g_devicePatched)
    {
        EnableDred();   // before the device: DRED settings apply to devices made after them
        if (g_cfg.debugLayer && !g_ptd.on) PtEnableDebugLayer();
    }
    PsoDeviceCreateBegin();
    HRESULT hr = orig(adapter, fl, riid, pp);
    PsoDeviceCreateEnd();
    if (FAILED(hr) && pp && g_ptd.on && !g_devicePatched) PoolTestDebugFailed(hr);
    if (SUCCEEDED(hr) && pp && *pp && !g_devicePatched)
    {
        ID3D12Device* dev = NULL;
        if (SUCCEEDED(((IUnknown*)*pp)->QueryInterface(IID_PPV_ARGS(&dev))))
        {
            if (!SkipIntegratedDevice(dev)) PatchDevice(dev, how);
            dev->Release();
        }
    }
    return hr;
}

static HRESULT WINAPI h_D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** pp)
{
    if (o_D3D12CreateDeviceSys) InterlockedIncrement(&g_foreignCalls);
    return CreateDeviceBody(o_D3D12CreateDevice, "the game's D3D12CreateDevice", adapter, fl, riid, pp);
}

// With a replacement d3d12.dll in the game's folder (SCSKiller's, I16): the game's call can reach Windows' own
// without passing through the replacement - sl.interposer.dll looks in the system folder itself (INFERENCE from its
// strings; the log says which it was). Hooked as well, so the device is caught either way, on time.
static HRESULT WINAPI h_D3D12CreateDeviceSys(IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** pp)
{
    return CreateDeviceBody(o_D3D12CreateDeviceSys,
                            g_foreignCalls ? "Windows' D3D12CreateDevice, through the replacement d3d12.dll"
                                           : "Windows' D3D12CreateDevice, the replacement d3d12.dll saw no call",
                            adapter, fl, riid, pp);
}

// If the game made its device before the hook went in, take the same
// device ourselves after a grace period (D3D12 hands back the existing one).
static DWORD WINAPI FallbackThread(LPVOID)
{
    for (int i = 0; i < 600 && !g_devicePatched; ++i) Sleep(100);
    if (g_devicePatched || !(o_D3D12CreateDevice || o_D3D12CreateDeviceSys) || !GetModuleHandleA("D3D12Core.dll")) return 0;
    ID3D12Device* dev = NULL;
    if (SUCCEEDED((o_D3D12CreateDeviceSys ? o_D3D12CreateDeviceSys : o_D3D12CreateDevice)(NULL, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev))) && dev)
    {
        PatchDevice(dev, "fallback (the game's device existed before the hook)");
        dev->Release();
    }
    else Log("setup: fallback device NOT FOUND - no D3D12 timing this session");
    return 0;
}

// ----------------------------------------------------------------------------
// The writer (Logging 3): drains the ring into the log every 100 ms
// ----------------------------------------------------------------------------
static const char* HeapTypeName(unsigned t)
{
    switch (t)
    {
    case D3D12_HEAP_TYPE_DEFAULT:  return "DEFAULT";
    case D3D12_HEAP_TYPE_UPLOAD:   return "UPLOAD";
    case D3D12_HEAP_TYPE_READBACK: return "READBACK";
    case D3D12_HEAP_TYPE_CUSTOM:   return "CUSTOM";
    case 5:                        return "GPU_UPLOAD";
    default:                       return "-";
    }
}
static const char* DimName(unsigned d)
{
    switch (d)
    {
    case D3D12_RESOURCE_DIMENSION_BUFFER:    return "buf";
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D: return "tex1d";
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D: return "tex2d";
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D: return "tex3d";
    default:                                 return "-";
    }
}

static void WriteEvent(const Event& e)
{
    const char* who = (e.slot >= 0 && e.slot < MAX_SLOTS) ? g_slots[e.slot].name : "?";
    char fail[32] = "";
    if (FAILED(e.hr)) _snprintf_s(fail, sizeof(fail), _TRUNCATE, " FAILED 0x%08lX", (unsigned long)e.hr);
    switch (CatOf((Kind)e.kind))
    {
    case C_COMMITTED:
    case C_SUB:
    case C_PLACED:
    case C_RESERVED:
        LogAt(e.qpc, "CR %-10s %-26s %-8s hf=0x%03X | %-5s %llux%ux%u mips %u fmt %u rf=0x%02X | %9.1f KB | %.3f ms (wait %.3f)%s",
              KIND_NAME[e.kind], who, HeapTypeName(e.heapType), e.heapFlags, DimName(e.dim),
              (unsigned long long)e.width, e.height, e.depth, e.mips, e.format, e.resFlags,
              e.bytes / 1024.0, Ms(e.dur), Ms(e.wait), fail);
        return;
    case C_HEAP:
        LogAt(e.qpc, "HP %-10s %-26s %-8s hf=0x%03X | %9.1f KB | %.3f ms (wait %.3f)%s",
              KIND_NAME[e.kind], who, HeapTypeName(e.heapType), e.heapFlags, e.bytes / 1024.0,
              Ms(e.dur), Ms(e.wait), fail);
        return;
    default: break;
    }
    if (e.kind == K_FRAME)
        LogAt(e.qpc, "FRAME %.2f ms | creates %u %.1f MB | thread-ms in creates %.2f (wait %.2f) | other KMT waits %.2f",
              Ms(e.dur), e.count, e.bytes / 1048576.0, Ms((LONGLONG)e.width), Ms(e.wait), Ms(e.extra));
    else
        LogAt(e.qpc, "RS %-19s %-26s n=%u | %.3f ms (wait %.3f)%s",
              KIND_NAME[e.kind], who, e.count, Ms(e.dur), Ms(e.wait), fail);
}

static DWORD WINAPI WriterThread(LPVOID)
{
    LONG64 cursor = 0, dropped = 0;
    for (;;)
    {
        Sleep(100);
        LONG64 head = g_ringHead;
        if (head - cursor > RING_SIZE) { dropped += head - RING_SIZE - cursor; cursor = head - RING_SIZE; }
        while (cursor < head)
        {
            Event* slot = &g_ring[cursor & (RING_SIZE - 1)];
            LONG64 s = slot->seq;
            if (s != cursor + 1)
            {
                if (s > cursor + 1 || s == 0 && g_ringHead - cursor > RING_SIZE) { ++dropped; ++cursor; continue; }
                break;   // claimed, not yet published: next pass
            }
            Event copy = *slot;
            if (slot->seq != cursor + 1) { ++dropped; ++cursor; continue; }   // lapped while copying
            WriteEvent(copy);
            ++cursor;
        }
        if (dropped) { Log("ring: %lld events dropped (the writer fell behind)", dropped); dropped = 0; }
    }
}

// ----------------------------------------------------------------------------
// The capture key (Logging 3): the Mouse Fix capture, by ms stamps
// ----------------------------------------------------------------------------
static const double CAPTURE_WINDOW_MS = 60000.0;
static volatile LONG g_captureBusy = 0;

static WORD KeyVk(const char* k)
{
    if (!k || !k[0]) return 0;
    if ((k[0] == 'F' || k[0] == 'f') && k[1] >= '1' && k[1] <= '9')
    {
        int n = atoi(k + 1);
        if (n >= 1 && n <= 12) return (WORD)(VK_F1 + n - 1);
    }
    if (!k[1] && ((k[0] >= 'A' && k[0] <= 'Z') || (k[0] >= '0' && k[0] <= '9'))) return (WORD)k[0];
    if (!k[1] && k[0] >= 'a' && k[0] <= 'z') return (WORD)(k[0] - 32);
    // the mouse's side buttons: Mouse4 = back (XBUTTON1), Mouse5 = forward (XBUTTON2)
    if (_stricmp(k, "Mouse4") == 0) return VK_XBUTTON1;
    if (_stricmp(k, "Mouse5") == 0) return VK_XBUTTON2;
    return 0;
}
static bool GameHasFocus()
{
    HWND w = GetForegroundWindow();
    DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}

// ---- for overlay.cpp: keys, focus, the mod's numbers, and Create calls that skip the mod's own hooks
WORD GpKeyVk(const char* k) { return KeyVk(k); }
bool GpGameHasFocus() { return GameHasFocus(); }
struct OverlayGp { double poolMB; int fixOn; int capFps; const char* version; };
void GpOverlayStats(OverlayGp* o)
{
    UINT64 gpu = 0;
    AcquireSRWLockShared(&g_sub.lock);
    for (int i = 0; i < POOL_COUNT; ++i)
        if (g_sub.pools[i].type == D3D12_HEAP_TYPE_DEFAULT) gpu += (UINT64)g_sub.pools[i].count * g_sub.pools[i].blockBytes;
    ReleaseSRWLockShared(&g_sub.lock);
    o->poolMB = gpu / 1048576.0;
    o->fixOn = g_sub.on ? 1 : 0;
    o->capFps = g_cfg.maxFps > 0 ? g_cfg.maxFps : g_cfg.autoCap ? PacingAutoFps() : 0;
    o->version = MOD_VERSION;
}
HRESULT GpOwnCommitted(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC* rd,
                       D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp)
{
    return o_CCR ? o_CCR(d, hp, hf, rd, st, cv, riid, pp) : d->CreateCommittedResource(hp, hf, rd, st, cv, riid, pp);
}
HRESULT GpOwnGraphicsPso(ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp)
{
    return o_CGPS ? o_CGPS(d, desc, riid, pp) : d->CreateGraphicsPipelineState(desc, riid, pp);
}

// A line's stamp ("%10.3f| " at Logging 3), or -1 for an unstamped line.
static double StampOf(const char* line)
{
    for (int i = 0; i < 16 && line[i] && line[i] != '\n'; ++i)
        if (line[i] == '|') return atof(line);
    return -1.0;
}

// Copies the lines of text that belong in a capture: the session's start
// (while *header, up to "init done"), setup lines, and every line stamped
// from `from` on.
static void CaptureCopy(FILE* out, char* text, double from, bool* header, bool* said)
{
    for (char* line = text; *line; )
    {
        char* end = strchr(line, '\n');
        size_t n = end ? (size_t)(end - line + 1) : strlen(line);
        // The searches stop at this line's end: unbounded, each one ran to
        // the end of the whole log, and a capture of an 8 MB log never
        // finished (0.1.1 in-game, 10/18).
        if (end) *end = 0;
        // a stamped line reads "%10.3f| "; setup lines are kept whatever their stamp
        char* bar = (char*)memchr(line, '|', n < 16 ? n : 16);
        double stamp = bar ? atof(line) : -1.0;
        bool setup = strstr(line, "| setup:") != NULL;
        bool done = *header && strstr(line, "--- glidepath init done ---") != NULL;
        if (end) *end = '\n';
        bool inWindow = stamp >= from;
        if (!*header && inWindow && !*said) { fputs("... (the log up to the last minute left out, setup lines kept)\r\n", out); *said = true; }
        if (*header || inWindow || setup) fwrite(line, 1, n, out);
        if (done) *header = false;
        line += n;
    }
}

static DWORD WINAPI CaptureLog(LPVOID param)
{
    double stampNow = *(double*)&param;
    FILE* in = _fsopen(g_files.logPath, "rb", _SH_DENYNO);
    if (!in) { InterlockedExchange(&g_captureBusy, 0); return 0; }
    fseek(in, 0, SEEK_END);
    long len = ftell(in);
    fseek(in, 0, SEEK_SET);
    char* buf = (len > 0) ? (char*)malloc((size_t)len + 1) : NULL;
    size_t got = buf ? fread(buf, 1, (size_t)len, in) : 0;
    fclose(in);
    if (!buf) { InterlockedExchange(&g_captureBusy, 0); return 0; }
    buf[got] = 0;
    SYSTEMTIME st; GetLocalTime(&st);
    char path[MAX_PATH];
    strncpy_s(path, sizeof(path), g_files.logPath, _TRUNCATE);
    char* dot = strrchr(path, '.');
    if (!dot) { free(buf); InterlockedExchange(&g_captureBusy, 0); return 0; }
    _snprintf_s(dot, path + sizeof(path) - dot, _TRUNCATE, "_capture_%04d%02d%02d_%02d%02d%02d.log",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    FILE* out = NULL;
    if (fopen_s(&out, path, "wb") != 0 || !out) { free(buf); Log("CAPTURE: could not write %s", path); InterlockedExchange(&g_captureBusy, 0); return 0; }
    double from = stampNow - CAPTURE_WINDOW_MS;
    bool header = true, said = false;
    // After a roll the log opens with the session's start and the roll mark:
    // copy that, then the window's part from the previous segment if the
    // window reaches back past the roll, then the rest.
    char* body = buf;
    char* mark = strstr(buf, LOG_ROLL_MARK);
    if (mark)
    {
        char* eol = strchr(mark, '\n');
        body = eol ? eol + 1 : mark + strlen(mark);
        char keep = *body;
        *body = 0;
        CaptureCopy(out, buf, from, &header, &said);
        *body = keep;
        header = false;
        char* first = body;   // the first stamped line after the roll
        while (*first && StampOf(first) < 0) { char* e = strchr(first, '\n'); first = e ? e + 1 : first + strlen(first); }
        if (!*first || StampOf(first) > from)
        {
            char prev[MAX_PATH];
            PreviousLogPath(prev, sizeof(prev));
            FILE* p = _fsopen(prev, "rb", _SH_DENYNO);
            char* line = p ? (char*)malloc(65536) : NULL;
            bool started = false;   // its start and setup lines are in the copy above
            while (line && fgets(line, 65536, p))
            {
                if (!started) { started = strstr(line, "--- glidepath init done ---") != NULL; continue; }
                double stamp = StampOf(line);
                if (stamp < 0 || stamp < from || strstr(line, "| setup:")) continue;
                if (!said) { fputs("... (the log up to the last minute left out, setup lines kept)\r\n", out); said = true; }
                fputs(line, out);
            }
            free(line);
            if (p) fclose(p);
        }
    }
    CaptureCopy(out, body, from, &header, &said);
    fclose(out);
    free(buf);
    Log("CAPTURE: saved to %s", path);
    InterlockedExchange(&g_captureBusy, 0);
    return 0;
}

// Rewrites one "Key = value" line in a section of the ini, keeping the rest
// of the file (comments, spacing) as it is. False if the line isn't there.
static bool IniSetValue(const char* section, const char* key, const char* value)
{
    FILE* f = NULL;
    if (fopen_s(&f, g_files.iniPath, "rb") != 0 || !f) return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > (1 << 20)) { fclose(f); return false; }
    char* text = (char*)malloc(size + 1);
    if (!text) { fclose(f); return false; }
    size = (long)fread(text, 1, size, f);
    text[size] = 0;
    fclose(f);

    size_t keyLen = strlen(key), secLen = strlen(section);
    bool inSection = false;
    char* hit = NULL;
    for (char* line = text; *line; )
    {
        char* end = strchr(line, '\n');
        char* p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '[')
            inSection = _strnicmp(p + 1, section, secLen) == 0 && p[1 + secLen] == ']';
        else if (inSection && _strnicmp(p, key, keyLen) == 0 && (p[keyLen] == ' ' || p[keyLen] == '\t' || p[keyLen] == '='))
        { hit = p; break; }
        if (!end) break;
        line = end + 1;
    }
    bool ok = false;
    if (hit)
    {
        // keep everything up to and including "= " and the line's ending
        char* eq = strchr(hit, '=');
        char* eol = hit + strcspn(hit, "\r\n");
        if (eq && eq < eol)
        {
            char* v = eq + 1;
            while (*v == ' ' || *v == '\t') ++v;
            if (fopen_s(&f, g_files.iniPath, "wb") == 0 && f)
            {
                fwrite(text, 1, v - text, f);
                fputs(value, f);
                fputs(eol, f);
                fclose(f);
                ok = true;
            }
        }
    }
    free(text);
    return ok;
}

// Soft rising (on) or falling (off) chime: two short sine notes, made once as
// a small WAV in memory and played through the normal Windows audio path, so
// it comes out of the game's sound device at its volume. (Beep() can go to
// another device, follow a muted "System sounds", or be off altogether when
// a tune-up tool has disabled the beep driver.)
struct ChimeNote { double hz; int ms; };

static BYTE* MakeChime(const ChimeNote* notes, int count)
{
    const int RATE = 44100, FADE = RATE * 8 / 1000;   // 8 ms fades: no clicks
    const double LOUDNESS = 0.22;                      // of full scale: soft
    int samples = 0;
    for (int n = 0; n < count; ++n) samples += RATE * notes[n].ms / 1000;
    DWORD dataBytes = (DWORD)samples * 2, totalBytes = 44 + dataBytes;
    BYTE* wav = (BYTE*)malloc(totalBytes);
    if (!wav) return NULL;
    // RIFF header: 16-bit mono PCM
    DWORD header[11] = { 'FFIR', totalBytes - 8, 'EVAW', ' tmf', 16, 0x00010001, (DWORD)RATE, (DWORD)RATE * 2,
                         0x00100002, 'atad', dataBytes };
    memcpy(wav, header, 44);
    short* pcm = (short*)(wav + 44);
    for (int n = 0, i = 0; n < count; ++n)
    {
        int length = RATE * notes[n].ms / 1000;
        for (int k = 0; k < length; ++k, ++i)
        {
            double envelope = min(1.0, min((double)k / FADE, (double)(length - k) / FADE));
            pcm[i] = (short)(sin(6.283185307179586 * notes[n].hz * k / RATE) * envelope * LOUDNESS * 32767);
        }
    }
    return wav;
}

// Called from the key thread only; plays without waiting. The mark key has its
// own sound, FrameScope's mark tick: one short note, so it can't be taken for
// on or off.
enum Chime { CHIME_ON, CHIME_OFF, CHIME_MARK, CHIME_BENCH_START, CHIME_BENCH_DONE };
static void PlayChime(Chime which)
{
    static const ChimeNote RISING[] = { { 392, 110 }, { 587, 160 } };
    static const ChimeNote FALLING[] = { { 587, 110 }, { 392, 160 } };
    static const ChimeNote MARK[] = { { 587, 90 } };
    static const ChimeNote BENCH_GO[] = { { 523, 90 }, { 523, 90 }, { 784, 180 } };     // ready, set, go
    static const ChimeNote BENCH_DONE[] = { { 784, 110 }, { 659, 110 }, { 523, 200 } };
    static const struct { const ChimeNote* notes; int count; } SOUNDS[] = { { RISING, 2 }, { FALLING, 2 }, { MARK, 1 }, { BENCH_GO, 3 }, { BENCH_DONE, 3 } };
    static BYTE* wavs[5] = {};
    BYTE*& wav = wavs[which];
    if (!wav) wav = MakeChime(SOUNDS[which].notes, SOUNDS[which].count);
    if (wav) PlaySoundA((LPCSTR)wav, NULL, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

// One line per mark in glidepath_marks.txt, for the player to write what
// happened after it. Unlike the log it is added to, never replaced, so a
// relaunch can't lose the marks; each launch with a mark gets its own header.
static void WriteMark(int n, const SYSTEMTIME& st)
{
    static bool headed = false;
    bool fresh = GetFileAttributesA(g_files.marksPath) == INVALID_FILE_ATTRIBUTES;
    FILE* f = _fsopen(g_files.marksPath, "a", _SH_DENYWR);
    if (!f) return;
    if (fresh)
        fprintf(f, "Glidepath marks: one line for each press of the mark key (F8 by default).\n"
                   "Write what happened and where after each one, then send this file with your\n"
                   "glidepath.log. For example:\n"
                   "  mark 1 - 14:02:11 - enemy in the floor at Medical entrance\n");
    if (!headed)
    {
        const SYSTEMTIME& s = g_files.started;
        fprintf(f, "\n=== game started %04d-%02d-%02d %02d:%02d (Glidepath v%s) ===\n",
            s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute, MOD_VERSION);
        headed = true;
    }
    fprintf(f, "mark %d - %02d:%02d:%02d - \n", n, st.wHour, st.wMinute, st.wSecond);
    fclose(f);
}

// The mark key (Logging 2 and 3: a beep, the marks file and the log's MARK
// line; also a capture at Logging 3) and the fix's toggle key (any level).
// Both are looked up again each poll, so a live reload changes them.
// The frames around a mark (3 s before the press, 1 s after), written a second
// after the press: the median frame and every frame at least 1.3x it, timed
// from the press. That shows the stutter the player felt - how long, how long
// before the press, one frame or several - whatever HitchMs is, and at any
// frame rate. From the crash report's record of recent frames.
static const double MARK_BEFORE_MS = 3000.0, MARK_AFTER_MS = 1000.0;
static const int    MARK_LISTED = 60;   // slow frames listed at most

static void LogMarkFrames(int mark, LONGLONG press)
{
    static float ms[CrashState::RECENT], sorted[CrashState::RECENT];
    static double rel[CrashState::RECENT];
    LONG n = g_crash.n, have = n < CrashState::RECENT ? n : CrashState::RECENT, count = 0;
    for (LONG k = 0; k < have; ++k)
    {
        LONG i = (n - have + k) % CrashState::RECENT;
        double t = Ms(g_crash.at[i] - press);
        if (t < -MARK_BEFORE_MS || t > MARK_AFTER_MS) continue;
        ms[count] = g_crash.ms[i]; rel[count] = t; sorted[count] = g_crash.ms[i]; ++count;
    }
    if (!count) { Log2("MARK %d frames: none recorded around it (the game wasn't drawing)", mark); return; }
    std::nth_element(sorted, sorted + count / 2, sorted + count);
    double median = sorted[count / 2], cut = median * 1.3;
    char list[2048]; int p = 0, listed = 0, slow = 0; list[0] = 0;
    for (LONG k = 0; k < count; ++k)
    {
        if (ms[k] < cut) continue;
        if (++slow > MARK_LISTED) continue;
        p += _snprintf_s(list + p, sizeof(list) - p, _TRUNCATE, "%s%+.2f s %.1f ms", listed++ ? ", " : "", rel[k] / 1000.0, ms[k]);
    }
    if (slow > MARK_LISTED) _snprintf_s(list + p, sizeof(list) - p, _TRUNCATE, " (and %d more)", slow - MARK_LISTED);
    Log2("MARK %d frames | %.0f s before to %.0f s after: %ld frames, median %.1f ms | slow frames (1.3x the median or more, timed from the press): %s",
         mark, MARK_BEFORE_MS / 1000.0, MARK_AFTER_MS / 1000.0, count, median, slow ? list : "none");
}

static DWORD WINAPI KeyThread(LPVOID)
{
    bool was = false, tWas = false;
    struct Pending { int mark; LONGLONG press; } pending[16];
    int pendingCount = 0;
    for (;;)
    {
        Sleep(30);
        PacingTick(g_cfg.autoCap && g_cfg.maxFps <= 0);
        for (int k = 0; k < pendingCount; )
        {
            if (Ms(Now() - pending[k].press) < MARK_AFTER_MS) { ++k; continue; }
            LogMarkFrames(pending[k].mark, pending[k].press);
            pending[k] = pending[--pendingCount];
        }
        WORD vk = g_cfg.logging >= 2 ? KeyVk(g_cfg.captureKey) : 0;
        WORD tk = KeyVk(g_cfg.toggleKey);
        bool tDown = tk && (GetAsyncKeyState(tk) & 0x8000) != 0;
        if (tDown && !tWas && GameHasFocus())
        {
            if (!g_sub.tierOk) Log("FIX: suballocation can't be switched on (not available on this GPU, or the device isn't found yet)");
            else
            {
                LONG now = !g_sub.on;
                InterlockedExchange(&g_sub.on, now);
                // Saved to the ini too, so the file always says what's running
                // and the next launch starts the same way. The config is
                // updated first, so the reload this save triggers is a no-op.
                g_cfg.suballocate = now;
                bool saved = IniSetValue(INI_FIX, KEY_SUBALLOCATE, now ? "1" : "0");
                PlayChime(now ? CHIME_ON : CHIME_OFF);
                char sum[640];
                SubSummary(sum, sizeof(sum));
                char vram[160];
                VramText(vram, sizeof(vram));
                Log2("FIX: suballocation switched %s by the player%s | %s | %ld live, %ld made, %ld fell back | %s",
                    now ? "ON" : "OFF", saved ? " (saved to the ini)" : " (ini not updated: no " KEY_SUBALLOCATE " line in [" INI_FIX "])",
                    sum, g_sub.live, g_sub.made, g_sub.fellBack, vram);
                if (now && g_sub.growEvent) SetEvent(g_sub.growEvent);
            }
        }
        tWas = tDown;
        // GLIDEPATH 0.6.2: the benchmark key starts and ends a timed run ([Benchmark] Key, Seconds)
        {
            static char benchKey[32] = "";
            static bool benchRead = false, bWas = false, wasOn = false;
            static DWORD autoAt = 0;
            if (!benchRead)
            {
                benchRead = true;
                GetPrivateProfileStringA("Benchmark", "Key", "F7", benchKey, sizeof(benchKey), g_files.iniPath);
                int after = GetPrivateProfileIntA("Benchmark", "StartAfterSec", 0, g_files.iniPath);   // hidden, for testing
                if (after > 0) autoAt = GetTickCount() + after * 1000;
                Log("BENCHMARK: %s starts a run (%d s; [Benchmark] Key / Seconds)", benchKey[0] ? benchKey : "no key",
                    GetPrivateProfileIntA("Benchmark", "Seconds", 60, g_files.iniPath));
            }
            WORD bk = KeyVk(benchKey);
            bool bDown = bk && (GetAsyncKeyState(bk) & 0x8000) != 0;
            bool autoNow = autoAt && (LONG)(GetTickCount() - autoAt) >= 0;
            if (autoNow) autoAt = 0;
            if ((bDown && !bWas && GameHasFocus()) || autoNow)
            {
                int r = PacingBenchToggle();
                if (r == 1) PlayChime(CHIME_BENCH_START);
            }
            bWas = bDown;
            int on, lim, saved; double sec;
            PacingBenchState(&on, &sec, &lim, &saved);
            if (wasOn && !on) PlayChime(saved ? CHIME_BENCH_DONE : CHIME_OFF);
            wasOn = on != 0;
        }
        bool down = vk && (GetAsyncKeyState(vk) & 0x8000) != 0;
        if (down && !was && GameHasFocus())
        {
            // A numbered mark with the time on the PC clock, so a tester's
            // note ("mark 3: enemy in the floor") finds its place in the log.
            static int marks = 0;
            SYSTEMTIME st;
            GetLocalTime(&st);
            LONGLONG press = Now();
            InterlockedExchange64(&g_pt.lastMark, press);
            PacingMark();
            Log2("MARK %d by the player at %02d:%02d:%02d (%.0f ms)", ++marks, st.wHour, st.wMinute, st.wSecond,
                Ms(press - g_qpc0));
            if (pendingCount < 16) pending[pendingCount++] = { marks, press };
            WriteMark(marks, st);
            PlayChime(CHIME_MARK);
            if (g_cfg.logging >= 3 && g_ring && InterlockedCompareExchange(&g_captureBusy, 1, 0) == 0)
            {
                Sleep(250);   // let the writer drain the frames up to the key press
                double stampNow = Ms(Now() - g_qpc0);
                Log("CAPTURE: marked by the player (the last %.0f s saved)", CAPTURE_WINDOW_MS / 1000.0);
                void* param = NULL;
                memcpy(&param, &stampNow, sizeof(stampNow));
                HANDLE t = CreateThread(NULL, 0, CaptureLog, param, 0, NULL);
                if (t) CloseHandle(t);
                else InterlockedExchange(&g_captureBusy, 0);
            }
        }
        was = down;
    }
}

// ----------------------------------------------------------------------------
// LIVE CONFIG RELOAD (the Mouse Fix design). Live: Suballocate, ToggleKey,
// [Engine], Logging 0-2, HitchMs, CaptureKey. Read at launch (a change is
// logged as waiting for the next launch): the pool sizes, which are made
// once the device exists, Logging 3, whose ring is allocated at init, and
// Probe, a thread started at init.
// ----------------------------------------------------------------------------
static void LoadConfigLive()
{
    Config c;
    {   // the same reader as boot; only Logging keeps its last value
        Config fb; fb.logging = g_cfg.logging;
        ReadConfig(c, fb);
    }
    if (c.logging >= 3 && !g_ring) { if (g_cfg.logging < 3) Log("config: Logging = 3 takes effect next launch"); c.logging = g_cfg.logging; }
    if (c.logging != g_cfg.logging)
    {
        if (!c.logging) Log("config: Logging = 0 (live) - the log stops here");
        g_cfg.logging = c.logging;
        Log("config: Logging = %d (live)", g_cfg.logging);
    }
    if (c.hitchMs != g_cfg.hitchMs) { g_cfg.hitchMs = c.hitchMs; Log2("config: HitchMs = %d (live)", g_cfg.hitchMs); }
    if (c.maxFps != g_cfg.maxFps)
    {
        g_cfg.maxFps = c.maxFps;
        if (c.maxFps) Log2("config: MaxFps = %d (live)", c.maxFps);
        else Log2("config: MaxFps off (live)");
    }
    if (c.autoCap != g_cfg.autoCap)
    {
        g_cfg.autoCap = c.autoCap;
        Log2("config: AutoCap = %d (live)%s", c.autoCap, c.autoCap && g_cfg.maxFps > 0 ? " - MaxFps is set, so MaxFps wins" : "");
    }
    if (c.timerRes != g_cfg.timerRes) Log2("config: TimerResolution = %d - read at launch, so it takes effect next launch", c.timerRes);
    if (c.dataReadMBs != g_cfg.dataReadMBs)
    {
        g_cfg.dataReadMBs = c.dataReadMBs;
        if (c.dataReadMBs) Log2("FIX: data reads capped at %d MB/s (live)", c.dataReadMBs);
        else Log2("FIX: data read cap off (live)");
    }
    if (c.subGpuTextures != g_cfg.subGpuTextures)
    {
        g_cfg.subGpuTextures = c.subGpuTextures;
        Log2("FIX: GPU-written (UAV) textures %s (live; applies to resources made from now on)",
            c.subGpuTextures ? "suballocated too" : "left as the game makes them");
    }
    if (c.reflex != g_cfg.reflex)
        Log2("config: Reflex = %d - read at launch, so it takes effect next launch", c.reflex);
    if (strcmp(c.captureKey, g_cfg.captureKey))
    {
        strcpy_s(g_cfg.captureKey, sizeof(g_cfg.captureKey), c.captureKey);
        Log2("config: CaptureKey = %s (live)", g_cfg.captureKey[0] ? g_cfg.captureKey : "(off)");
    }
    if (strcmp(c.toggleKey, g_cfg.toggleKey))
    {
        strcpy_s(g_cfg.toggleKey, sizeof(g_cfg.toggleKey), c.toggleKey);
        Log2("config: ToggleKey = %s (live)", g_cfg.toggleKey[0] ? g_cfg.toggleKey : "(off)");
    }
    // Only a change in the file switches the fix, so an unrelated save
    // doesn't undo the toggle key.
    if (c.suballocate != g_cfg.suballocate)
    {
        g_cfg.suballocate = c.suballocate;
        if (!g_sub.tierOk) Log2("FIX: Suballocate = %d (live) - applied once the device is set up", c.suballocate);
        else
        {
            InterlockedExchange(&g_sub.on, c.suballocate);
            char sum[640];
            SubSummary(sum, sizeof(sum));
            Log2("FIX: suballocation switched %s (live) | %s | %ld live, %ld made, %ld fell back",
                c.suballocate ? "ON" : "OFF", sum, g_sub.live, g_sub.made, g_sub.fellBack);
            if (c.suballocate && g_sub.growEvent) SetEvent(g_sub.growEvent);
        }
    }
    {
        char later[160] = {};
        auto wait = [&](bool changed, const char* key)
        {
            if (!changed) return;
            if (later[0]) strcat_s(later, sizeof(later), ", ");
            strcat_s(later, sizeof(later), key);
        };
        wait(c.blockMB != g_cfg.blockMB, "BlockMB");
        wait(c.prewarmBlocks != g_cfg.prewarmBlocks, "PrewarmBlocks");
        wait(c.maxPoolMB != g_cfg.maxPoolMB, "MaxPoolMB");
        wait(c.maxResourceKB != g_cfg.maxResourceKB, "MaxResourceKB");
        wait(c.hostBlockMB != g_cfg.hostBlockMB, "HostBlockMB");
        wait(c.maxHostPoolMB != g_cfg.maxHostPoolMB, "MaxHostPoolMB");
        wait(c.subSysBuffers != g_cfg.subSysBuffers, "SuballocateSystemBuffers");
        wait(c.probe != g_cfg.probe, "Probe");
        if (later[0]) Log2("config: %s changed - read at launch, so it takes effect next launch", later);
    }
    bool engine = c.nEngine != g_cfg.nEngine;
    for (int i = 0; i < c.nEngine && !engine; ++i)
        engine = strcmp(c.engine[i].cls, g_cfg.engine[i].cls) || strcmp(c.engine[i].fld, g_cfg.engine[i].fld) ||
                 strcmp(c.engine[i].val, g_cfg.engine[i].val);
    if (engine)
    {
        EnsureCs(g_engineCs);
        EnterCriticalSection(&g_engineCs.cs);
        memcpy(g_cfg.engine, c.engine, sizeof(g_cfg.engine));
        g_cfg.nEngine = c.nEngine;
        LeaveCriticalSection(&g_engineCs.cs);
        InterlockedExchange(&g_engineDirty, 1);
        if (g_engineWake) SetEvent(g_engineWake);
    }
    Log2("config reloaded");
}

// Watches the ini's timestamp; a save in any editor triggers a live reload
// within about a second. Debounced on a stable timestamp (truncate-then-
// write editors update it before the content lands), and a file too small
// to hold a setting is skipped, warned once per timestamp.
static DWORD WINAPI IniWatchThread(LPVOID)
{
    FILETIME last = { 0, 0 }, pend = { 0, 0 };
    int stable = 0;
    for (;;)
    {
        Sleep(500);
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExA(g_files.iniPath, GetFileExInfoStandard, &fad))
            continue;
        if (!last.dwLowDateTime && !last.dwHighDateTime)
        { last = fad.ftLastWriteTime; continue; }
        if (CompareFileTime(&fad.ftLastWriteTime, &last) == 0)
        { stable = 0; continue; }
        if (CompareFileTime(&fad.ftLastWriteTime, &pend) != 0)
        { pend = fad.ftLastWriteTime; stable = 0; continue; }
        if (++stable < 2) continue;
        if (fad.nFileSizeHigh == 0 && fad.nFileSizeLow < 8)
        {
            static FILETIME lastWarn = { 0, 0 };
            if (CompareFileTime(&fad.ftLastWriteTime, &lastWarn) != 0)
            {
                Log2("ini reload skipped - file looks incomplete");
                lastWarn = fad.ftLastWriteTime;
            }
            continue;
        }
        last = fad.ftLastWriteTime;
        stable = 0;
        LoadConfigLive();
    }
}

// ----------------------------------------------------------------------------
// Init
// ----------------------------------------------------------------------------
static bool HookExport(const char* dll, const char* fn, void* detour, void** orig, const char* label)
{
    HMODULE m = LoadLibraryA(dll);
    void* target = m ? (void*)GetProcAddress(m, fn) : NULL;
    if (!target) { Log("%s NOT FOUND (%s!%s)", label, dll, fn); return false; }
    MH_STATUS s;
    {
        HookLock lock;
        s = MH_CreateHook(target, detour, orig);
        if (s == MH_OK) s = MH_EnableHook(target);
    }
    char mod[MAX_PATH]; UINT_PTR base;
    ModuleOf(target, mod, sizeof(mod), &base);
    Log("%s %s (%s+0x%llX)", label, s == MH_OK ? "hooked" : MH_StatusToString(s),
        strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, (unsigned long long)((UINT_PTR)target - base));
    return s == MH_OK;
}

// ----------------------------------------------------------------------------
// Deferred VirtualFree(MEM_RELEASE) ([Fix] DeferVirtualFree)
// ----------------------------------------------------------------------------
// UE4/UE5's FMallocBinned2 frees large OS allocations (>32 KB) by calling
// VirtualFree(ptr, 0, MEM_RELEASE) synchronously on GameThread and RenderThread
// during level unloads and GC. On multi-core Windows 11 with a large resident
// working set, every MEM_RELEASE takes the kernel VAD lock and triggers cross-core
// TLB shootdowns (Stellar Blade traversal capture: 20-60 ms per frame in
// ntdll!ZwFreeVirtualMemory on GameThread & RenderThread). Offloading MEM_RELEASE
// to a dedicated background thread removes those stalls while draining immediately
// if any caller ever passes a non-NULL address to VirtualAlloc(MEM_RESERVE).
typedef BOOL   (WINAPI* PFN_VirtualFree)(LPVOID, SIZE_T, DWORD);
typedef LPVOID (WINAPI* PFN_VirtualAlloc)(LPVOID, SIZE_T, DWORD, DWORD);
static PFN_VirtualFree  o_VirtualFree  = NULL;
static PFN_VirtualAlloc o_VirtualAlloc = NULL;

static const UINT VF_CAP = 4096;   // power of 2
struct DeferVfState
{
    SRWLOCK            lock    = SRWLOCK_INIT;
    CONDITION_VARIABLE cv      = CONDITION_VARIABLE_INIT;
    CONDITION_VARIABLE drainCv = CONDITION_VARIABLE_INIT;
    LPVOID             buf[VF_CAP] = {};
    UINT               head = 0, tail = 0, count = 0, inFlight = 0;
    volatile LONG      active  = 0;
    volatile LONG      started = 0;
    volatile LONG      pending = 0;
    DWORD              workerTid = 0;
    volatile LONG64    deferred = 0, syncFallback = 0, drains = 0, failed = 0;
};
static DeferVfState g_vf;

static void VfDisable() { InterlockedExchange(&g_vf.active, 0); }

static void VfDrain()
{
    InterlockedIncrement64(&g_vf.drains);
    AcquireSRWLockExclusive(&g_vf.lock);
    WakeConditionVariable(&g_vf.cv);
    while (g_vf.count > 0 || g_vf.inFlight > 0)
        SleepConditionVariableSRW(&g_vf.drainCv, &g_vf.lock, 5, 0);
    ReleaseSRWLockExclusive(&g_vf.lock);
}

static DWORD WINAPI VfWorker(LPVOID)
{
    SetThreadDescription(GetCurrentThread(), L"Glidepath VirtualFree");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    LPVOID batch[64];
    for (;;)
    {
        UINT n = 0;
        AcquireSRWLockExclusive(&g_vf.lock);
        while (g_vf.count == 0)
            SleepConditionVariableSRW(&g_vf.cv, &g_vf.lock, INFINITE, 0);
        while (n < 64 && g_vf.count > 0)
        {
            batch[n++] = g_vf.buf[g_vf.head];
            g_vf.head = (g_vf.head + 1) & (VF_CAP - 1);
            --g_vf.count;
        }
        g_vf.inFlight += n;
        ReleaseSRWLockExclusive(&g_vf.lock);

        for (UINT i = 0; i < n; ++i)
        {
            if (o_VirtualFree && !o_VirtualFree(batch[i], 0, MEM_RELEASE))
                InterlockedIncrement64(&g_vf.failed);
        }

        AcquireSRWLockExclusive(&g_vf.lock);
        g_vf.inFlight -= n;
        if (g_vf.count == 0 && g_vf.inFlight == 0)
        {
            InterlockedExchange(&g_vf.pending, 0);
            WakeAllConditionVariable(&g_vf.drainCv);
        }
        else
        {
            InterlockedExchange(&g_vf.pending, (LONG)(g_vf.count + g_vf.inFlight));
        }
        ReleaseSRWLockExclusive(&g_vf.lock);
    }
}

static BOOL WINAPI h_VirtualFree(LPVOID lpAddress, SIZE_T dwSize, DWORD dwFreeType)
{
    if (!g_vf.active || dwFreeType != MEM_RELEASE || dwSize != 0 || !lpAddress ||
        (((UINT_PTR)lpAddress & 0xFFFFu) != 0) || GetCurrentThreadId() == g_vf.workerTid)
        return o_VirtualFree(lpAddress, dwSize, dwFreeType);

    bool queued = false, wake = false;
    AcquireSRWLockExclusive(&g_vf.lock);
    if (g_vf.active && g_vf.count < VF_CAP)
    {
        g_vf.buf[g_vf.tail] = lpAddress;
        g_vf.tail = (g_vf.tail + 1) & (VF_CAP - 1);
        ++g_vf.count;
        wake = (g_vf.inFlight == 0 && g_vf.count == 1);
        InterlockedExchange(&g_vf.pending, (LONG)(g_vf.count + g_vf.inFlight));
        queued = true;
    }
    ReleaseSRWLockExclusive(&g_vf.lock);
    if (queued)
    {
        if (wake) WakeConditionVariable(&g_vf.cv);
        InterlockedIncrement64(&g_vf.deferred);
        return TRUE;
    }
    InterlockedIncrement64(&g_vf.syncFallback);
    return o_VirtualFree(lpAddress, dwSize, dwFreeType);
}

static LPVOID WINAPI h_VirtualAlloc(LPVOID lpAddress, SIZE_T dwSize, DWORD flAllocationType, DWORD flProtect)
{
    if (lpAddress && (flAllocationType & MEM_RESERVE) && g_vf.pending > 0 && GetCurrentThreadId() != g_vf.workerTid)
        VfDrain();
    return o_VirtualAlloc(lpAddress, dwSize, flAllocationType, flProtect);
}

static void VfActivate()
{
    if (InterlockedExchange(&g_vf.started, 1) != 0) return;
    DWORD tid = 0;
    HANDLE t = CreateThread(NULL, 0, VfWorker, NULL, 0, &tid);
    if (!t) { Log("VIRTUALFREE: failed to start background worker - staying off"); return; }
    g_vf.workerTid = tid;
    CloseHandle(t);
    bool okF = HookExport("KERNELBASE.dll", "VirtualFree", (void*)h_VirtualFree, (void**)&o_VirtualFree, "deferred VirtualFree");
    bool okA = HookExport("KERNELBASE.dll", "VirtualAlloc", (void*)h_VirtualAlloc, (void**)&o_VirtualAlloc, "VirtualAlloc drain guard");
    if (okF && okA)
    {
        InterlockedExchange(&g_vf.active, 1);
        Log("VIRTUALFREE: deferred MEM_RELEASE ON (queue %u, background worker tid %lu)", VF_CAP, (unsigned long)tid);
    }
    else
    {
        Log("VIRTUALFREE: hook failed - staying off");
    }
}

static void VfStatsLog()
{
    if (g_vf.deferred || g_vf.drains || g_vf.syncFallback || g_vf.failed)
        Log2("VIRTUALFREE: deferred %lld, sync fallback %lld, drains %lld, failed %lld",
             g_vf.deferred, g_vf.syncFallback, g_vf.drains, g_vf.failed);
}

// ----------------------------------------------------------------------------
// VRAM slack adjustment (IDXGIAdapter3::QueryVideoMemoryInfo)
// ----------------------------------------------------------------------------
// Windows counts free, immediately reusable pages inside Glidepath's DEFAULT /
// ZEROED / ZEROED_SM heaps as CurrentUsage. Engines that size texture streaming
// off QueryVideoMemoryInfo (e.g. RE Engine in RE4 Remake) see 500-1000+ MB of
// phantom VRAM load and prematurely down-mip textures (e.g. opening/closing the
// inventory). Subtracting 75% of genuinely free reusable pool bytes (never dead
// unrecycled ZEROED bytes, leaving a 25% fragmentation buffer) gives the game
// an honest view of live VRAM while Glidepath's own MemoryInfo() calls
// o_QueryVideoMemoryInfo directly and always enforces the true Windows budget.
static UINT64 SubPoolFreeGpuBytes()
{
    UINT64 pages = 0;
    for (int i = 0; i < POOL_COUNT; ++i)
    {
        if (g_sub.pools[i].type != D3D12_HEAP_TYPE_DEFAULT) continue;
        LONG64 f = g_sub.pools[i].freePages;
        if (f > 0) pages += (UINT64)f;
    }
    return pages * (UINT64)SUB_PAGE;
}

static SRWLOCK         g_vramAdapLock = SRWLOCK_INIT;
static struct { IDXGIAdapter3* ptr; bool match; } g_vramAdapCache[8] = {};
static int             g_vramAdapN = 0;
static volatile LONG   g_vramHooked = 0;
static volatile LONG64 g_vramAdjCalls = 0, g_vramAdjSub = 0, g_vramAdjSeen = 0, g_vramAdjBudget = 0;

static bool AdapterMatchesGame(IDXGIAdapter3* self)
{
    if (!self || !g_adapterKnown) return false;
    AcquireSRWLockShared(&g_vramAdapLock);
    for (int i = 0; i < g_vramAdapN; ++i)
    {
        if (g_vramAdapCache[i].ptr == self)
        {
            bool m = g_vramAdapCache[i].match;
            ReleaseSRWLockShared(&g_vramAdapLock);
            return m;
        }
    }
    ReleaseSRWLockShared(&g_vramAdapLock);
    DXGI_ADAPTER_DESC1 d = {};
    bool match = SUCCEEDED(self->GetDesc1(&d)) &&
                 d.AdapterLuid.LowPart == g_adapterLuid.LowPart &&
                 d.AdapterLuid.HighPart == g_adapterLuid.HighPart;
    AcquireSRWLockExclusive(&g_vramAdapLock);
    bool exists = false;
    for (int i = 0; i < g_vramAdapN; ++i) if (g_vramAdapCache[i].ptr == self) { exists = true; break; }
    if (!exists)
    {
        int idx = g_vramAdapN < 8 ? g_vramAdapN++ : 7;
        g_vramAdapCache[idx] = { self, match };
    }
    ReleaseSRWLockExclusive(&g_vramAdapLock);
    return match;
}

static HRESULT STDMETHODCALLTYPE h_QueryVideoMemoryInfo(IDXGIAdapter3* self, UINT nodeIndex,
                                                        DXGI_MEMORY_SEGMENT_GROUP seg,
                                                        DXGI_QUERY_VIDEO_MEMORY_INFO* info)
{
    HRESULT hr = o_QueryVideoMemoryInfo(self, nodeIndex, seg, info);
    if (SUCCEEDED(hr) && info && seg == DXGI_MEMORY_SEGMENT_GROUP_LOCAL &&
        g_sub.on && g_sub.tierOk && AdapterMatchesGame(self))
    {
        UINT64 freeBytes = SubPoolFreeGpuBytes();
        UINT64 adj = (freeBytes * 3) / 4;   // 75% of free reusable pages (25% fragmentation margin)
        if (adj > 0)
        {
            info->CurrentUsage = info->CurrentUsage > adj ? info->CurrentUsage - adj : 0;
            InterlockedIncrement64(&g_vramAdjCalls);
            InterlockedExchange64(&g_vramAdjSub, (LONG64)adj);
            InterlockedExchange64(&g_vramAdjSeen, (LONG64)info->CurrentUsage);
            InterlockedExchange64(&g_vramAdjBudget, (LONG64)info->Budget);
        }
    }
    return hr;
}

static void HookAdapterVram(IDXGIAdapter3* a)
{
    if (!a || InterlockedExchange(&g_vramHooked, 1) != 0) return;
    void* target = (*(void***)a)[VT_A_QueryVideoMemoryInfo];
    if (!target) return;
    MH_STATUS s;
    {
        HookLock lock;
        s = MH_CreateHook(target, (void*)h_QueryVideoMemoryInfo, (void**)&o_QueryVideoMemoryInfo);
        if (s == MH_OK) s = MH_EnableHook(target);
    }
    char mod[MAX_PATH]; UINT_PTR base;
    ModuleOf(target, mod, sizeof(mod), &base);
    Log("VRAM report (IDXGIAdapter3::QueryVideoMemoryInfo) %s (%s+0x%llX)",
        s == MH_OK ? "hooked" : MH_StatusToString(s),
        strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, (unsigned long long)((UINT_PTR)target - base));
}

static void VramReportStatsLog()
{
    if (g_vramAdjCalls)
        Log2("VRAM REPORT: %lld QueryVideoMemoryInfo calls adjusted (last: subtracted %.0f MB free pool slack -> game sees %.0f of %.0f MB)",
             g_vramAdjCalls, g_vramAdjSub / 1048576.0, g_vramAdjSeen / 1048576.0, g_vramAdjBudget / 1048576.0);
}

// The d3d12.dll the game will load, and whether it's a replacement (SCSKiller's, a wrapper's: I16).
static bool LogD3D12File()
{
    HMODULE m = GetModuleHandleA("d3d12.dll");
    char path[MAX_PATH] = "", sys[MAX_PATH] = "", ver[48] = "no version";
    if (!m || !GetModuleFileNameA(m, path, MAX_PATH)) return false;
    DWORD h = 0, size = GetFileVersionInfoSizeA(path, &h);
    if (size)
    {
        void* buf = malloc(size);
        VS_FIXEDFILEINFO* fi = NULL; UINT len = 0;
        if (buf && GetFileVersionInfoA(path, 0, size, buf) && VerQueryValueA(buf, "\\", (void**)&fi, &len) && fi)
            _snprintf_s(ver, sizeof(ver), _TRUNCATE, "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                        HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
        free(buf);
    }
    UINT n = GetSystemDirectoryA(sys, MAX_PATH);
    bool windows = n && _strnicmp(path, sys, n) == 0;
    Log("d3d12.dll: %s (%s)%s", path, ver, windows ? "" : " - NOT Windows' own, so Windows' is hooked as well (I16)");
    return n && !windows;
}

// ----------------------------------------------------------------------------
// GLIDEPATH: [Advanced] LoadD3D12Early = 0 - hook Windows' own d3d12.dll when
// someone else loads it. The DLL load notification runs under the loader lock,
// so the export is found by reading the image directly (no GetProcAddress, no
// LoadLibrary) and the log line waits for a normal thread.
// ----------------------------------------------------------------------------
struct GpUnicode { USHORT Length, MaximumLength; PWSTR Buffer; };
struct GpDllNotifyData { ULONG Flags; const GpUnicode* FullDllName; const GpUnicode* BaseDllName; PVOID DllBase; ULONG SizeOfImage; };
typedef VOID (CALLBACK* PFN_GpDllNotify)(ULONG reason, const GpDllNotifyData* data, PVOID ctx);
typedef LONG (NTAPI* PFN_LdrRegisterDllNotification)(ULONG, PFN_GpDllNotify, PVOID, PVOID*);
static volatile LONG g_d3d12Hooked = 0;
static volatile LONG g_d3d12HookStatus = -1;   // the MH_STATUS, or -2: export not found
static HANDLE g_d3d12HookedEvent;
static wchar_t g_sysD3D12[MAX_PATH];

static void* ExportOf(BYTE* base, const char* name)
{
    __try
    {
        IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
        IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (!dd.VirtualAddress) return NULL;
        IMAGE_EXPORT_DIRECTORY* ed = (IMAGE_EXPORT_DIRECTORY*)(base + dd.VirtualAddress);
        DWORD* names = (DWORD*)(base + ed->AddressOfNames);
        WORD* ords = (WORD*)(base + ed->AddressOfNameOrdinals);
        DWORD* funcs = (DWORD*)(base + ed->AddressOfFunctions);
        for (DWORD i = 0; i < ed->NumberOfNames; ++i)
            if (strcmp((const char*)(base + names[i]), name) == 0)
            {
                DWORD rva = funcs[ords[i]];
                if (rva >= dd.VirtualAddress && rva < dd.VirtualAddress + dd.Size) return NULL;   // a forwarder
                return base + rva;
            }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return NULL;
}

static void HookSysD3D12(BYTE* base)
{
    if (InterlockedExchange(&g_d3d12Hooked, 1)) return;
    void* target = ExportOf(base, "D3D12CreateDevice");
    LONG st = -2;
    if (target)
    {
        st = MH_CreateHook(target, (void*)h_D3D12CreateDeviceSys, (void**)&o_D3D12CreateDeviceSys);
        if (st == MH_OK) st = MH_EnableHook(target);
    }
    InterlockedExchange(&g_d3d12HookStatus, st);
    if (g_d3d12HookedEvent) SetEvent(g_d3d12HookedEvent);
}

static VOID CALLBACK OnDllNotify(ULONG reason, const GpDllNotifyData* d, PVOID)
{
    if (reason != 1 || !d || !d->FullDllName || !d->FullDllName->Buffer) return;   // 1: loaded
    size_t n = d->FullDllName->Length / sizeof(wchar_t);
    if (n == wcslen(g_sysD3D12) && _wcsnicmp(d->FullDllName->Buffer, g_sysD3D12, n) == 0)
        HookSysD3D12((BYTE*)d->DllBase);
}

static DWORD WINAPI D3D12HookLogThread(LPVOID)
{
    WaitForSingleObject(g_d3d12HookedEvent, INFINITE);
    LONG st = g_d3d12HookStatus;
    Log("D3D12CreateDevice (Windows' own) %s - hooked as it loaded (LoadD3D12Early = 0)",
        st == -2 ? "NOT FOUND" : MH_StatusToString((MH_STATUS)st));
    return 0;
}

static void WaitForD3D12()
{
    UINT n = GetSystemDirectoryW(g_sysD3D12, MAX_PATH);
    if (!n || n > MAX_PATH - 12) { Log("D3D12: no system folder - not hooked"); return; }
    wcscat_s(g_sysD3D12, L"\\d3d12.dll");
    g_d3d12HookedEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, D3D12HookLogThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    HMODULE already = GetModuleHandleW(g_sysD3D12);
    if (already) { HookSysD3D12((BYTE*)already); return; }
    PFN_LdrRegisterDllNotification reg = (PFN_LdrRegisterDllNotification)GetProcAddress(GetModuleHandleA("ntdll.dll"), "LdrRegisterDllNotification");
    PVOID cookie = NULL;
    LONG s = reg ? reg(0, OnDllNotify, NULL, &cookie) : -1;
    Log("D3D12: LoadD3D12Early = 0 - not loading d3d12.dll; Windows' own is hooked when the game or a mod loads it%s",
        s == 0 ? "" : " (notification NOT registered - no D3D12 hooks this session)");
    // the notification stays registered: unregistering it from inside the callback isn't allowed
}

static DWORD WINAPI InitThread(LPVOID)
{
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_qpcFreq = f.QuadPart;
    g_qpc0 = Now();
    LoadConfig();
    p_GetThreadDescription = (PFN_GetThreadDescription)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");

    time_t now = time(NULL);
    char ts[64] = {0};
    ctime_s(ts, sizeof(ts), &now);
    if (ts[0]) { size_t n = strlen(ts); if (n && ts[n - 1] == '\n') ts[n - 1] = '\0'; }
    Log("--- Glidepath v%s%s (build %s) --- %s", MOD_VERSION, BUILD_KIND, BUILD_STAMP, ts);
    Log(g_files.iniCreated ? "glidepath.ini not found - created with defaults"
                           : "config loaded from glidepath.ini");
#ifdef TEST_BUILD
    Log("config: MemoryFix = %d | StreamingFix = %d | ToggleKey = %s | CaptureKey = %s | Logging = %d (the rest: defaults)",
        g_cfg.suballocate, g_cfg.nEngine ? 1 : 0, g_cfg.toggleKey[0] ? g_cfg.toggleKey : "(off)",
        g_cfg.captureKey[0] ? g_cfg.captureKey : "(off)", g_cfg.logging);
#else
    Log("config: Logging = %d | HitchMs = %d | CaptureKey = %s", g_cfg.logging, g_cfg.hitchMs,
        g_cfg.captureKey[0] ? g_cfg.captureKey : "(off)");
    Log("config: Suballocate = %d | ToggleKey = %s | BlockMB = %d | PrewarmBlocks = %d | MaxPoolMB = %d | MaxResourceKB = %d"
        " | HostBlockMB = %d | MaxHostPoolMB = %d",
        g_cfg.suballocate, g_cfg.toggleKey[0] ? g_cfg.toggleKey : "(off)", g_cfg.blockMB, g_cfg.prewarmBlocks,
        g_cfg.maxPoolMB, g_cfg.maxResourceKB, g_cfg.hostBlockMB, g_cfg.maxHostPoolMB);
    Log("config: MaxFps = %d | Reflex = %d | DataReadMBs = %d | RaiseDirectQueue = %d", g_cfg.maxFps, g_cfg.reflex,
        g_cfg.dataReadMBs, g_cfg.raiseDirectQueue);
    Log("config: AutoCap = %d | TimerResolution = %d | FrameTimes = %d", g_cfg.autoCap, g_cfg.timerRes, g_cfg.frameTimes);
    Log("config: RaiseCopyQueue = %d | SuballocateGpuWrittenTextures = %d | SuballocateZeroed = %d", g_cfg.raiseCopyQueue,
        g_cfg.subGpuTextures, g_cfg.subZeroed);
    Log("config: ZeroedGpuWrittenTextures = %d | SuballocateNotResident = %d | DeferVirtualFree = %d",
        g_cfg.subZeroedUavTex, g_cfg.subNotResident, g_cfg.deferVirtualFree);
    Log("config: Probe = %d | CrashInfo = %d | [Engine] %d setting%s", g_cfg.probe, g_cfg.crashInfo, g_cfg.nEngine, g_cfg.nEngine == 1 ? "" : "s");
    if (g_cfg.fakeVramMB || g_cfg.debugLayer)
        Log("config: TESTING - FakeVramMB = %d | DebugLayer = %d", g_cfg.fakeVramMB, g_cfg.debugLayer);
    for (int i = 0; i < g_cfg.nEngine; ++i)
        Log("config:   %s.%s = %s", g_cfg.engine[i].cls, g_cfg.engine[i].fld, g_cfg.engine[i].val);
#endif
    {
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(NULL, exe, MAX_PATH);
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        GetFileAttributesExA(exe, GetFileExInfoStandard, &fa);
        unsigned long long size = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
        // GLIDEPATH: no per-game build check - nothing here depends on the game's code
        Log("game: %s (%llu bytes)", exe, size);
    }
    {
        char cpu[96] = "CPU n/a";
        DWORD n = sizeof(cpu);
        RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString",
                     RRF_RT_REG_SZ, NULL, cpu, &n);
        for (char* c = cpu + strlen(cpu); c > cpu && c[-1] == ' '; ) *--c = 0;   // some CPUs pad the name
        char win[32] = "?", ver[32] = "";
        n = sizeof(win); RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "CurrentBuild", RRF_RT_REG_SZ, NULL, win, &n);
        n = sizeof(ver); RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "DisplayVersion", RRF_RT_REG_SZ, NULL, ver, &n);
        MEMORYSTATUSEX ms = { sizeof(ms) };
        GlobalMemoryStatusEx(&ms);
        SYSTEM_INFO si = {};
        GetNativeSystemInfo(&si);
        Log("SYSTEM: %s, %lu threads | %.1f GB RAM (%.1f GB free) | Windows build %s%s%s",
            cpu, si.dwNumberOfProcessors, ms.ullTotalPhys / 1073741824.0, ms.ullAvailPhys / 1073741824.0,
            win, ver[0] ? ", " : "", ver);
    }
    {
        char self[MAX_PATH] = "";
        GetModuleFileNameA(g_files.module, self, MAX_PATH);
        Log("loaded as %s", self);
    }
    KeepOnCacheCores(g_files.iniPath);
    bool prefetchHooks = false;
    // GLIDEPATH: loaded as version.dll (proxy.cpp); the Engine.ini step ran in DllMain
    if (g_safeSummary[0]) Log("%s", g_safeSummary);
    Log("%s", g_ueSummary[0] ? g_ueSummary : "UE: (nothing done)");
    if (g_envSummary[0]) Log("%s", g_envSummary);
    {   // GLIDEPATH: the pipeline recorder reads its file now, before the game's device exists
        char dir[MAX_PATH];
        strncpy_s(dir, sizeof(dir), g_files.iniPath, _TRUNCATE);
        char* slash = strrchr(dir, '\\');
        if (slash) slash[1] = 0;
        PsoSetLog(Log);
        PsoInit(g_files.iniPath, dir);
        RtPsoInit(g_files.iniPath, dir, Log);   // GLIDEPATH 0.7.4: ray tracing pipelines
        SamplerSetLog(Log);
        SamplerInit(g_files.iniPath, dir);
        ExcLogInit(g_files.iniPath, dir, Log);   // GLIDEPATH 0.7.2: [Diagnostics] ExceptionLog
        OverlaySetLog(Log);        // GLIDEPATH 0.6.1: the in-game stats panel
        OverlayInit(g_files.iniPath);
        PacingSetLog(Log);          // GLIDEPATH 0.6: timer resolution, session recorder
        PacingInit(g_files.iniPath, dir, g_cfg.timerRes, g_cfg.frameTimes);
        PacingBenchInit(g_files.iniPath, dir, GetPrivateProfileIntA("Benchmark", "Seconds", 60, g_files.iniPath));
        LatencyInit(g_files.iniPath, Log);   // GLIDEPATH 0.6.2: [FrameRate] LowLatency, a short frame queue
        PrefetchSetLog(Log);        // GLIDEPATH 0.6.2: game files read ahead into Windows' cache
        prefetchHooks = PrefetchInit(g_files.iniPath, dir);   // its hooks go in once MinHook is up, below
        UeConSetLog(Log);           // GLIDEPATH (experimental): console variables set after startup
        UeConInit(g_files.iniPath);
    }
    if (g_pt.v)
        Log("POOL TEST: test %d of %d - %s (try %d) | results to %s", g_pt.n, g_pt.count, g_pt.v->name, g_pt.tries, g_pt.out);
    {   // OptiScaler's frame generation needs NVIDIA Reflex, which Reflex = 0 keeps out (trexy, I15; Q37)
        char opti[MAX_PATH];
        DWORD len = GetModuleFileNameA(NULL, opti, MAX_PATH);
        char* slash = len ? strrchr(opti, '\\') : NULL;
        if (slash)
        {
            strcpy_s(slash + 1, MAX_PATH - (slash + 1 - opti), "OptiScaler.ini");
            if (GetFileAttributesA(opti) != INVALID_FILE_ATTRIBUTES)
                Log(g_cfg.reflex ? "OptiScaler found (OptiScaler.ini in the game folder), Reflex = 1"
                                 : "OptiScaler found (OptiScaler.ini in the game folder) with Reflex = 0: if you use its frame "
                                   "generation, set Reflex = 1 in glidepath.ini - frame gen needs it");
        }
    }
    Log("clock: QPC frequency %lld, qpc0 %lld (stamps are ms since qpc0; PresentMon's TimeInQPC is the same clock)",
        g_qpcFreq, g_qpc0);

    if (g_cfg.logging >= 3)
    {
        g_ring = (Event*)VirtualAlloc(NULL, sizeof(Event) * RING_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g_ring) Log("ring: allocation FAILED - per-request lines off this session");
    }

    MH_STATUS mh = MH_Initialize();
    if (mh != MH_OK) Log("MinHook init FAILED (%s) - nothing hooked", MH_StatusToString(mh));
    else
    {
        MonoGcInit(g_files.iniPath, Log, GpHookCode);   // GLIDEPATH 0.6.9: [Mono] GCParams - first: Mono starts early
        LevelStreamInit(g_files.iniPath, Log, GpHookCode);           // GLIDEPATH 0.6.9: [Streaming] TimeSliceBlockingLevels
        GpuDiagInit(g_files.iniPath, Log, GpHookCode);               // GLIDEPATH 0.6.9: [Diagnostics] GpuTimer, RtBuildLog
        BenchInit(g_files.iniPath, Log);                             // GLIDEPATH 0.6.9: [Benchmark] Summary, FrameDumpSeconds
        HookExport("gdi32.dll", "D3DKMTWaitForSynchronizationObjectFromCpu", (void*)h_KmtWait,
                   (void**)&o_KmtWait, "residency wait (D3DKMTWaitForSynchronizationObjectFromCpu)");
        HookExport("ntdll.dll", "NtTerminateProcess", (void*)h_NtTerminateProcess, (void**)&o_NtTerminateProcess,
                   "process exit (NtTerminateProcess, for safe mode)");
        DisplayCacheInit(g_files.iniPath, Log, GpHookCode);   // GLIDEPATH 0.6.8: [Fix] CacheDisplayModes
        DeviceIoInit(g_files.iniPath, Log, GpHookCode);    // GLIDEPATH 0.6.8: [Fix] CacheDeviceNames, [Diagnostics] SlowCalls
        DriverHeapInit(g_files.iniPath, Log, GpHookCode);  // GLIDEPATH 0.6.8: [Fix] DriverHeaps
        FuncTimerInit(g_files.iniPath, Log, GpHookCode);   // GLIDEPATH 0.7.2: [Diagnostics] TimeFunctions
        { char d3[MAX_PATH]; strncpy_s(d3, sizeof(d3), g_files.iniPath, _TRUNCATE); char* sl = strrchr(d3, '\\'); if (sl) *sl = 0; W3RtInit(g_files.iniPath, d3, Log, GpHookCode); }   // GLIDEPATH 0.7.2: [Witcher3] RtTimeline
        W3ProxInit(g_files.iniPath, Log, GpHookCode);   // GLIDEPATH 0.7.2: [Witcher3] ParallelProximity
        { char pd[MAX_PATH]; strncpy_s(pd, sizeof(pd), g_files.iniPath, _TRUNCATE); char* sl = strrchr(pd, '\\'); if (sl) *sl = 0; PreloadInit(g_files.iniPath, pd, Log); }   // GLIDEPATH 0.7.2: [Preload] Learn, Keep, Preload
        if (prefetchHooks)   // GLIDEPATH 0.6.2: [Prefetch] notes what the game reads
        {
            HookExport("ntdll.dll", "NtReadFile", (void*)h_NtReadFile, (void**)&o_NtReadFile, "file reads (NtReadFile, for [Prefetch])");
            HookExport("ntdll.dll", "NtClose", (void*)h_NtClose, (void**)&o_NtClose, "handle closes (NtClose, for [Prefetch])");
        }
        {   // GLIDEPATH 0.4: [Input] Mode = record / replay (needs MinHook, so here)
            char dir[MAX_PATH];
            strncpy_s(dir, sizeof(dir), g_files.iniPath, _TRUNCATE);
            char* slash = strrchr(dir, '\\');
            if (slash) slash[1] = 0;
            InputSetLog(Log);
            InputInit(g_files.iniPath, dir);
        }
        // GLIDEPATH 0.4: kernel present calls, the frame timing fallback (quiet unless needed)
        {
            HMODULE w = LoadLibraryA("win32u.dll");
            char got[256] = "";
            for (int i = 0; i < KMT_N; ++i)
            {
                void* t = w ? (void*)GetProcAddress(w, KMT_PRESENT_FNS[i]) : NULL;
                if (!t) continue;
                HookLock lock;
                if (MH_CreateHook(t, KMT_DETOURS[i], (void**)&o_kmtP[i]) == MH_OK && MH_EnableHook(t) == MH_OK)
                    _snprintf_s(got + strlen(got), sizeof(got) - strlen(got), _TRUNCATE, "%s%s", got[0] ? ", " : "", KMT_PRESENT_FNS[i]);
            }
            Log("frame timing fallback: kernel present calls hooked (%s)", got[0] ? got : "none");
        }
        if (GetModuleHandleA("D3D12Core.dll"))
            Log("note: D3D12Core.dll already loaded at init - the device may predate the hook (fallback armed)");
        // GLIDEPATH: [Advanced] LoadD3D12Early = 0 - don't load d3d12.dll ourselves. A mod
        // that IS d3d12.dll (RE4RS in RE4) has to be the first to load DirectX 12, to
        // switch the game to its own runtime; loading it from here froze RE4 at its
        // first device (2026-11-30). Instead Windows' own d3d12.dll is hooked the
        // moment anyone loads it (DLL load notification).
        if (GetPrivateProfileIntA(INI_ADV, "LoadD3D12Early", 1, g_files.iniPath))
        {
            HookExport("d3d12.dll", "D3D12CreateDevice", (void*)h_D3D12CreateDevice,
                       (void**)&o_D3D12CreateDevice, "D3D12CreateDevice");
            if (LogD3D12File())
            {
                char sys[MAX_PATH] = "";
                if (GetSystemDirectoryA(sys, MAX_PATH) && strcat_s(sys, sizeof(sys), "\\d3d12.dll") == 0)
                    HookExport(sys, "D3D12CreateDevice", (void*)h_D3D12CreateDeviceSys,
                               (void**)&o_D3D12CreateDeviceSys, "D3D12CreateDevice (Windows' own)");
            }
        }
        else WaitForD3D12();
        // GLIDEPATH 0.6.2: Direct3D 11 games - frame timing, the cap, the stats panel (not the memory or shader fixes)
        if (GetPrivateProfileIntA(INI_ADV, "Direct3D11", 1, g_files.iniPath))
        {
            HookExport("d3d11.dll", "D3D11CreateDevice", (void*)h_D3D11CreateDevice, (void**)&o_D3D11CreateDevice, "D3D11CreateDevice");
            HookExport("d3d11.dll", "D3D11CreateDeviceAndSwapChain", (void*)h_D3D11CreateDeviceAndSwapChain,
                       (void**)&o_D3D11CreateDeviceAndSwapChain, "D3D11CreateDeviceAndSwapChain");
        }
        // GLIDEPATH: no NtReadFile hook - the read throttle targets Frostbite's archives
        if (!g_cfg.reflex)
        {
            if (GetModuleHandleA("sl.reflex.dll")) Log("REFLEX: sl.reflex.dll already loaded - too late to keep it out this session");
            HookExport("ntdll.dll", "LdrLoadDll", (void*)h_LdrLoadDll, (void**)&o_LdrLoadDll, "DLL loads (LdrLoadDll, to keep sl.reflex.dll out)");
        }
    }

    Log("--- glidepath init done ---");

    HANDLE t;
    // GLIDEPATH: no EarlyEngineThread / EngineThread / probe - they read and write
    // Frostbite's settings objects in the game's memory (frostbite.h)
    if ((t = CreateThread(NULL, 0, FallbackThread, NULL, 0, NULL))) CloseHandle(t);
    if ((t = CreateThread(NULL, 0, QueueStatsThread, NULL, 0, NULL))) CloseHandle(t);
    if (o_NtReadFile && (t = CreateThread(NULL, 0, ThrottleThread, NULL, 0, NULL))) CloseHandle(t);
    if (g_cfg.logging >= 3 && g_ring)
        if ((t = CreateThread(NULL, 0, WriterThread, NULL, 0, NULL))) CloseHandle(t);
    if ((t = CreateThread(NULL, 0, KeyThread, NULL, 0, NULL))) CloseHandle(t);
    if ((t = CreateThread(NULL, 0, IniWatchThread, NULL, 0, NULL))) CloseHandle(t);
    return 0;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        // Nothing but thread creation under the loader lock (the Mouse Fix
        // rule): config I/O, LoadLibrary and hooking all run in InitThread.
        DisableThreadLibraryCalls(h);
        // GLIDEPATH: the same file may sit beside the game under several names (winmm,
        // version, dinput8, dxgi) - next to another mod that already is one of them (Stellar
        // Blade's CPS uses winmm.dll), or when it isn't known which one the game loads. Only
        // the first copy loaded runs the fix; the others only pass calls through.
        {
            wchar_t name[64];
            wsprintfW(name, L"Local\\Glidepath-%lu", GetCurrentProcessId());
            HANDLE m = CreateMutexW(NULL, FALSE, name);   // kept open for the process's life
            if (m && GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(m); return TRUE; }
        }
        g_files.module = h;
        // GLIDEPATH: the game's Engine.ini has to be written before the engine
        // reads its config, so here rather than in InitThread (kernel32 + CRT
        // only, see ue5.cpp). A missing glidepath.ini is created first.
        {
            char ini[MAX_PATH] = {};
            DWORD n = GetModuleFileNameA(h, ini, MAX_PATH);
            char* slash = (n && n < MAX_PATH) ? strrchr(ini, '\\') : NULL;
            if (slash)
            {
                strcpy_s(slash + 1, ini + sizeof(ini) - (slash + 1), "glidepath.ini");
                if (GetFileAttributesA(ini) == INVALID_FILE_ATTRIBUTES)
                {
                    FILE* f = NULL;
                    if (fopen_s(&f, ini, "wb") == 0 && f) { fputs(DEFAULT_INI, f); fclose(f); g_files.iniCreated = true; }
                }
                // GLIDEPATH 0.6.2: after crashes in a row, safe mode (safemode.cpp) decides what this launch reads
                char dir[MAX_PATH], eff[MAX_PATH];
                strcpy_s(dir, sizeof(dir), ini);
                dir[slash + 1 - ini] = 0;
                int level = SafeModeStart(dir, ini, eff, sizeof(eff), g_safeSummary, sizeof(g_safeSummary));
                if (level >= 2)
                {
                    // out of the game's way: Glidepath's Engine.ini lines come out, nothing is hooked,
                    // the winmm / version calls are only passed on (proxy.cpp)
                    if (_stricmp(eff, ini)) UeApplyEngineIni(eff, g_ueSummary, sizeof(g_ueSummary));
                    char log[MAX_PATH];
                    _snprintf_s(log, sizeof(log), _TRUNCATE, "%sglidepath.log", dir);
                    FILE* lf = NULL;
                    if (fopen_s(&lf, log, "wb") == 0 && lf)
                    {
                        fprintf(lf, "Glidepath %s%s\r\n%s\r\n%s\r\n", MOD_VERSION, BUILD_KIND, g_safeSummary, g_ueSummary);
                        fclose(lf);
                    }
                    return TRUE;
                }
                if (level == 1) strcpy_s(g_safeIni, sizeof(g_safeIni), eff);
                UeApplyEngineIni(eff, g_ueSummary, sizeof(g_ueSummary));
                EnvApply(eff, dir, g_envSummary, sizeof(g_envSummary));   // GLIDEPATH 0.6.8: [Environment]
            }
        }
        // vtable detours and resident threads: this module must never unload
        HMODULE pin = NULL;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                           (LPCSTR)&g_files.module, &pin);
        HANDLE t = CreateThread(NULL, 0, InitThread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
