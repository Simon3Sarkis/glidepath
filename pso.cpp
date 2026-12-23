// ============================================================================
//  pso.cpp - Glidepath's shader pipeline recorder and preloader
// ----------------------------------------------------------------------------
//  Unreal Engine 5 compiles a burst of graphics pipelines (PSOs) whenever new
//  materials load - a race start, a new track section, a cutscene: 400-650 at
//  once in STAR WARS Galactic Racer. Even with the driver's shader cache warm
//  each one costs a few ms, and the burst holds up the frame (logs:
//  2026-11-30, up to 580 ms cold, 388 ms warm).
//
//  RECORD: every pipeline the game creates through CreatePipelineState (the
//  call UE5 uses for nearly all of them) is written to glidepath_pipelines.bin
//  beside the DLL: its settings, its root signature, and each shader once.
//  PRELOAD: at the next launch, as soon as the game's D3D12 device exists,
//  every recorded pipeline is built on background threads at low priority -
//  the ones first seen after startup (scene changes) first.
//  HOLD: every pipeline built (preloaded or the game's own) is kept alive, and
//  when the game asks for one that already exists it gets that one back at
//  once instead of a new compile. SCSKiller does the same ("held") and this
//  game is fine with it.
//
//  The file holds the game's own compiled shaders, so it stays on the
//  player's PC: it is built by playing, never shipped.
//
//  File: "GPPSO001" + u64 size of the game's exe (a different exe starts a
//  new file), then records: u8 kind, u32 length, payload.
//    'S' shader:          16-byte digest, bytecode
//    'R' root signature:  u64 hash, serialized blob
//    'P' pipeline:        u32 seconds after the device appeared, key
//  A key is the pipeline's stream description with every pointer replaced by
//  what it points to: shaders by digest, the root signature by hash, input
//  layouts and view instancing written out. Two requests with the same key
//  are the same pipeline.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <d3d12.h>
#include <stdio.h>
#include <io.h>
#include <stddef.h>
#include <string.h>
#include <string>
#include <vector>
#include "uearchive.h"
#include "nvext.h"
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <deque>
#include <emmintrin.h>
#include <intrin.h>
#include <math.h>
#include <d3dcommon.h>
#pragma comment(lib, "dxguid.lib")   // WKPDID_D3DDebugObjectName(W), for the stand-ins

typedef HRESULT (STDMETHODCALLTYPE* PFN_CPS)(ID3D12Device*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CRS)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
typedef void (*PFN_Log)(const char*, ...);

static PFN_Log s_log = NULL;
#define PLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

// Private data on each root signature: the hash of the blob it was made from.
static const GUID GUID_GpRootSigHash = { 0x7c1f4e2a, 0x6b1d, 0x4c0e, { 0x9a, 0x51, 0x3f, 0x22, 0x8d, 0x41, 0x0b, 0x77 } };

static const char FILE_MAGIC[8] = { 'G', 'P', 'P', 'S', 'O', '0', '0', '1' };

// ----------------------------------------------------------------------------
// Settings ([Shaders] in glidepath.ini) and state
// ----------------------------------------------------------------------------
struct PsoCfg { int record = 1, preload = 1, hold = 1, threads = 0, maxHeld = 60000, after = 200; };
static PsoCfg s_cfg;

struct Blob { const BYTE* p; UINT32 n; };
static bool AheadShaderBytes(const std::string& digest, Blob& out);   // GLIDEPATH 0.5: code copied from the game's memory
static bool AheadRsBytes(UINT64 h, Blob& out);
static void AheadStatus();
static void AheadServed(const std::string& key);
static void AheadLearnCompute(const std::string& key, const BYTE* cs, size_t csLen, const std::string& dg);
struct ScoutHit;
static void AheadGuess(const ScoutHit& h, const std::string& dg);

static SRWLOCK s_lock = SRWLOCK_INIT;                        // everything below
static std::unordered_map<std::string, ID3D12PipelineState*> s_held;
static std::unordered_set<std::string> s_knownPso;           // keys in the file
static std::unordered_set<std::string> s_knownShader;        // digests in the file
static std::unordered_set<UINT64>      s_knownRs;            // root signature hashes in the file
static std::unordered_map<std::string, Blob> s_shaderBytes;  // for the preload (into s_fileBuf)
static std::unordered_map<UINT64, Blob>      s_rsBytes;      // for the preload (into s_fileBuf)
static std::unordered_map<UINT64, std::vector<BYTE>> s_liveRsBytes; // root signatures created in this session (for live AheadCompute)
static std::unordered_map<UINT64, ID3D12RootSignature*> s_rsMade;   // preload's root signatures
static std::vector<std::pair<UINT32, const std::string*>> s_work;   // (seconds, key) to preload
struct AsyncPso;
static std::unordered_map<std::string, AsyncPso*> s_aPending;   // under s_lock: stand-ins still compiling (0.7.7: declared here for the preload)
static std::vector<BYTE> s_fileBuf;
static bool s_fileFull = false;                              // nothing more is written this session (too big, or not readable now)
static long long s_fileMax = 2048ll << 20;                   // [Shaders] MaxRecordingMB: all of it is read into memory at the next start

static SRWLOCK      s_wlock = SRWLOCK_INIT;                  // the records waiting to be written
static std::string  s_pending;

static char      s_path[MAX_PATH];
static UINT64    s_exeSize;
static UINT64    s_otherExe;        // 0.4.1: the file was recorded by another exe; moved aside only once this one makes a device
static int       s_testIgnoreExe;   // [Shaders] TestIgnoreExe: testing only - preload another exe's file
static HANDLE    s_loaded;            // set when the file has been read
static LONGLONG  s_t0;                // when the device appeared (QPC)
static LONGLONG  s_freq;
static ID3D12Device* s_dev;
static PFN_CPS   s_oCPS;
static PFN_CRS   s_oCRS;

static volatile LONG s_asked, s_served, s_compiled, s_recorded, s_notRecordable, s_otherDevice;
static volatile LONG s_preTotal, s_preDone, s_preMade, s_preHad, s_preFailed;
static volatile LONG s_preRunning, s_preStarted, s_preStop, s_failRun;
static LONGLONG s_t0Pre;   // when the preload started (QPC)
// GLIDEPATH 0.4: stand-in pipelines ([Shaders] Async; see below)
static int  s_async = 0, s_asyncThreads = 4, s_asyncAutoThreads = 0, s_asyncMaxQueue = 256, s_asyncCompute = 0;
// GLIDEPATH 0.7.5: [Shaders] AsyncEffects - stand-ins for two more kinds of scene pass (see CopyStream)
static int  s_asyncEffects = 0;                 // 2 (0.7.8): decals with the depth test off, and effects into 2+ HDR targets, too
static volatile LONG s_aGbufNoInput = 0, s_aHdrEffect = 0, s_aPassSkipped = 0;
static PFN_CPS s_aOrig;   // the game's CreatePipelineState (unhooked)
static int s_asyncPlayThreads = 2;   // GLIDEPATH 0.6.8: stand-in compiles at once during play (0 = AsyncThreads)
static int s_asyncBackground = 0;   // GLIDEPATH 0.6.8: 1 = stand-ins for requests from background threads too
static volatile LONG s_aBackground;  // requests from background threads, made the normal way
// GLIDEPATH 0.7.7: background stand-ins. Stalker 2 (cold driver cache, run 9): 569 of 717 menu stutters had the render
// thread blocked while the game's own PSOPrecompilePool threads built its 43,000-pipeline list - the frame waits on that
// queue. With AsyncBackground = 1 those requests get a stand-in at once and Glidepath builds them in its own queue.
static int s_asyncBgThreads = 0;          // [Shaders] AsyncBackgroundThreads (0 = auto)
static int s_asyncBgMaxMB = 2048;         // [Shaders] AsyncBackgroundMaxMB: copied shader code waiting at most
static volatile LONG s_aBgMade, s_aBgWaitOnDraw, s_aBgFull, s_aQueuedBg;
static volatile LONG64 s_aBgBytes;
// GLIDEPATH 0.6.8: loading. A pipeline asked for while the game shows no frames (start-up, a loading
// screen: the last frame ended over 300 ms ago) or in the first seconds after a frame longer than a
// second (a load just ended) is made the normal way. The wait is part of the load, and nothing is
// skipped in a scene's first frames: a compute pass skipped there can be one that runs only once
// (Black Myth: Wukong, first launch, 2026-12-06: 33 stand-ins and 278 skipped dispatches around the
// save load, then 18 fps and a broken picture until the pause menu was opened).
static int s_asyncAfterLoadMs = 3000;   // [Shaders] AsyncAfterLoadMs; 0 = stand-ins while loading too
static volatile LONGLONG s_lastFrameEnd, s_loadEnd;   // QPC
static volatile LONG s_aLoading;        // requests while loading, made the normal way
void PsoFrame(LONGLONG end, double ms)
{
    if (ms >= 1000.0) InterlockedExchange64(&s_loadEnd, end);
    InterlockedExchange64(&s_lastFrameEnd, end);
}
static bool LoadingNow(double* sinceFrameMs, double* sinceLoadMs)
{
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    LONGLONG lf = s_lastFrameEnd, le = s_loadEnd;
    double f = lf ? (t.QuadPart - lf) * 1000.0 / s_freq : -1.0, l = le ? (t.QuadPart - le) * 1000.0 / s_freq : -1.0;
    if (sinceFrameMs) *sinceFrameMs = f;
    if (sinceLoadMs) *sinceLoadMs = l;
    if (s_asyncAfterLoadMs <= 0) return false;
    return !lf || f > 300.0 || (le && l < s_asyncAfterLoadMs);
}
static void ThreadLabel(char* out, size_t n)
{
    out[0] = 0;
    typedef HRESULT (WINAPI* PFN_GTD)(HANDLE, PWSTR*);
    static PFN_GTD gtd = (PFN_GTD)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "GetThreadDescription");
    PWSTR w = NULL;
    if (gtd && SUCCEEDED(gtd(GetCurrentThread(), &w)) && w)
    {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n, NULL, NULL);
        LocalFree(w);
    }
    if (!out[0]) _snprintf_s(out, n, _TRUNCATE, "thread %lu", GetCurrentThreadId());
}
// GLIDEPATH 0.7.8: Unreal Engine 4's task-graph workers ("TaskGraphThreadNP 3", "...HP 1") run below normal
// priority, but they build the pipelines the render thread is waiting for right now (UE 4's async pipeline
// creation): FF7 Rebirth's first-play hitches were 269 of these, made the normal way as if they were
// background precompiles, 30-140 ms each with the frame waiting (2026-12-12). They are frame work.
static bool FrameWorkerThread()
{
    static thread_local int v = -1;
    if (v < 0)
    {
        char name[64]; ThreadLabel(name, sizeof(name));
        v = !strncmp(name, "TaskGraphThreadNP", 17) || !strncmp(name, "TaskGraphThreadHP", 17) ? 1 : 0;
    }
    return v == 1;
}
static volatile LONG s_aMade, s_aShared, s_aReady, s_aFailed, s_aWaits, s_aNoRoom, s_aBusy, s_aQueued, s_aActive, s_aBoosted; static volatile LONG s_aPrivate;   // 0.4.1: private data calls passed to the real pipeline
static volatile LONG64 s_aDrawsSkipped, s_aLatTotalUs, s_aDispatchSkipped;
static volatile LONG s_aComputeMade;
// GLIDEPATH 0.4: the indirect guard ([Shaders] AsyncComputeGuard). A skipped compute pass may
// be the one that writes a later indirect draw's arguments; reading what is left in that
// buffer hung the GPU in Khazan (2026-11-30). While a compute stand-in compiles, and for
// a moment after it is ready (its first real run), every ExecuteIndirect is held back.
static int s_asyncGuard = 1;
static int s_asyncWithMod = 0;   // [Shaders] AsyncWithD3D12Mod (0.4.1)
static volatile LONG s_aComputePending;
static volatile LONG64 s_aGuardUntil;   // QPC
static volatile LONG64 s_aIndirectHeld;
static const int GUARD_AFTER_MS = 250;
static volatile LONG s_aLatMaxUs;


// The preload and build-ahead wait until the game has created its own command
// queues (PsoGameQueueReady) plus a brief settle: starting at D3D12CreateDevice
// (before the game finished adapter probing / queue creation / driver init)
// froze Galactic Racer and Lies of P (second launch) with E_OUTOFMEMORY.
static const LONG PRELOAD_AFTER_GAME_PSOS = 20;    // default for [Shaders] PreloadAfter (testing: lower)
static const DWORD PRELOAD_EXTRA_WAIT_MS  = 500;
static const LONG PRELOAD_MAX_FAILS_IN_A_ROW = 5;
static const LONG AHEAD_MAX_FAILS_IN_A_ROW   = 10;
static volatile LONG   s_gameReady = 0;            // 1 once the game creates its own queue (or asks for a PSO)
static volatile LONG64 s_gameReadyAt = 0;          // QPC when s_gameReady flipped to 1
static volatile LONG   s_aheadStop = 0;            // 1 if the driver fails build-ahead (OOM / device lost)
static volatile LONG   s_aheadFailRun = 0;
static volatile LONG   s_guessActive = 0;          // workers currently building speculative compute guesses
static volatile LONG   s_aheadCold = 0;            // 1 when build-ahead detects cold driver shader compiles (>=3 ms)
static volatile LONG   s_aheadActive = 0;          // build-ahead workers currently inside BuildFromKey
static volatile LONG   s_preCold = 0;              // 1 when preload detects cold driver shader compiles (>=3 ms)
static volatile LONG64 s_preTicks = 0;             // time spent building them, all threads together
static volatile LONG   s_preColdRun = 0;           // consecutive >=10 ms cold preload compiles (empty driver cache)
static volatile LONG   s_preColdWarned = 0;
static volatile LONG   s_preActive = 0;            // preload workers currently inside BuildFromKey
// GLIDEPATH 0.7.2: D3D12CreateDevice calls in progress. A preload compile and a device creation at the same time
// deadlocked inside the NVIDIA driver's shader cache (Metal Eden, 2026-12-09: the preload worker in D3DSCache ->
// nvwgf2umx compile waiting on a lock, the game's main thread making a probe device for another adapter waiting
// in D3DSCache), with a cold driver cache that makes each compile slow. The two never overlap now: workers don't
// start a build while a device is being made, and a device creation waits for builds already running.
static volatile LONG   s_devCreating = 0;
// 0.7.7: every background build counts (preload, build-ahead, stand-ins, ray tracing preload - rtpso.cpp), not only
// the preload's: any driver compile on another thread can meet a device creation in the driver's shader cache
static volatile LONG   s_bgBuilds = 0;
void PsoBgBuildBegin()
{
    InterlockedIncrement(&s_bgBuilds);
    for (int waited = 0; s_devCreating > 0 && waited < 60000; waited += 5)
    { InterlockedDecrement(&s_bgBuilds); Sleep(5); InterlockedIncrement(&s_bgBuilds); }
}
void PsoBgBuildEnd() { InterlockedDecrement(&s_bgBuilds); }
// 0.7.7: a game thread now waits for a pipeline a low-priority builder is compiling: the builder runs at the
// waiter's priority (at least normal) until its next job, when it sets its own back. Without this a busy CPU
// could keep the game thread waiting behind the builder's low priority.
void PsoRaiseBuilder(DWORD tid)
{
    if (!tid || tid == GetCurrentThreadId()) return;
    int want = GetThreadPriority(GetCurrentThread());
    if (want == THREAD_PRIORITY_ERROR_RETURN || want < THREAD_PRIORITY_NORMAL) want = THREAD_PRIORITY_NORMAL;
    if (want > THREAD_PRIORITY_HIGHEST) want = THREAD_PRIORITY_HIGHEST;
    HANDLE h = OpenThread(THREAD_SET_LIMITED_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    if (!h) return;
    int now = GetThreadPriority(h);
    if (now != THREAD_PRIORITY_ERROR_RETURN && now < want) SetThreadPriority(h, want);
    CloseHandle(h);
}
void PsoDeviceCreateBegin()
{
    InterlockedIncrement(&s_devCreating);
    for (int waited = 0; s_bgBuilds > 0 && waited < 20000; waited += 2) Sleep(2);
}
static volatile LONG64 s_lastDevCreate = 0;   // QPC of the last D3D12CreateDevice return
void PsoDeviceCreateEnd()
{
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    InterlockedExchange64(&s_lastDevCreate, q.QuadPart);
    InterlockedDecrement(&s_devCreating);
}
static volatile LONG   s_gameCompiling = 0;        // game threads currently inside synchronous driver PSO compile
static volatile LONG   s_gameCompilingFg = 0;      // 0.7.7: those of them at normal priority or above (a frame may wait on them)
static volatile LONG   s_gameBgCompiles = 0;       // 0.8.0: pipelines the game compiled on low-priority threads so far (its compile screen)
static int             s_aheadDuring = 0;          // 0.8.0: [Shaders] AheadDuringCompile
static int             s_msgGame = 0;              // 0.8.1: [Shaders] PreloadMessageGame
static int             s_aheadDuringThreads = 0;   //         build threads for it ([Shaders] AheadThreads; 0 = as before)
// 0.8.0: what the build-ahead stands back for. Before, any pipeline the game was compiling; with AheadDuringCompile
// only one on a thread a frame may wait for. Wukong's first launch compiles 56,000 pipelines on low-priority threads
// for 3 minutes: the build-ahead of its compute shaders stood still for all of it (3,000 of 10,457 done at 176 s),
// was still busy 30 s into play, and the game compiled the missing ones on its drawing thread (26-30 ms each).
static inline bool AheadGameBusy() { return s_aheadDuring ? s_gameCompilingFg > 0 : s_gameCompiling > 0; }
// how many guessed pipelines may build at once: 4, or every build thread while the game's compile screen is running
static inline LONG AheadGuessCap() { return s_aheadDuring && s_aheadDuringThreads > 4 && s_gameCompiling - s_gameCompilingFg >= 2 ? s_aheadDuringThreads : 4; }

// ----------------------------------------------------------------------------
// Hashing and byte helpers
// ----------------------------------------------------------------------------
static UINT64 Fnv(const void* p, size_t n, UINT64 h = 1469598103934665603ull)
{
    const BYTE* b = (const BYTE*)p;
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

static void Digest(const void* code, size_t n, char out[16])
{
    const BYTE* b = (const BYTE*)code;
    static const BYTE zero[16] = {};
    if (n >= 20 && memcmp(b, "DXBC", 4) == 0 && memcmp(b + 4, zero, 16) != 0) { memcpy(out, b + 4, 16); return; }
    UINT64 a = Fnv(b, n), c = Fnv(b, n, 0x84222325cbf29ce4ull ^ n);
    memcpy(out, &a, 8); memcpy(out + 8, &c, 8);
}

static void Put32(std::string& s, UINT32 v) { s.append((const char*)&v, 4); }
static void Put64(std::string& s, UINT64 v) { s.append((const char*)&v, 8); }

static void Record(char kind, const std::string& payload)
{
    std::string r;
    r.push_back(kind);
    Put32(r, (UINT32)payload.size());
    r += payload;
    AcquireSRWLockExclusive(&s_wlock);
    s_pending += r;
    ReleaseSRWLockExclusive(&s_wlock);
}

// ----------------------------------------------------------------------------
// Stream subobjects: each is laid out like d3dx12's
//   struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; Inner inner; }
// ----------------------------------------------------------------------------
template <class T> struct alignas(void*) Sub { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; T inner; };

enum Kind { K_RAW, K_ROOTSIG, K_SHADER, K_INPUT, K_SO, K_CACHED, K_VIEWINST };
struct SubInfo { size_t off, size, innerSize; Kind kind; };
#define SI(T, k) SubInfo{ offsetof(Sub<T>, inner), sizeof(Sub<T>), sizeof(T), k }

static bool Info(UINT type, SubInfo& si)
{
    switch (type)
    {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:        si = SI(ID3D12RootSignature*, K_ROOTSIG); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:                    si = SI(D3D12_SHADER_BYTECODE, K_SHADER); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:         si = SI(D3D12_STREAM_OUTPUT_DESC, K_SO); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:                 si = SI(D3D12_BLEND_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:           si = SI(UINT, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:            si = SI(D3D12_RASTERIZER_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:         si = SI(D3D12_DEPTH_STENCIL_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:          si = SI(D3D12_INPUT_LAYOUT_DESC, K_INPUT); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:    si = SI(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:    si = SI(D3D12_PRIMITIVE_TOPOLOGY_TYPE, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: si = SI(D3D12_RT_FORMAT_ARRAY, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:  si = SI(DXGI_FORMAT, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:           si = SI(DXGI_SAMPLE_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:             si = SI(UINT, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:            si = SI(D3D12_CACHED_PIPELINE_STATE, K_CACHED); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:                 si = SI(D3D12_PIPELINE_STATE_FLAGS, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:        si = SI(D3D12_DEPTH_STENCIL_DESC1, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:       si = SI(D3D12_VIEW_INSTANCING_DESC, K_VIEWINST); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:        si = SI(D3D12_DEPTH_STENCIL_DESC2, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1:           si = SI(D3D12_RASTERIZER_DESC1, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2:           si = SI(D3D12_RASTERIZER_DESC2, K_RAW); return true;
    }
    return false;
}

struct ShaderRef { std::string digest; const void* p; UINT32 n; };

// GLIDEPATH 0.7.7: the padding bytes inside a few descriptions are whatever the game's memory held: zeroed in the
// key, so the same pipeline always gets the same key (else held pipelines are missed and the file gains duplicates)
static void ZeroPad(std::string& pay, size_t from, size_t to) { for (size_t i = from; i < to && i < pay.size(); ++i) pay[i] = 0; }
static void NormalizeRaw(UINT type, std::string& pay)
{
    switch (type)
    {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
        for (int k = 0; k < 8; ++k)
        {
            size_t b = offsetof(D3D12_BLEND_DESC, RenderTarget) + k * sizeof(D3D12_RENDER_TARGET_BLEND_DESC);
            ZeroPad(pay, b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, RenderTargetWriteMask) + 1, b + sizeof(D3D12_RENDER_TARGET_BLEND_DESC));
        }
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
        ZeroPad(pay, offsetof(D3D12_DEPTH_STENCIL_DESC, StencilWriteMask) + 1, offsetof(D3D12_DEPTH_STENCIL_DESC, FrontFace));
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
        ZeroPad(pay, offsetof(D3D12_DEPTH_STENCIL_DESC1, StencilWriteMask) + 1, offsetof(D3D12_DEPTH_STENCIL_DESC1, FrontFace));
        ZeroPad(pay, offsetof(D3D12_DEPTH_STENCIL_DESC1, DepthBoundsTestEnable) + sizeof(BOOL), sizeof(D3D12_DEPTH_STENCIL_DESC1));
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:
        for (size_t f : { offsetof(D3D12_DEPTH_STENCIL_DESC2, FrontFace), offsetof(D3D12_DEPTH_STENCIL_DESC2, BackFace) })
            ZeroPad(pay, f + offsetof(D3D12_DEPTH_STENCILOP_DESC1, StencilWriteMask) + 1, f + sizeof(D3D12_DEPTH_STENCILOP_DESC1));
        break;
    }
}

// The key of a stream description; false if it can't be recorded (it is then
// left entirely to the driver, as without Glidepath).
static bool MakeKey(const D3D12_PIPELINE_STATE_STREAM_DESC* d, std::string& key, std::vector<ShaderRef>* shaders)
{
    if (!d || !d->pPipelineStateSubobjectStream || !d->SizeInBytes) return false;
    const BYTE* p = (const BYTE*)d->pPipelineStateSubobjectStream;
    const BYTE* end = p + d->SizeInBytes;
    key.clear();
    while (p < end)
    {
        if (end - p < (ptrdiff_t)sizeof(UINT)) return false;
        UINT type = *(const UINT*)p;
        SubInfo si;
        if (!Info(type, si) || (size_t)(end - p) < si.off + si.innerSize) return false;
        const BYTE* in = p + si.off;
        p += si.size;
        std::string pay;
        switch (si.kind)
        {
        case K_RAW: pay.assign((const char*)in, si.innerSize); NormalizeRaw(type, pay); break;
        case K_ROOTSIG:
        {
            ID3D12RootSignature* rs = *(ID3D12RootSignature* const*)in;
            UINT64 h = 0;
            if (rs)
            {
                UINT sz = sizeof(h);
                if (FAILED(rs->GetPrivateData(GUID_GpRootSigHash, &sz, &h)) || sz != sizeof(h)) return false;
            }
            Put64(pay, h);
            break;
        }
        case K_SHADER:
        {
            const D3D12_SHADER_BYTECODE* sb = (const D3D12_SHADER_BYTECODE*)in;
            char dg[16] = {};
            UINT32 n = (sb->pShaderBytecode && sb->BytecodeLength) ? (UINT32)sb->BytecodeLength : 0;
            if (n)
            {
                Digest(sb->pShaderBytecode, n, dg);
                if (shaders) shaders->push_back({ std::string(dg, 16), sb->pShaderBytecode, n });
            }
            pay.append(dg, 16);
            Put32(pay, n);
            break;
        }
        case K_INPUT:
        {
            const D3D12_INPUT_LAYOUT_DESC* il = (const D3D12_INPUT_LAYOUT_DESC*)in;
            UINT n = il->pInputElementDescs ? il->NumElements : 0;
            Put32(pay, n);
            for (UINT i = 0; i < n; ++i)
            {
                const D3D12_INPUT_ELEMENT_DESC& e = il->pInputElementDescs[i];
                size_t ln = e.SemanticName ? strlen(e.SemanticName) : 0;
                Put32(pay, (UINT32)ln);
                pay.append(e.SemanticName ? e.SemanticName : "", ln);
                Put32(pay, e.SemanticIndex); Put32(pay, e.Format); Put32(pay, e.InputSlot);
                Put32(pay, e.AlignedByteOffset); Put32(pay, e.InputSlotClass); Put32(pay, e.InstanceDataStepRate);
            }
            break;
        }
        case K_SO:
        {
            const D3D12_STREAM_OUTPUT_DESC* so = (const D3D12_STREAM_OUTPUT_DESC*)in;
            if (so->NumEntries || so->NumStrides) return false;   // UE doesn't use stream output
            Put32(pay, so->RasterizedStream);
            break;
        }
        case K_CACHED: continue;   // a driver blob from this machine: not part of the pipeline
        case K_VIEWINST:
        {
            const D3D12_VIEW_INSTANCING_DESC* vi = (const D3D12_VIEW_INSTANCING_DESC*)in;
            UINT n = vi->pViewInstanceLocations ? vi->ViewInstanceCount : 0;
            Put32(pay, vi->ViewInstanceCount); Put32(pay, vi->Flags); Put32(pay, n);
            if (n) pay.append((const char*)vi->pViewInstanceLocations, n * sizeof(D3D12_VIEW_INSTANCE_LOCATION));
            break;
        }
        }
        Put32(key, type);
        Put32(key, (UINT32)pay.size());
        key += pay;
    }
    return !key.empty();
}

// ----------------------------------------------------------------------------
// Rebuilding a stream description from a key (the preload)
// ----------------------------------------------------------------------------
static ID3D12RootSignature* RootSigFor(UINT64 h)
{
    std::vector<BYTE> rsCopy;
    AcquireSRWLockShared(&s_lock);
    auto it = s_rsMade.find(h);
    ID3D12RootSignature* rs = it != s_rsMade.end() ? it->second : NULL;
    if (!rs)
    {
        auto bt = s_rsBytes.find(h);
        if (bt != s_rsBytes.end() && bt->second.p && bt->second.n)
            rsCopy.assign(bt->second.p, bt->second.p + bt->second.n);
        else
        {
            auto lt = s_liveRsBytes.find(h);
            if (lt != s_liveRsBytes.end() && !lt->second.empty())
                rsCopy = lt->second;
        }
    }
    ReleaseSRWLockShared(&s_lock);
    if (rs) return rs;
    Blob b = rsCopy.empty() ? Blob{ NULL, 0 } : Blob{ rsCopy.data(), (UINT32)rsCopy.size() };
    if (!b.p) AheadRsBytes(h, b);
    if (!b.p) return NULL;
    // our own call goes through the hooked CreateRootSignature too, so the
    // object gets its hash; the runtime returns the game's object for a
    // blob it has already seen
    ID3D12RootSignature* made = NULL;
    if (FAILED(s_dev->CreateRootSignature(0, b.p, b.n, IID_PPV_ARGS(&made))) || !made) return NULL;
    AcquireSRWLockExclusive(&s_lock);
    auto ins = s_rsMade.emplace(h, made);
    ReleaseSRWLockExclusive(&s_lock);
    if (!ins.second) { made->Release(); return ins.first->second; }
    return made;
}

// GLIDEPATH 0.7.8: [Diagnostics] CacheKeyLog salt test (keyprobe.cpp) - the rebuild uses this root signature
// instead of the recorded one, falls back to the game's own shader bytes, and hands back the stream it built
static thread_local ID3D12RootSignature* t_rsOverride = NULL;
static thread_local std::string* t_capture = NULL;
static thread_local const std::vector<ShaderRef>* t_gameShaders = NULL;
static thread_local int t_fromGame = 0;
static thread_local bool t_wentToDriver = false;
static thread_local const char* t_aheadNote = "";   // 0.8.1: why the compute build-ahead didn't have it (PIPELINE line)
// GLIDEPATH 0.8.1: the pipeline's layout is neither in the file nor made by the game yet. Skipped like E_INVALIDARG: not the driver's
// doing, and ten in a row would end all building ahead. Recipes made with 0.8.1 have no such pipelines (XeSS hands whole shaders
// over as layouts, and those are left out).
static const HRESULT NO_LAYOUT = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
static HRESULT BuildFromKey(const std::string& key, ID3D12PipelineState** out, const char** why)
{
    // pass 1: the stream's size
    size_t total = 0;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4];
        SubInfo si;
        if (!Info(type, si)) { *why = "unknown subobject"; return E_INVALIDARG; }
        // a damaged record (a write cut short, then later appends) must fail this one build, not read past its end
        if (len > key.size() - q - 8) { *why = "damaged record"; return E_INVALIDARG; }
        size_t need = si.kind == K_ROOTSIG ? 8 : si.kind == K_SHADER ? 20 : si.kind == K_INPUT || si.kind == K_SO ? 4 : si.kind == K_VIEWINST ? 12 : 0;
        if (len < need) { *why = "damaged record"; return E_INVALIDARG; }
        if (si.kind == K_INPUT)
        {
            const char* r = &key[q + 8]; const char* e = r + len;
            UINT32 n = *(const UINT32*)r; r += 4;
            if (n > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT) { *why = "damaged record"; return E_INVALIDARG; }
            for (UINT32 i = 0; i < n; ++i)
            {
                if (e - r < 4) { *why = "damaged record"; return E_INVALIDARG; }
                UINT32 ln = *(const UINT32*)r; r += 4;
                if ((size_t)(e - r) < (size_t)ln + 24) { *why = "damaged record"; return E_INVALIDARG; }
                r += ln + 24;
            }
        }
        if (si.kind == K_VIEWINST)
        {
            UINT32 nv = *(const UINT32*)&key[q + 16];
            if (nv > D3D12_MAX_VIEW_INSTANCE_COUNT || len < 12 + nv * sizeof(D3D12_VIEW_INSTANCE_LOCATION)) { *why = "damaged record"; return E_INVALIDARG; }
        }
        total += si.size;
        q += 8 + len;
    }
    std::vector<UINT64> stream((total + 7) / 8 + 1);
    BYTE* w = (BYTE*)stream.data();
    std::vector<std::vector<D3D12_INPUT_ELEMENT_DESC>> layouts;
    std::vector<std::string> names;
    std::vector<std::vector<D3D12_VIEW_INSTANCE_LOCATION>> views;
    std::vector<std::vector<BYTE>> shaderCopies;   // owns copies taken from s_fileBuf so PreloadWorker can free s_fileBuf safely
    names.reserve(64);
    shaderCopies.reserve(8);
    size_t off = 0;
    NvExt nv;   // 0.8.0: NVIDIA's shader extensions (nvext.cpp)
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4];
        const char* pay = &key[q + 8];
        q += 8 + len;
        SubInfo si; Info(type, si);
        BYTE* sub = w + off;
        *(UINT*)sub = type;
        BYTE* in = sub + si.off;
        off += si.size;
        switch (si.kind)
        {
        case K_RAW: memcpy(in, pay, std::min<size_t>(len, si.innerSize)); break;
        case K_ROOTSIG:
        {
            UINT64 h = *(const UINT64*)pay;
            ID3D12RootSignature* rs = t_rsOverride ? t_rsOverride : h ? RootSigFor(h) : NULL;
            if (h && !rs) { *why = "root signature"; return NO_LAYOUT; }
            *(ID3D12RootSignature**)in = rs;
            break;
        }
        case K_SHADER:
        {
            UINT32 n = *(const UINT32*)(pay + 16);
            D3D12_SHADER_BYTECODE sb = {};
            if (n)
            {
                std::string dg(pay, 16);
                Blob b = { NULL, 0 };
                // Prefer AheadShaderBytes (immutable lifetime) if present, otherwise copy from
                // s_fileBuf under s_lock so freeing s_fileBuf after preload can never UAF here.
                if (!AheadShaderBytes(dg, b))
                {
                    AcquireSRWLockShared(&s_lock);
                    auto it = s_shaderBytes.find(dg);
                    if (it != s_shaderBytes.end() && it->second.p && it->second.n == n)
                    {
                        shaderCopies.emplace_back(it->second.p, it->second.p + n);
                        b = { shaderCopies.back().data(), n };
                    }
                    ReleaseSRWLockShared(&s_lock);
                }
                if ((!b.p || b.n != n) && t_gameShaders)
                    for (auto& g : *t_gameShaders) if (g.digest == dg && g.n == n) { b = { (const BYTE*)g.p, n }; ++t_fromGame; break; }
                if (!b.p || b.n != n) { *why = "shader"; return E_FAIL; }
                sb.pShaderBytecode = b.p; sb.BytecodeLength = b.n;
                NvExtAdd(nv, b.p, b.n);
            }
            memcpy(in, &sb, sizeof(sb));
            break;
        }
        case K_INPUT:
        {
            const char* r = pay;
            UINT32 n = *(const UINT32*)r; r += 4;
            layouts.emplace_back(n);
            auto& els = layouts.back();
            for (UINT32 i = 0; i < n; ++i)
            {
                UINT32 ln = *(const UINT32*)r; r += 4;
                names.emplace_back(r, ln); r += ln;
                const UINT32* f = (const UINT32*)r; r += 24;
                els[i] = { NULL, f[0], (DXGI_FORMAT)f[1], f[2], f[3], (D3D12_INPUT_CLASSIFICATION)f[4], f[5] };
            }
            // names may have moved while growing: point at them once all are in
            size_t first = names.size() - n;
            for (UINT32 i = 0; i < n; ++i) els[i].SemanticName = names[first + i].c_str();
            D3D12_INPUT_LAYOUT_DESC il = { n ? els.data() : NULL, n };
            memcpy(in, &il, sizeof(il));
            break;
        }
        case K_SO:
        {
            D3D12_STREAM_OUTPUT_DESC so = {};
            so.RasterizedStream = *(const UINT32*)pay;
            memcpy(in, &so, sizeof(so));
            break;
        }
        case K_CACHED: break;
        case K_VIEWINST:
        {
            const UINT32* f = (const UINT32*)pay;
            views.emplace_back(f[2]);
            if (f[2]) memcpy(views.back().data(), pay + 12, f[2] * sizeof(D3D12_VIEW_INSTANCE_LOCATION));
            D3D12_VIEW_INSTANCING_DESC vi = { f[0], f[2] ? views.back().data() : NULL, (D3D12_VIEW_INSTANCING_FLAGS)f[1] };
            memcpy(in, &vi, sizeof(vi));
            break;
        }
        }
    }
    D3D12_PIPELINE_STATE_STREAM_DESC sd = { total, w };
    *why = "driver";
    if (t_capture) t_capture->assign((const char*)w, total);
    NvExtScope ext(s_dev, nv);
    if (!ext.ok) { *why = "NVIDIA shader extensions - left to the game"; return E_INVALIDARG; }
    PsoBgBuildBegin();
    HRESULT hr = s_oCPS(s_dev, &sd, IID_PPV_ARGS(out));
    PsoBgBuildEnd();
    return hr;
}

// ----------------------------------------------------------------------------
// Holding
// ----------------------------------------------------------------------------
// Keeps `pso` (with a reference of our own) under `key`; returns the one kept.
static void Hold(const std::string& key, ID3D12PipelineState* pso, bool addRef)
{
    if (!s_cfg.hold) { if (!addRef) pso->Release(); return; }
    AcquireSRWLockExclusive(&s_lock);
    bool room = (int)s_held.size() < s_cfg.maxHeld;
    bool added = room && s_held.emplace(key, pso).second;
    ReleaseSRWLockExclusive(&s_lock);
    if (added) { if (addRef) pso->AddRef(); }
    else if (!addRef) pso->Release();
}

// ----------------------------------------------------------------------------
// The file
// ----------------------------------------------------------------------------
static int s_neededFirst = 0;   // 0.7.8: [Shaders] PreloadNeededFirst (further down)
static void LoadFile()
{
    FILE* f = NULL;
    if (fopen_s(&f, s_path, "rb") || !f) { PLOG("SHADERS: no %s yet - this session records", strrchr(s_path, '\\') + 1); return; }
    _fseeki64(f, 0, SEEK_END);
    long long size = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    if (size < 16) { fclose(f); PLOG("SHADERS: %s is unreadable (%lld bytes) - starting a new one", s_path, size); DeleteFileA(s_path); return; }
    bool room = size <= (4ll << 30);
    if (room) try { s_fileBuf.resize((size_t)size); } catch (const std::exception&) { room = false; }
    if (!room)
    {
        // not a reason to throw the recording away, and nothing may be added to it unread (it would all go in twice)
        fclose(f); s_fileFull = true;
        PLOG("SHADERS: %s (%.0f MB) doesn't fit in memory now - no shaders built from it and none recorded this session", s_path, size / 1048576.0);
        return;
    }
    size_t got = fread(s_fileBuf.data(), 1, (size_t)size, f);
    fclose(f);
    const BYTE* b = s_fileBuf.data();
    if (got != (size_t)size || memcmp(b, FILE_MAGIC, 8) != 0)
    {
        PLOG("SHADERS: %s isn't a Glidepath pipeline file - starting a new one", s_path);
        s_fileBuf.clear(); DeleteFileA(s_path); return;
    }
    UINT64 exe = *(const UINT64*)(b + 8);
    if (exe != s_exeSize && !s_testIgnoreExe)
    {
        // GLIDEPATH 0.4.1: not moved aside yet. Other programs in the game's folder load
        // this DLL too - RE4's CrashReport.exe, started when the game crashes - and moving
        // the file from there, while the game was still writing to it, left the game a new
        // file of pipelines without their shaders (every one failed to preload next time).
        // It is moved in PsoDeviceReady, once this exe has shown it is the game.
        s_otherExe = exe;
        s_fileBuf.clear(); return;
    }
    size_t q = 16, good = 16;
    int nS = 0, nR = 0, nP = 0;
    static std::vector<std::string> keys;   // owned here; s_work points into it
    keys.reserve(65536);
    std::vector<std::pair<UINT32, size_t>> work;
    while (q + 5 <= (size_t)size)
    {
        char kind = (char)b[q];
        UINT32 len = *(const UINT32*)(b + q + 1);
        if (q + 5 + len > (size_t)size) break;
        const BYTE* pay = b + q + 5;
        if (kind == 'S' && len >= 16)
        {
            std::string dg((const char*)pay, 16);
            if (s_knownShader.insert(dg).second) s_shaderBytes[dg] = { pay + 16, len - 16 };
            ++nS;
        }
        else if (kind == 'R' && len >= 8)
        {
            UINT64 h = *(const UINT64*)pay;
            if (s_knownRs.insert(h).second) s_rsBytes[h] = { pay + 8, len - 8 };
            ++nR;
        }
        else if (kind == 'P' && len >= 4)
        {
            std::string key((const char*)pay + 4, len - 4);
            if (s_knownPso.insert(key).second) { keys.push_back(std::move(key)); work.push_back({ *(const UINT32*)pay, keys.size() - 1 }); }
            ++nP;
        }
        else break;
        q += 5 + len;
        good = q;
    }
    if (good < (size_t)size)
    {
        // the end of a record cut off (the game closed mid-write): drop it
        HANDLE h = CreateFileA(s_path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE)
        {
            LARGE_INTEGER li; li.QuadPart = (LONGLONG)good;
            SetFilePointerEx(h, li, NULL, FILE_BEGIN); SetEndOfFile(h); CloseHandle(h);
        }
        PLOG("SHADERS: %llu bytes at the end of the file were cut off and dropped", (unsigned long long)(size - good));
    }
    // scene changes first (seen after the first minute), then the rest; within each, in the order seen
    if (!s_neededFirst) std::stable_sort(work.begin(), work.end(), [](const std::pair<UINT32, size_t>& a, const std::pair<UINT32, size_t>& c) {
        return (a.first >= 60) > (c.first >= 60);
    });
    for (auto& wk : work) s_work.push_back({ wk.first, &keys[wk.second] });
    PLOG("SHADERS: %s - %d pipelines, %zu shaders (%.0f MB), %zu root signatures",
         strrchr(s_path, '\\') + 1, (int)s_work.size(), s_shaderBytes.size(), size / 1048576.0, s_rsBytes.size());
}

static void Flush()
{
    std::string out;
    AcquireSRWLockExclusive(&s_wlock);
    out.swap(s_pending);
    ReleaseSRWLockExclusive(&s_wlock);
    if (out.empty() || s_fileFull) return;
    bool fresh = GetFileAttributesA(s_path) == INVALID_FILE_ATTRIBUTES;
    FILE* f = NULL;
    if (fopen_s(&f, s_path, "ab") || !f) { PLOG("SHADERS: can't write %s", s_path); return; }
    if (fresh) { fwrite(FILE_MAGIC, 1, 8, f); fwrite(&s_exeSize, 8, 1, f); }
    // a short write (disk full) would leave a part record that the next appends then follow: cut it back off
    _fseeki64(f, 0, SEEK_END);
    long long before = _ftelli64(f);
    if (before + (long long)out.size() > s_fileMax)
    {
        fclose(f); s_fileFull = true;
        PLOG("SHADERS: %s is full (%.0f MB, [Shaders] MaxRecordingMB = %lld) - what is in it is still used, new shaders aren't added", s_path, before / 1048576.0, s_fileMax >> 20);
        return;
    }
    size_t wrote = fwrite(out.data(), 1, out.size(), f);
    bool ok = wrote == out.size() && fflush(f) == 0;
    if (!ok && before >= 0) { fflush(f); _chsize_s(_fileno(f), before); PLOG("SHADERS: writing %s failed (disk full?) - this part wasn't kept", s_path); }
    fclose(f);
}

static double Secs(LONGLONG t) { return t / (double)s_freq; }

// GLIDEPATH 0.7.8: [Shaders] PreloadNeededFirst. With every cache empty the whole recording takes most of a minute,
// and RE4's first minute of play stuttered on pipelines that were in it, near the end (2026-12-13). The ones a frame
// can wait for (asked by a thread of normal priority, not a background precompile) are noted with the time they were
// first asked for, and the next launch builds them first. glidepath_needed.bin: magic, then { key hash, ms } pairs.
static char s_neededPath[MAX_PATH] = "";
static const char NEEDED_MAGIC[9] = "GPNEED01";
struct Needed { UINT64 h; UINT32 ms, zero; };
static SRWLOCK s_needLock = SRWLOCK_INIT;
static std::unordered_map<UINT64, UINT32> s_needed;   // key hash -> ms after the device was made
static std::vector<Needed> s_needNew;                 // not in the file yet
static UINT64 NeedHash(const std::string& key) { return Fnv(key.data(), key.size()); }

static void NeedLoad()
{
    FILE* f = NULL;
    if (fopen_s(&f, s_neededPath, "r+b") || !f) return;
    char m[8] = {}; Needed e;
    // the game closed mid-write: cut the part record off, or everything appended after it would be read askew
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    if (size >= 8 && (size - 8) % sizeof(Needed)) _chsize_s(_fileno(f), size - (size - 8) % (long)sizeof(Needed));
    fseek(f, 0, SEEK_SET);
    if (fread(m, 1, 8, f) == 8 && !memcmp(m, NEEDED_MAGIC, 8))
        while (fread(&e, sizeof(e), 1, f) == 1 && s_needed.size() < 200000)
        {
            auto in = s_needed.emplace(e.h, e.ms);
            if (!in.second && e.ms < in.first->second) in.first->second = e.ms;
        }
    fclose(f);
}

static void NeedNote(const std::string& key)
{
    if (!s_t0) return;
    UINT64 h = NeedHash(key);
    AcquireSRWLockShared(&s_needLock);
    bool known = s_needed.count(h) != 0;
    ReleaseSRWLockShared(&s_needLock);
    if (known) return;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    Needed e = { h, (UINT32)(Secs(now.QuadPart - s_t0) * 1000.0), 0 };
    AcquireSRWLockExclusive(&s_needLock);
    if (s_needed.size() < 200000 && s_needed.emplace(h, e.ms).second) s_needNew.push_back(e);
    ReleaseSRWLockExclusive(&s_needLock);
}

static void NeedFlush()
{
    std::vector<Needed> out;
    AcquireSRWLockExclusive(&s_needLock);
    out.swap(s_needNew);
    ReleaseSRWLockExclusive(&s_needLock);
    if (out.empty()) return;
    bool fresh = GetFileAttributesA(s_neededPath) == INVALID_FILE_ATTRIBUTES;
    FILE* f = NULL;
    if (fopen_s(&f, s_neededPath, "ab") || !f) return;
    if (fresh) fwrite(NEEDED_MAGIC, 1, 8, f);
    fwrite(out.data(), sizeof(Needed), out.size(), f);
    fclose(f);
}

// The size of a pipeline's compute shader (0: a graphics one). The huge ones take the driver 0.4-0.6 s each with an empty
// cache, and frames hardly ever wait for them: RE4, cold (2026-12-13): 380 of the first 1,850 recorded pipelines are
// compute shaders over 60 KB; frames waited for 2 of those, and for hundreds of the others - the game's drawing thread
// built 58 ms of shaders in one frame 39 s into the session while the preload was still busy with the huge ones.
static const UINT32 BIG_COMPUTE = 60 * 1024;
static UINT32 ComputeSize(const std::string& key)
{
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4];
        if (len > key.size() - q - 8) break;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS && len >= 20) return *(const UINT32*)&key[q + 8 + 16];
        q += 8 + len;
    }
    return 0;
}

static DWORD WINAPI WriterThread(LPVOID)
{
    LONGLONG lastStat = 0;
    for (;;)
    {
        Sleep(2000);
        Flush();
        if (s_neededFirst) NeedFlush();
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        if (s_t0 && Secs(now.QuadPart - lastStat) >= 30)
        {
            lastStat = now.QuadPart;
            AcquireSRWLockShared(&s_lock);
            size_t held = s_held.size();
            ReleaseSRWLockShared(&s_lock);
            char pre[128] = "";
            if (s_preStarted)
                _snprintf_s(pre, sizeof(pre), _TRUNCATE, " | preload %ld of %ld (%ld built, %ld failed)%s",
                            s_preDone, s_preTotal, s_preMade, s_preFailed, s_preStop ? " STOPPED" : s_preRunning ? "" : " done");
            PLOG("SHADERS: game asked %ld | served at once %ld | compiled by the driver %ld (new to the file %ld, not recordable %ld) | held %zu%s",
                 s_asked, s_served, s_compiled, s_recorded, s_notRecordable, held, pre);
            if (s_otherDevice) PLOG("SHADERS: %ld kept pipelines not handed out - they belong to another graphics device (the game made a new one)", s_otherDevice);
            AheadStatus();
            if (s_async)
                PLOG("SHADERS: stand-ins %ld (+%ld asked again while compiling, %ld boosted) | ready %ld, failed %ld | ready after avg %.0f ms, longest %.0f ms | draws skipped %lld | compute %ld, dispatches skipped %lld, indirect held %lld | waited %ld (private data %ld) | no room %ld | made normally (busy) %ld, (background thread) %ld, (loading) %ld",
                     s_aMade, s_aShared, s_aBoosted, s_aReady, s_aFailed, s_aReady + s_aFailed ? s_aLatTotalUs / 1000.0 / (s_aReady + s_aFailed) : 0.0,
                     s_aLatMaxUs / 1000.0, s_aDrawsSkipped, s_aComputeMade, s_aDispatchSkipped, s_aIndirectHeld, s_aWaits, s_aPrivate, s_aNoRoom, s_aBusy, s_aBackground, s_aLoading);
            if (s_async && s_asyncBackground)   // 0.7.7
                PLOG("SHADERS: background stand-ins %ld (%ld of them wait when drawn instead of skipping) | waiting now %ld (%.0f MB) | made the normal way because %d MB were waiting: %ld",
                     s_aBgMade, s_aBgWaitOnDraw, s_aQueuedBg, s_aBgBytes / 1048576.0, s_asyncBgMaxMB, s_aBgFull);
            if (s_async && s_asyncEffects)   // 0.7.5
                PLOG("SHADERS: AsyncEffects stand-ins - G-buffer geometry with no vertex layout %ld, blended HDR effects %ld | passes turned down for their kind %ld",
                     s_aGbufNoInput, s_aHdrEffect, s_aPassSkipped);
        }
    }
}

// ----------------------------------------------------------------------------
// The preload
// ----------------------------------------------------------------------------
static volatile LONG s_next;

int  GpPreloadSpareCores();   // glidepath.cpp: [Shaders] PreloadSpareCores - processors the game doesn't use, 0 = none
bool GpRunOnSpareCores(int n);
static bool s_preSpare = false;
static int  s_preSparePause = 0;   // testing: [Shaders] TestSparePause = 1 pauses the preload for the game's compiles all the same

static DWORD WINAPI PreloadWorker(LPVOID param)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    if (s_preSpare && !GpRunOnSpareCores((int)(INT_PTR)param))
    {
        static volatile LONG said;
        if (!InterlockedExchange(&said, 1)) PLOG("SHADERS: a preload thread couldn't move to the cores the game doesn't use (error %lu)", GetLastError());
    }
    SetThreadDescription(GetCurrentThread(), L"Glidepath pipeline preload");
    for (;;)
    {
        if (s_preStop) break;
        // Never fight the game's own synchronous shader compiles for the driver compiler lock.
        // 0.7.7: only the game's frame-side compiles (normal priority) pause the preload - not its background
        // precompiling - and a cold driver cache doesn't shrink it to one thread (it runs at the lowest priority):
        // Stalker 2 run 9 built 412 pipelines in its first 3 minutes that way, and play stuttered on the rest
        // when loaded in early (run 8). Run 10 (this way): play after a cold launch was smooth.
        const bool own = true;
        volatile LONG& gameBusy = s_gameCompilingFg;
        // 0.7.8: not on cores of its own (PreloadSpareCores): nothing of the game's waits for those
        const bool pause = !s_preSpare || s_preSparePause;
        while (pause && gameBusy > 0 && !s_preStop) Sleep(5);
        // When the driver shader cache is cold (e.g. after a driver update or cache clear):
        // cap to 1 thread on sustained cold compiles (>=10 ms each) so the game stays playable,
        // or 2 threads during mild cold compiles once gameplay is underway.
        bool deepCold = !own && s_preColdRun >= 10;
        if (deepCold && s_asked >= 10 && !InterlockedExchange(&s_preColdWarned, 1))
            PLOG("SHADERS: graphics driver cache is cold - throttling preload to 1 thread (run 'Prepare shaders now' in Glidepath Manager for instant startups)");
        while (!s_preStop && ((pause && gameBusy > 0) ||
               (deepCold && s_asked >= 10 && s_preActive >= 1) ||
               (!own && s_preCold && s_asked >= 50 && s_preActive >= 2)))
            Sleep(5);
        if (s_preStop) break;
        LONG i = InterlockedIncrement(&s_next) - 1;
        if (i >= (LONG)s_work.size()) break;
        const std::string& key = *s_work[i].second;
        AcquireSRWLockShared(&s_lock);
        bool have = s_held.count(key) != 0 || s_aPending.count(key) != 0;   // 0.7.7: or a stand-in already building it
        ReleaseSRWLockShared(&s_lock);
        if (have) { InterlockedIncrement(&s_preHad); InterlockedIncrement(&s_preDone); continue; }
        ID3D12PipelineState* pso = NULL;
        const char* why = "";
        InterlockedIncrement(&s_preActive);
        while (s_devCreating > 0 && !s_preStop) { InterlockedDecrement(&s_preActive); Sleep(5); InterlockedIncrement(&s_preActive); }
        LARGE_INTEGER bt0, bt1; QueryPerformanceCounter(&bt0);
        HRESULT hr = BuildFromKey(key, &pso, &why);
        QueryPerformanceCounter(&bt1);
        InterlockedDecrement(&s_preActive);
        double bms = (bt1.QuadPart - bt0.QuadPart) * 1000.0 / s_freq;
        InterlockedAdd64(&s_preTicks, bt1.QuadPart - bt0.QuadPart);
        if (bms >= 3.0) InterlockedExchange(&s_preCold, 1);
        else if (bms < 1.0) InterlockedExchange(&s_preCold, 0);
        if (bms >= 10.0) InterlockedIncrement(&s_preColdRun);
        else if (bms < 2.0) InterlockedExchange(&s_preColdRun, 0);
        if (!own && s_preColdRun >= 10 && s_asked >= 10 && !s_preStop) Sleep(15);
        if (SUCCEEDED(hr) && pso) { Hold(key, pso, false); InterlockedIncrement(&s_preMade); InterlockedExchange(&s_failRun, 0); }
        else
        {
            if (InterlockedIncrement(&s_preFailed) <= 3)
                PLOG("SHADERS: a recorded pipeline couldn't be built (%s, 0x%08lX)", why, (unsigned long)hr);
            // E_INVALIDARG (0x80070057) is a per-pipeline validation error (e.g. stream subobject
            // the driver refuses on rebuild) - skip it without aborting thousands of valid pipelines.
            // Fatal device / OOM errors or repeated non-INVALIDARG errors stop preload.
            if (hr != E_INVALIDARG && hr != NO_LAYOUT)
            {
                LONG run = InterlockedIncrement(&s_failRun);
                if (hr == E_OUTOFMEMORY || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                    hr == DXGI_ERROR_DEVICE_HUNG || run >= PRELOAD_MAX_FAILS_IN_A_ROW)
                {
                    if (InterlockedExchange(&s_preStop, 1) == 0)
                        PLOG("SHADERS: preload STOPPED after %ld built (driver: 0x%08lX, %ld failures in a row) - the game carries on as without it",
                             s_preMade, (unsigned long)hr, run);
                }
            }
        }
        InterlockedIncrement(&s_preDone);
        if (!own && s_preCold && s_asked >= 50) Sleep(1);
    }
    if (InterlockedDecrement(&s_preRunning) == 0)
    {
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        PROCESS_MEMORY_COUNTERS_EX pm = { sizeof(pm) };
        K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm));
        double preSecs = Secs(now.QuadPart - s_t0Pre);
        PLOG("SHADERS: preload %s %.1f s after it started - %ld built, %ld the game had already made, %ld failed%s | game memory %.0f MB",
             s_preStop ? "STOPPED" : "done", preSecs, s_preMade, s_preHad, s_preFailed,
             // time per shader: 0.7-2 ms with the driver's cache full (Wukong, FF7 Rebirth), 30 ms and more with it empty (RE4); a big recording takes over 5 s either way
             (!s_preStop && s_preMade >= 100 && s_preTicks * 1000.0 / s_freq / s_preMade >= 8.0) ? " (cold driver cache rebuilt)" : "", pm.PrivateUsage / 1048576.0);
        // the recorded shader bytes aren't needed any more
        AcquireSRWLockExclusive(&s_lock);
        s_shaderBytes.clear(); s_rsBytes.clear();
        std::vector<BYTE>().swap(s_fileBuf);
        ReleaseSRWLockExclusive(&s_lock);
    }
    return 0;
}

static DWORD UsableProcessors(DWORD all);
static int AutoThreads(int share, int lo, int hi);

// The game is up (its own queues made, pipelines asked for or settled) and has made no device for 3 s: the
// time a preload may start. Shared by the ray tracing preload (rtpso.cpp, 0.7.7).
void PsoWaitPreloadTime(const char* who)
{
    if (!s_freq) { LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); s_freq = fq.QuadPart; }   // this module may be off
    // Wait until the game has created its own command queues (so its real device
    // and driver state are set up) and either started asking for pipelines or
    // settled after creating its queues.
    while (!s_gameReady) Sleep(100);
    for (;;)
    {
        if (s_asked >= s_cfg.after) break;
        if (s_gameReadyAt)
        {
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            double ms = (now.QuadPart - s_gameReadyAt) * 1000.0 / s_freq;
            if ((s_asked > 0 && ms >= 1500.0) || ms >= 6000.0) break;
        }
        Sleep(100);
    }
    Sleep(PRELOAD_EXTRA_WAIT_MS);
    // GLIDEPATH 0.7.2: Unreal makes a test device for every adapter (6 on a PC with an iGPU and several outputs)
    // after the first device and queue already exist. A preload running then froze Metal Eden in the NVIDIA
    // driver's shader cache at every launch (2026-12-09; the game started normally with Preload = 0), so the
    // preload starts only once no device has been created for 3 s.
    {
        int waited = 0;
        for (;;)
        {
            LARGE_INTEGER q; QueryPerformanceCounter(&q);
            double quiet = (q.QuadPart - s_lastDevCreate) * 1000.0 / s_freq;
            if (s_devCreating == 0 && quiet >= 3000.0) break;
            if (waited >= 60000) break;
            Sleep(50); waited += 50;
        }
        if (waited > 0) PLOG("%s waited %.1f s for the game to finish creating devices", who, waited / 1000.0);
    }
}

// For readymsg.cpp, read only: 0 not started, 1 busy, 2 done, 3 stopped; the share done and the seconds since it started.
// A huge compute shader (they come last) takes about 20 times as long as another pipeline: counted alike, the number
// would stand at 98% for the last 15 s.
static volatile LONG s_preBig;
int PsoPreloadProgress(double* share, double* secs)
{
    *share = 0; *secs = 0;
    if (!s_preStarted || !s_t0Pre) return 0;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    *secs = Secs(now.QuadPart - s_t0Pre);
    if (s_preStop) return 3;
    if (!s_preRunning) { *share = 1; return 2; }
    double total = s_preTotal, big = s_preBig, done = s_preDone, quick = total - big;
    double units = done <= quick ? done : quick + (done - quick) * 20.0;
    *share = total > 0 ? units / (quick + big * 20.0) : 0;
    return 1;
}

static DWORD WINAPI PreloadStart(LPVOID)
{
    WaitForSingleObject(s_loaded, INFINITE);
    if (!s_cfg.preload || s_work.empty()) return 0;
    PsoWaitPreloadTime("SHADERS: preload");
    int n = s_cfg.threads > 0 ? s_cfg.threads : AutoThreads(4, 4, 4);   // 16+ threads: 4, 8: 2, 4-6: 1
    int spare = GpPreloadSpareCores();   // 0.7.8
    s_preSpare = spare > 0;
    if (s_cfg.threads <= 0 && spare - 2 > n) n = spare - 2;
    s_preTotal = (LONG)s_work.size();
    s_preRunning = n;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    s_preStarted = 1;
    s_t0Pre = now.QuadPart;
    int needed = 0, big = 0;
    if (s_neededFirst)
    {
        // the ones a frame has waited for, in the order it asked; then the rest as recorded - the earliest sessions'
        // first, which is where play starts (a later one is mostly the game's own background list); the huge compute
        // shaders no frame has waited for at the very end
        std::vector<std::pair<UINT32, std::pair<UINT32, const std::string*>>> order;
        for (auto& wk : s_work)
        {
            auto it = s_needed.find(NeedHash(*wk.second));
            bool late = it == s_needed.end() && ComputeSize(*wk.second) > BIG_COMPUTE;
            order.push_back({ it != s_needed.end() ? it->second : late ? ~0u : ~0u - 1, wk });
            if (it != s_needed.end()) ++needed;
            if (late) ++big;
        }
        std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& c) { return a.first < c.first; });
        for (size_t i = 0; i < order.size(); ++i) s_work[i] = order[i].second;
        s_preBig = big;
    }
    char ord[140] = "scene-change ones first";
    if (s_neededFirst) _snprintf_s(ord, sizeof(ord), _TRUNCATE, "the %d a frame has waited for first, then as recorded, %d huge compute shaders last", needed, big);
    PLOG("SHADERS: the game has made %ld pipelines itself - preloading %ld recorded ones on %d threads%s (%s)",
         s_asked, s_preTotal, n, s_preSpare ? ", on the cores the game doesn't use" : "", ord);
    for (int i = 0; i < n; ++i)
    {
        HANDLE t = CreateThread(NULL, 0, PreloadWorker, (LPVOID)(INT_PTR)i, 0, NULL);
        if (t) CloseHandle(t); else InterlockedDecrement(&s_preRunning);
    }
    return 0;
}

// ----------------------------------------------------------------------------
// Stand-in pipelines ([Shaders] Async) - GLIDEPATH 0.4
// ----------------------------------------------------------------------------
//  A graphics pipeline the game asks for that isn't held yet is compiled on a
//  background thread, and the game gets a stand-in object back at once
//  instead of waiting 10-500 ms for the driver. The command list calls are
//  hooked: setting a stand-in that is ready sets the real pipeline; setting
//  one still compiling makes that command list skip its draws until another
//  pipeline is set - the object shows up a few frames late the first time
//  instead of the whole frame stalling (what UE5's PSO precaching and DXVK's
//  async patch do). Compute pipelines are never stood in for: skipping a
//  dispatch can break state that lasts (particles, history buffers).
//  Every call that hands a pipeline to D3D12 (Reset, ClearState,
//  CreateCommandList, GetCachedBlob) gets the real one - waiting for it if it
//  must.
extern "C" {
extern const int VT_CreateCommandList, VT_L_Close, VT_L_Reset, VT_L_ClearState, VT_L_DrawInstanced,
    VT_L_DrawIndexedInstanced, VT_L_SetPipelineState, VT_L_ExecuteIndirect, VT_L_DispatchMesh, VT_L_Dispatch,
    VT_PL_StorePipeline, VT_PL_GetSerializedSize, VT_PL_Serialize;
}
bool GpPatchSlot(void** vt, int idx, void* detour, void** orig);   // glidepath.cpp
bool GpHookCode(void* target, void* detour, void** orig);          // glidepath.cpp
LONGLONG GpQpc0();                                                 // glidepath.cpp: the hitch log's clock
bool GpUseSpareCores();                                            // glidepath.cpp: the calling thread off the game's big-cache cores; false = it can't leave them


struct AsyncPso;
static void AsyncBoost(AsyncPso* a);
static void* s_proxyVt;   // every stand-in's vtable: how one is told apart from a real pipeline
static SRWLOCK s_aqLock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_aqCv = CONDITION_VARIABLE_INIT;
static std::deque<AsyncPso*> s_aq;
static std::deque<AsyncPso*> s_aqBg;   // 0.7.7: background stand-ins, after s_aq

struct AsyncPso final : ID3D12PipelineState
{
    volatile LONG ref = 1;
    volatile LONG state = 0;                     // 0 compiling, 1 ready, 2 failed
    volatile LONG boosted = 0;                   // 1 once bumped to front of s_aq on first draw/wait
    volatile DWORD builder = 0;                  // 0.7.7: the worker compiling it (raised while the game waits)
    volatile LONG waiters = 0;                   // 0.7.7: game threads in Wait()
    ID3D12PipelineState* volatile real = NULL;
    HANDLE done = CreateEventA(NULL, TRUE, FALSE, NULL);
    std::string key;
    LONGLONG made = 0;
    NvExt nv;                                    // 0.8.0: NVIDIA's shader extensions, if its shaders use them
    // the stream, copied with everything it points at (the game's may be gone)
    std::vector<UINT64> stream; size_t size = 0;
    std::deque<std::vector<BYTE>> blobs;
    std::deque<std::vector<D3D12_INPUT_ELEMENT_DESC>> layouts;
    std::deque<std::string> names;
    std::deque<std::vector<D3D12_VIEW_INSTANCE_LOCATION>> views;
    ID3D12RootSignature* rs = NULL;
    bool compute = false;
    LONG no = 0;   // 0.6.8: its number, for the log (0 = a background one, not logged)
    bool bg = false;           // 0.7.7: asked by a background thread (counted in s_aQueuedBg)
    bool waitOnDraw = false;   // 0.7.7: a pass never skipped (UI, full-screen): drawing with it waits for it
    size_t bytes = 0;          // 0.7.7: copied inputs, for AsyncBackgroundMaxMB
    // what the game stores on it (kept here: the real one may not exist yet)
    SRWLOCK pdLock = SRWLOCK_INIT;
    struct PD { GUID g; std::vector<BYTE> data; IUnknown* unk; bool isUnk; };
    struct DeferredStore { ID3D12PipelineLibrary* lib; std::wstring name; };
    std::vector<PD> pd;
    UINT64 pdGen = 0;
    std::vector<DeferredStore> stores;

    ~AsyncPso()
    {
        if (real) real->Release();
        if (rs) rs->Release();
        for (auto& e : pd) if (e.unk) e.unk->Release();
        for (auto& s : stores) if (s.lib) s.lib->Release();
        if (done) CloseHandle(done);
    }
    void FreeInputs()
    {
        std::vector<UINT64>().swap(stream);
        blobs.clear(); layouts.clear(); names.clear(); views.clear();
        if (rs) { rs->Release(); rs = NULL; }
    }
    ID3D12PipelineState* Wait()
    {
        if (state == 0)
        {
            AsyncBoost(this); InterlockedIncrement(&s_aWaits);
            InterlockedIncrement(&waiters);
            PsoRaiseBuilder(builder);
            WaitForSingleObject(done, INFINITE);
            InterlockedDecrement(&waiters);
        }
        return real;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (!pp) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
            riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12PipelineState))
        { *pp = static_cast<ID3D12PipelineState*>(this); AddRef(); return S_OK; }
        // Forward extended / internal D3D12Core or wrapper-mod interfaces to the real pipeline
        if (ID3D12PipelineState* r = Wait()) return r->QueryInterface(riid, pp);
        *pp = NULL; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        LONG r = InterlockedDecrement(&ref);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    // GLIDEPATH 0.6.7: defer both SetPrivateData and SetPrivateDataInterface on the stand-in
    // while compiling, then replay all of them onto `real` before publishing state = 1.
    // Waiting synchronously in SetPrivateDataInterface blocked 94% of stand-ins (981/1039) when
    // wrapper mods like RE4RS attach an IUnknown tracking object to every created pipeline.
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* size, void* data) override
    {
        if (!size) return E_INVALIDARG;
        ID3D12PipelineState* r = NULL;
        AcquireSRWLockShared(&pdLock);
        if (state == 1 && real) { r = real; r->AddRef(); }
        else
        {
            HRESULT hr = DXGI_ERROR_NOT_FOUND;
            for (auto& e : pd)
            {
                if (e.g != g) continue;
                if ((e.isUnk && !e.unk) || (!e.isUnk && e.data.empty())) break;
                UINT need = e.isUnk ? (UINT)sizeof(IUnknown*) : (UINT)e.data.size();
                if (!data) { *size = need; hr = S_OK; break; }
                if (*size < need) { *size = need; hr = DXGI_ERROR_MORE_DATA; break; }
                if (e.isUnk) { *(IUnknown**)data = e.unk; e.unk->AddRef(); }
                else memcpy(data, e.data.data(), need);
                *size = need; hr = S_OK; break;
            }
            ReleaseSRWLockShared(&pdLock);
            if (hr == DXGI_ERROR_NOT_FOUND) *size = 0;
            return hr;
        }
        ReleaseSRWLockShared(&pdLock);
        HRESULT hr = r->GetPrivateData(g, size, data);
        r->Release();
        return hr;
    }
    IUnknown* PutLocked(REFGUID g, UINT size, const void* data, IUnknown* unk, bool isUnk)
    {
        if (isUnk && unk) unk->AddRef();
        IUnknown* old = NULL;
        size_t i = 0;
        while (i < pd.size() && pd[i].g != g) ++i;
        if (i < pd.size()) { old = pd[i].unk; pd.erase(pd.begin() + i); }
        pd.push_back({ g, (!isUnk && data && size) ? std::vector<BYTE>((const BYTE*)data, (const BYTE*)data + size) : std::vector<BYTE>(), isUnk ? unk : NULL, isUnk });
        ++pdGen;
        return old;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT size, const void* data) override
    {
        ID3D12PipelineState* r = NULL;
        IUnknown* old = NULL;
        AcquireSRWLockExclusive(&pdLock);
        if (state == 1 && real) { r = real; r->AddRef(); }
        else old = PutLocked(g, size, data, NULL, false);
        ReleaseSRWLockExclusive(&pdLock);
        if (old) old->Release();
        if (r) { HRESULT hr = r->SetPrivateData(g, size, data); r->Release(); return hr; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* unk) override
    {
        InterlockedIncrement(&s_aPrivate);
        ID3D12PipelineState* r = NULL;
        IUnknown* old = NULL;
        AcquireSRWLockExclusive(&pdLock);
        if (state == 1 && real) { r = real; r->AddRef(); }
        else old = PutLocked(g, 0, NULL, const_cast<IUnknown*>(unk), true);
        ReleaseSRWLockExclusive(&pdLock);
        if (old) old->Release();
        if (r) { HRESULT hr = r->SetPrivateDataInterface(g, unk); r->Release(); return hr; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) override
    {
        if (!name) return E_INVALIDARG;
        ID3D12PipelineState* r = NULL;
        IUnknown* old = NULL;
        AcquireSRWLockExclusive(&pdLock);
        if (state == 1 && real) { r = real; r->AddRef(); }
        else old = PutLocked(WKPDID_D3DDebugObjectNameW, (UINT)((wcslen(name) + 1) * sizeof(wchar_t)), name, NULL, false);
        ReleaseSRWLockExclusive(&pdLock);
        if (old) old->Release();
        if (r) { HRESULT hr = r->SetName(name); r->Release(); return hr; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** pp) override
    {
        return s_dev ? s_dev->QueryInterface(riid, pp) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetCachedBlob(ID3DBlob** blob) override
    {
        ID3D12PipelineState* r = Wait();
        return r ? r->GetCachedBlob(blob) : E_FAIL;
    }
};

static bool IsProxy(const void* p) { return p && s_proxyVt && *(void* const*)p == s_proxyVt; }
// GLIDEPATH 0.8.0: how many stand-ins are still being built (skytimer.cpp asks: what waits for one isn't drawn)
int PsoStandInsBuilding()
{
    AcquireSRWLockShared(&s_lock);
    const int n = (int)s_aPending.size();
    ReleaseSRWLockShared(&s_lock);
    return n;
}
bool PsoIsProxy(const void* p) { return IsProxy(p); }
ID3D12Pageable* PsoRealPageable(ID3D12Pageable* p)
{
    if (!IsProxy(p)) return p;
    AsyncPso* a = static_cast<AsyncPso*>(static_cast<ID3D12PipelineState*>(p));
    return a->state == 1 ? a->real : NULL;
}
typedef HRESULT (STDMETHODCALLTYPE* PFN_PLStore)(ID3D12PipelineLibrary*, LPCWSTR, ID3D12PipelineState*);
static const int MAX_PL_HOOKS = 4;
static void*       s_plTargets[MAX_PL_HOOKS];
static PFN_PLStore o_plStore[MAX_PL_HOOKS];
static volatile LONG s_nplCode;
static SRWLOCK s_plLock = SRWLOCK_INIT;
// Fallback vtable path if MinHook fails on a StorePipeline stub
struct PlibOrig { void* vt; PFN_PLStore Store; };
static PlibOrig s_plOrig[MAX_PL_HOOKS];
static volatile LONG s_nplVt;
static inline PFN_PLStore PLOrig(const ID3D12PipelineLibrary* l)
{
    void* vt = *(void* const*)l;
    for (LONG i = 1; i < s_nplVt; ++i) if (s_plOrig[i].vt == vt) return s_plOrig[i].Store;
    return s_plOrig[0].Store;
}
// GLIDEPATH 0.6.8: a stand-in's StorePipeline is done later, from the compile thread. It must not land
// between the game's GetSerializedSize and its Serialize: the library grows, the game's buffer is too
// small, Serialize fails with E_INVALIDARG - and Unreal treats that as fatal (Black Myth: Wukong, first
// launch, 2026-12-06: "PipelineLibrary->Serialize(...) failed ... E_INVALIDARG" at the end of its
// shader compile screen). From GetSerializedSize until Serialize returns (30 s at most) the late
// stores are parked, and done right after.
typedef SIZE_T (STDMETHODCALLTYPE* PFN_PLSize)(ID3D12PipelineLibrary*);
typedef HRESULT (STDMETHODCALLTYPE* PFN_PLSerialize)(ID3D12PipelineLibrary*, void*, SIZE_T);
static PFN_PLSize      o_plSize;
static PFN_PLSerialize o_plSerialize;
static void* s_plSizeTarget; static void* s_plSerTarget;
static SRWLOCK  s_plStoreLock = SRWLOCK_INIT;   // around every late store, the parked list and the freeze time
static LONGLONG s_plFreezeUntil;                // QPC time; 0 = not frozen
struct ParkedStore { ID3D12PipelineLibrary* lib; std::wstring name; ID3D12PipelineState* real; };
static std::vector<ParkedStore> s_plParked;
static volatile LONG s_plParkedTotal, s_plSerialized;
static void PLFlushParkedLocked()
{
    for (auto& e : s_plParked) { e.lib->StorePipeline(e.name.c_str(), e.real); e.lib->Release(); e.real->Release(); }
    s_plParked.clear();
}
// A stand-in's late store. Takes over the caller's reference on lib.
static void PLLateStore(ID3D12PipelineLibrary* lib, const std::wstring& name, ID3D12PipelineState* real)
{
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    AcquireSRWLockExclusive(&s_plStoreLock);
    if (s_plFreezeUntil && t.QuadPart < s_plFreezeUntil)
    {
        real->AddRef();
        s_plParked.push_back({ lib, name, real });
        InterlockedIncrement(&s_plParkedTotal);
    }
    else
    {
        s_plFreezeUntil = 0;
        PLFlushParkedLocked();
        lib->StorePipeline(name.c_str(), real);
        lib->Release();
    }
    ReleaseSRWLockExclusive(&s_plStoreLock);
}
static SIZE_T STDMETHODCALLTYPE h_PLSize(ID3D12PipelineLibrary* lib)
{
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    AcquireSRWLockExclusive(&s_plStoreLock);   // waits out a late store that is under way
    if (!s_plFreezeUntil || t.QuadPart >= s_plFreezeUntil) PLFlushParkedLocked();
    s_plFreezeUntil = t.QuadPart + s_freq * 30;
    ReleaseSRWLockExclusive(&s_plStoreLock);
    return o_plSize(lib);
}
static HRESULT STDMETHODCALLTYPE h_PLSerialize(ID3D12PipelineLibrary* lib, void* data, SIZE_T size)
{
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    AcquireSRWLockExclusive(&s_plStoreLock);
    s_plFreezeUntil = t.QuadPart + s_freq * 30;
    ReleaseSRWLockExclusive(&s_plStoreLock);
    HRESULT hr = o_plSerialize(lib, data, size);
    AcquireSRWLockExclusive(&s_plStoreLock);
    s_plFreezeUntil = 0;
    size_t parked = s_plParked.size();
    PLFlushParkedLocked();
    ReleaseSRWLockExclusive(&s_plStoreLock);
    if (InterlockedIncrement(&s_plSerialized) <= 8 || FAILED(hr))
        PLOG("SHADERS: the game saved its pipeline library (%zu KB, 0x%08lX) - %zu late stand-in stores held back meanwhile, done now (%ld in all)",
             size / 1024, (unsigned long)hr, parked, s_plParkedTotal);
    return hr;
}
static HRESULT PLStoreBody(ID3D12PipelineLibrary* lib, LPCWSTR name, ID3D12PipelineState* pso, PFN_PLStore orig)
{
    if (!IsProxy(pso)) return orig(lib, name, pso);
    AsyncPso* a = static_cast<AsyncPso*>(pso);
    if (a->state == 1 && a->real) return orig(lib, name, a->real);
    if (a->state == 2) return S_OK;
    ID3D12PipelineState* ready = NULL;
    AcquireSRWLockExclusive(&a->pdLock);
    if (a->state == 1 && a->real) ready = a->real;
    else if (a->state == 0)
    {
        lib->AddRef();
        a->stores.push_back({ lib, name ? name : L"" });
    }
    ReleaseSRWLockExclusive(&a->pdLock);
    return ready ? orig(lib, name, ready) : S_OK;
}
template <int I> static HRESULT STDMETHODCALLTYPE h_MPLStore(ID3D12PipelineLibrary* lib, LPCWSTR name, ID3D12PipelineState* pso)
{
    return PLStoreBody(lib, name, pso, o_plStore[I]);
}
static void* const PL_STORE_DETOURS[MAX_PL_HOOKS] = { (void*)h_MPLStore<0>, (void*)h_MPLStore<1>, (void*)h_MPLStore<2>, (void*)h_MPLStore<3> };
static HRESULT STDMETHODCALLTYPE h_PLStorePipeline(ID3D12PipelineLibrary* lib, LPCWSTR name, ID3D12PipelineState* pso)
{
    return PLStoreBody(lib, name, pso, PLOrig(lib));
}
void PsoHookPipelineLibrary(void* libObj)
{
    if (!libObj || !s_async) return;
    ID3D12PipelineLibrary* pl = NULL;
    if (FAILED(((IUnknown*)libObj)->QueryInterface(IID_PPV_ARGS(&pl))) || !pl) return;
    void** vt = *(void***)pl;
    void* target = vt[VT_PL_StorePipeline];
    AcquireSRWLockExclusive(&s_plLock);
    bool hooked = false;
    for (LONG i = 0; i < s_nplCode; ++i) if (s_plTargets[i] == target) { hooked = true; break; }
    if (!hooked && s_nplCode < MAX_PL_HOOKS)
    {
        LONG idx = s_nplCode;
        if (GpHookCode(target, PL_STORE_DETOURS[idx], (void**)&o_plStore[idx]))
        {
            s_plTargets[idx] = target;
            InterlockedExchange(&s_nplCode, idx + 1);
            hooked = true;
            PLOG("SHADERS: hooked ID3D12PipelineLibrary::StorePipeline (code) for stand-in safety");
        }
    }
    if (!hooked)
    {
        bool have = false;
        for (LONG i = 0; i < s_nplVt; ++i) if (s_plOrig[i].vt == vt) { have = true; break; }
        if (!have && s_nplVt < MAX_PL_HOOKS)
        {
            LONG idx = s_nplVt;
            s_plOrig[idx].vt = vt;
            s_plOrig[idx].Store = (PFN_PLStore)target;
            InterlockedExchange(&s_nplVt, idx + 1);
            void* orig = NULL;
            if (GpPatchSlot(vt, VT_PL_StorePipeline, (void*)h_PLStorePipeline, &orig))
                PLOG("SHADERS: hooked ID3D12PipelineLibrary::StorePipeline (vtable) for stand-in safety");
        }
    }
    // GLIDEPATH 0.6.8: GetSerializedSize / Serialize, to keep late stores out of the game's save
    void* sizeT = vt[VT_PL_GetSerializedSize]; void* serT = vt[VT_PL_Serialize];
    if (!s_plSizeTarget && !s_plSerTarget)
    {
        bool a = GpHookCode(sizeT, (void*)h_PLSize, (void**)&o_plSize);
        bool b = a && GpHookCode(serT, (void*)h_PLSerialize, (void**)&o_plSerialize);
        if (a) s_plSizeTarget = sizeT;
        if (b) s_plSerTarget = serT;
        PLOG(a && b ? "SHADERS: hooked ID3D12PipelineLibrary::GetSerializedSize and Serialize - late stand-in stores stay out of the game's save"
                    : "SHADERS: could not hook ID3D12PipelineLibrary::GetSerializedSize / Serialize - late stand-in stores are not kept out of the game's save");
    }
    else if (s_plSizeTarget != sizeT || s_plSerTarget != serT)
    {
        static volatile LONG once;
        if (InterlockedExchange(&once, 1) == 0)
            PLOG("SHADERS: a second kind of pipeline library appeared - its save is not guarded against late stand-in stores");
    }
    ReleaseSRWLockExclusive(&s_plLock);
    pl->Release();
}
// The real pipeline for anything the game hands to D3D12; NULL while a stand-in compiles (wait = false).
static ID3D12PipelineState* RealOf(ID3D12PipelineState* p, bool wait)
{
    if (!IsProxy(p)) return p;
    AsyncPso* a = static_cast<AsyncPso*>(p);
    return wait ? a->Wait() : (a->state == 1 ? a->real : NULL);
}

// Copies a graphics stream with everything it points at; false = not stood in for (compute, unknown parts).
// 0.7.5: why the last CopyStream on this thread turned a pipeline down for its kind of pass (empty: not for that)
static __declspec(thread) char t_passWhy[200];
static bool HdrFormat(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R32G32B32A32_FLOAT;
}
static bool CopyStream(const D3D12_PIPELINE_STATE_STREAM_DESC* d, AsyncPso* a, bool anyPass = false)
{
    t_passWhy[0] = 0;
    const BYTE* p = (const BYTE*)d->pPipelineStateSubobjectStream;
    const BYTE* end = p + d->SizeInBytes;
    a->size = d->SizeInBytes;
    a->stream.resize((a->size + 7) / 8 + 1);
    BYTE* w = (BYTE*)a->stream.data();
    memcpy(w, p, a->size);
    bool hasInput = false, hasMesh = false, depthEnable = true, depthWrite = true;
    D3D12_COMPARISON_FUNC depthFunc = D3D12_COMPARISON_FUNC_LESS;
    bool indepBlend = false;
    bool rtBlended[8] = {};
    UINT numRtv = 0;
    DXGI_FORMAT rtFormats[8] = {};
    DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
    for (size_t off = 0; off < a->size; )
    {
        UINT type = *(const UINT*)(p + off);
        SubInfo si;
        if (!Info(type, si) || off + si.off + si.innerSize > a->size) return false;
        const BYTE* in = p + off + si.off;
        BYTE* out = w + off + si.off;
        off += si.size;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT)
            dsvFormat = *(const DXGI_FORMAT*)in;
        else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL ||
                 type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 ||
                 type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2)
        {
            const D3D12_DEPTH_STENCIL_DESC* ds = (const D3D12_DEPTH_STENCIL_DESC*)in;
            depthEnable = ds->DepthEnable != FALSE;
            depthWrite = ds->DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ZERO;
            depthFunc = ds->DepthFunc;
        }
        else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND)
        {
            const D3D12_BLEND_DESC* bd = (const D3D12_BLEND_DESC*)in;
            indepBlend = bd->IndependentBlendEnable != FALSE;
            for (int i = 0; i < 8; ++i)
                rtBlended[i] = bd->RenderTarget[i].BlendEnable != FALSE && bd->RenderTarget[i].DestBlend != D3D12_BLEND_ZERO;
        }
        else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS)
        {
            const D3D12_RT_FORMAT_ARRAY* rtf = (const D3D12_RT_FORMAT_ARRAY*)in;
            numRtv = rtf->NumRenderTargets;
            for (int i = 0; i < 8; ++i) rtFormats[i] = rtf->RTFormats[i];
        }
        switch (si.kind)
        {
        case K_RAW: break;
        case K_ROOTSIG:
            if ((a->rs = *(ID3D12RootSignature* const*)in)) a->rs->AddRef();
            break;
        case K_SHADER:
        {
            D3D12_SHADER_BYTECODE sb = *(const D3D12_SHADER_BYTECODE*)in;
            if (sb.pShaderBytecode && sb.BytecodeLength)
            {
                // Only treat a stream as compute when CS actually has bytecode: RE Engine includes
                // an empty CS = { NULL, 0 } subobject inside every graphics/mesh pipeline stream.
                if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS)
                {
                    if (!s_asyncCompute) return false;
                    a->compute = true;
                }
                else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) hasMesh = true;
                a->blobs.emplace_back((const BYTE*)sb.pShaderBytecode, (const BYTE*)sb.pShaderBytecode + sb.BytecodeLength);
                sb.pShaderBytecode = a->blobs.back().data();
            }
            else sb = {};
            memcpy(out, &sb, sizeof(sb));
            break;
        }
        case K_INPUT:
        {
            D3D12_INPUT_LAYOUT_DESC il = *(const D3D12_INPUT_LAYOUT_DESC*)in;
            if (il.pInputElementDescs && il.NumElements)
            {
                hasInput = true;
                a->layouts.emplace_back(il.pInputElementDescs, il.pInputElementDescs + il.NumElements);
                for (auto& e : a->layouts.back())
                {
                    a->names.emplace_back(e.SemanticName ? e.SemanticName : "");
                    e.SemanticName = a->names.back().c_str();
                }
                il.pInputElementDescs = a->layouts.back().data();
            }
            else il = {};
            memcpy(out, &il, sizeof(il));
            break;
        }
        case K_SO:
        {
            const D3D12_STREAM_OUTPUT_DESC* so = (const D3D12_STREAM_OUTPUT_DESC*)in;
            if (so->NumEntries || so->NumStrides) return false;
            D3D12_STREAM_OUTPUT_DESC z = {}; z.RasterizedStream = so->RasterizedStream;
            memcpy(out, &z, sizeof(z));
            break;
        }
        case K_CACHED: { D3D12_CACHED_PIPELINE_STATE z = {}; memcpy(out, &z, sizeof(z)); break; }
        case K_VIEWINST:
        {
            D3D12_VIEW_INSTANCING_DESC vi = *(const D3D12_VIEW_INSTANCING_DESC*)in;
            if (vi.pViewInstanceLocations && vi.ViewInstanceCount)
            {
                a->views.emplace_back(vi.pViewInstanceLocations, vi.pViewInstanceLocations + vi.ViewInstanceCount);
                vi.pViewInstanceLocations = a->views.back().data();
            }
            else vi.pViewInstanceLocations = NULL;
            memcpy(out, &vi, sizeof(vi));
            break;
        }
        }
    }
    // Never stand in for opaque fullscreen / post-process / LUT / tonemapper passes, or for 2D / UI /
    // font-atlas / RetainerBox / offscreen-bake passes (no depth buffer, depth disabled, or no-op ALWAYS
    // depth test): skipping a one-shot cached UI or font/LUT pass leaves textures or text corrupted.
    // Stand in only for depth-tested 3D geometry (including mesh-shader and depth/shadow passes) and
    // depth-tested blended 3D passes (translucent VFX, particles, volumetric fog, decals).
    bool depthTested = dsvFormat != DXGI_FORMAT_UNKNOWN && depthEnable &&
                       (depthWrite || depthFunc != D3D12_COMPARISON_FUNC_ALWAYS);
    bool allBlended = depthTested && numRtv > 0;
    for (UINT i = 0; i < numRtv && i < 8 && allBlended; ++i)
        allBlended = rtBlended[indepBlend ? i : 0];
    // 0.7.7: depth written with an ALWAYS test and no vertex layout is a full-screen depth copy / clear (a resolve, a
    // hi-Z build), not geometry: skipping it would leave that frame's depth buffer wrong for every later pass
    const bool depthGeometry = depthWrite && depthFunc != D3D12_COMPARISON_FUNC_ALWAYS;
    bool safe3d = depthTested && (hasInput || hasMesh || depthGeometry);
    // GLIDEPATH 0.7.5: [Shaders] AsyncEffects - two more kinds of pass that are drawn every frame as part of the
    // scene, never baked once and kept (Stellar Blade's move hitches, 62-82 ms in the driver on the game's thread):
    //  - G-buffer geometry with no vertex layout: depth-tested, drawing into 2 or more targets at once, the vertices
    //    read from buffers by the shader itself (no input layout, so the rule above took it for a full-screen pass).
    //    Skipped, an object is missing for the frames its compile takes - the same as other 3D stand-ins.
    //  - blended effects drawn onto the scene's HDR image: depth test off, but the scene's depth buffer bound, every
    //    target blended and in a float HDR format (16/32-bit float, 11-11-10). Menus, text and one-time bakes draw into
    //    8-bit or 10-bit targets with no depth buffer, so they stay out. Skipped, the effect appears a frame or two late.
    bool gbufNoInput = false, hdrEffect = false;
    if (s_asyncEffects && !a->compute && !safe3d && !allBlended)
    {
        gbufNoInput = depthTested && numRtv >= 2 && depthFunc != D3D12_COMPARISON_FUNC_ALWAYS;
        if (!gbufNoInput && !depthTested && dsvFormat != DXGI_FORMAT_UNKNOWN && numRtv > 0)
        {
            hdrEffect = true;
            for (UINT i = 0; i < numRtv && i < 8 && hdrEffect; ++i)
                hdrEffect = rtBlended[indepBlend ? i : 0] && HdrFormat(rtFormats[i]);
        }
        // GLIDEPATH 0.7.8: AsyncEffects = 2. High on Life, 2026-12-12: its decals got a stand-in when the camera was
        // outside their box (depth tested) and held the frame up when it was inside (the same shaders, test off).
        //  - decals: blended into 2 or more targets at once with the scene's depth buffer bound
        //  - light effects added into 2 or more HDR targets (the translucency lighting volume), every frame anew
        // Screens, text and cached texture pages draw into one target, or into 8-bit ones with no depth buffer.
        if (s_asyncEffects >= 2 && !gbufNoInput && !hdrEffect && !depthTested && numRtv >= 2)
        {
            bool blended = true, hdr = true;
            for (UINT i = 0; i < numRtv && i < 8; ++i) { blended &= rtBlended[indepBlend ? i : 0]; hdr &= HdrFormat(rtFormats[i]); }
            hdrEffect = blended && (hdr || dsvFormat != DXGI_FORMAT_UNKNOWN);
        }
    }
    if (!a->compute && !safe3d && !allBlended && !gbufNoInput && !hdrEffect)
    {
        // 0.7.7: a background request for a pass that is never skipped: stood in for, but drawing with it
        // before it is built waits for that one pipeline (moved to the front of the queue)
        if (anyPass) { a->waitOnDraw = true; return true; }
        bool anyBlend = false;
        for (UINT i = 0; i < numRtv && i < 8; ++i) anyBlend |= rtBlended[indepBlend ? i : 0];
        sprintf_s(t_passWhy, "depth %s, %s, vertex layout %s, %u target%s (first format %d)%s, %s",
                  dsvFormat == DXGI_FORMAT_UNKNOWN ? "buffer none" : !depthEnable ? "test off" : depthFunc == D3D12_COMPARISON_FUNC_ALWAYS ? "test ALWAYS" : depthWrite ? "tested + written" : "tested",
                  dsvFormat == DXGI_FORMAT_UNKNOWN ? "no depth buffer" : "depth buffer bound",
                  hasInput ? "yes" : hasMesh ? "mesh shader" : "none", numRtv, numRtv == 1 ? "" : "s", (int)rtFormats[0],
                  anyBlend ? ", blended" : ", opaque", s_asyncEffects ? "AsyncEffects doesn't cover it" : "AsyncEffects = 0");
        return false;
    }
    if (gbufNoInput) InterlockedIncrement(&s_aGbufNoInput);
    if (hdrEffect) InterlockedIncrement(&s_aHdrEffect);
    return true;
}

// Bump a stand-in to the front of the compile queue the first time the game tries to draw or wait on it.
static void AsyncBoost(AsyncPso* a)
{
    if (a->state != 0 || InterlockedExchange(&a->boosted, 1) != 0) return;
    bool woke = false;
    AcquireSRWLockExclusive(&s_aqLock);
    for (auto it = s_aq.begin(); it != s_aq.end(); ++it)
    {
        if (*it == a)
        {
            if (it != s_aq.begin()) { s_aq.erase(it); s_aq.push_front(a); InterlockedIncrement(&s_aBoosted); }
            woke = true;
            break;
        }
    }
    if (!woke && a->bg)   // 0.7.7: a background one the game needs now goes ahead of everything
        for (auto it = s_aqBg.begin(); it != s_aqBg.end(); ++it)
            if (*it == a) { s_aqBg.erase(it); s_aq.push_front(a); InterlockedIncrement(&s_aBoosted); woke = true; break; }
    ReleaseSRWLockExclusive(&s_aqLock);
    if (woke) WakeConditionVariable(&s_aqCv);
}

static DWORD WINAPI AsyncWorker(LPVOID param)
{
    const bool bgOnly = param != NULL;   // 0.7.7: an extra thread for background stand-ins (and boosted ones)
    SetThreadDescription(GetCurrentThread(), bgOnly ? L"Glidepath pipeline compile (background)" : L"Glidepath pipeline compile");
    // below the game's threads: compiles use idle CPU only. At normal priority, 30 of them
    // starved Townfall's menu and level load on a cold first run (470-580 ms frames, a 4.2 s
    // load-in frame; 2026-11-30)
    SetThreadPriority(GetCurrentThread(), bgOnly ? THREAD_PRIORITY_LOWEST : THREAD_PRIORITY_BELOW_NORMAL);
    // 0.6.8: [Shaders] AsyncPlayThreads (2). Was 6: eleven compute stand-ins at once, six compiling together, had
    // Wukong's RHI thread wait for the process heap's lock 70-80% of each frame (the driver's compiler allocates
    // from it), against 20-40% with one compile running - 40 ms frames for half a second (2026-12-06)
    const LONG playCap = s_asyncPlayThreads <= 0 || s_asyncPlayThreads > s_asyncThreads ? s_asyncThreads : s_asyncPlayThreads;
    for (;;)
    {
        AcquireSRWLockExclusive(&s_aqLock);
        bool fromBg = false;
        for (;;)
        {
            // 0.7.7: the game's own requests (s_aq) first, then background stand-ins (s_aqBg); the extra
            // background threads take from s_aq only what the game is waiting on (boosted)
            bool fg = !s_aq.empty() && (!bgOnly || s_aq.front()->boosted);
            if (!fg && s_aqBg.empty()) { SleepConditionVariableSRW(&s_aqCv, &s_aqLock, bgOnly ? 50 : INFINITE, 0); continue; }
            // During steady gameplay, cap concurrent non-urgent driver compiles to playCap so
            // background bursts don't contend for CPU/L3/driver locks; urgent (boosted) on-screen
            // stand-ins and large loading bursts use all threads immediately.
            if (fg && s_asked >= 300 && s_aQueued < 64 && s_aActive >= playCap && !s_aq.front()->boosted)
            {
                if (s_aqBg.empty()) { SleepConditionVariableSRW(&s_aqCv, &s_aqLock, 15, 0); continue; }
                fg = false;
            }
            fromBg = !fg;
            break;
        }
        AsyncPso* a;
        if (fromBg) { a = s_aqBg.front(); s_aqBg.pop_front(); }
        else { a = s_aq.front(); s_aq.pop_front(); }
        InterlockedIncrement(&s_aActive);
        ReleaseSRWLockExclusive(&s_aqLock);
        SetThreadPriority(GetCurrentThread(), bgOnly ? THREAD_PRIORITY_LOWEST : THREAD_PRIORITY_BELOW_NORMAL);   // raised for a waiter before?
        InterlockedExchange((volatile LONG*)&a->builder, (LONG)GetCurrentThreadId());
        if (a->waiters) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);   // the game was already waiting for it
        struct Dec
        {
            AsyncPso* a;
            ~Dec()
            {
                InterlockedDecrement(&s_aActive);
                if (a->bg) { InterlockedDecrement(&s_aQueuedBg); InterlockedAdd64(&s_aBgBytes, -(LONG64)a->bytes); }
                else InterlockedDecrement(&s_aQueued);
                if (s_aQueued > 0 || s_aQueuedBg > 0) WakeConditionVariable(&s_aqCv);
            }
        } dec{ a };   // queued = waiting or compiling

        D3D12_PIPELINE_STATE_STREAM_DESC sd = { a->size, a->stream.data() };
        ID3D12PipelineState* real = NULL;
        HRESULT hr;
        {
            // 0.8.0: checked before the stand-in was made - that the register is known. Whether the driver takes the
            // switch on this thread is only known here: if it doesn't, nothing is built. Built without it, the shader would
            // be compiled wrong with no error (the GPU hang in Wukong); what it draws stays hidden instead, and the next
            // such pipeline is left to the game's thread (NvExtKnown).
            NvExtScope ext(s_dev, a->nv);
            if (ext.ok)
            {
                PsoBgBuildBegin();
                hr = s_aOrig(s_dev, &sd, IID_PPV_ARGS(&real));
                PsoBgBuildEnd();
            }
            else hr = E_FAIL;
        }
        if (SUCCEEDED(hr) && real)
        {
            // Replay all deferred SetPrivateData and SetPrivateDataInterface entries onto real
            // before publishing a->real and state = 1. Re-check pdGen under pdLock so any concurrent
            // mutation while replaying is never lost, and transfer ownership cleanly so real holds
            // the single authoritative reference.
            std::vector<AsyncPso::DeferredStore> stores;
            for (;;)
            {
                std::vector<AsyncPso::PD> snap;
                UINT64 gen = 0;
                AcquireSRWLockShared(&a->pdLock);
                gen = a->pdGen;
                snap = a->pd;
                for (auto& e : snap) if (e.unk) e.unk->AddRef();
                ReleaseSRWLockShared(&a->pdLock);
                for (auto& e : snap)
                {
                    if (e.isUnk) real->SetPrivateDataInterface(e.g, e.unk);
                    else real->SetPrivateData(e.g, (UINT)e.data.size(), e.data.empty() ? NULL : e.data.data());
                    if (e.unk) e.unk->Release();
                }
                std::vector<AsyncPso::PD> trash;
                bool published = false;
                AcquireSRWLockExclusive(&a->pdLock);
                if (a->pdGen == gen)
                {
                    InterlockedExchangePointer((void* volatile*)&a->real, real);
                    InterlockedExchange(&a->state, 1);
                    trash.swap(a->pd);
                    stores.swap(a->stores);
                    published = true;
                }
                ReleaseSRWLockExclusive(&a->pdLock);
                for (auto& e : trash) if (e.unk) e.unk->Release();
                if (published) break;
            }
            Hold(a->key, real, true);
            for (auto& st : stores)
            {
                if (st.lib) PLLateStore(st.lib, st.name, real);   // 0.6.8: not while the game saves the library
            }
            if (a->compute)
            {
                LARGE_INTEGER t; QueryPerformanceCounter(&t);
                InterlockedExchange64(&s_aGuardUntil, t.QuadPart + s_freq * GUARD_AFTER_MS / 1000);
                InterlockedDecrement(&s_aComputePending);
            }
            InterlockedIncrement(&s_aReady);
        }
        else
        {
            InterlockedExchange(&a->state, 2);
            if (a->compute) InterlockedDecrement(&s_aComputePending);
            if (InterlockedIncrement(&s_aFailed) <= 3)
                PLOG("SHADERS: a stand-in's pipeline failed to compile (0x%08lX) - what it draws stays hidden", (unsigned long)hr);
        }
        SetEvent(a->done);
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        LONG us = (LONG)((now.QuadPart - a->made) * 1000000 / s_freq);
        if (a->no > 0 && a->no <= 400 && us >= 20000)
            PLOG("SHADERS: stand-in %ld ready after %.0f ms (dispatches skipped so far %lld, draws %lld)", a->no, us / 1000.0, s_aDispatchSkipped, s_aDrawsSkipped);
        InterlockedAdd64(&s_aLatTotalUs, us);
        for (LONG m = s_aLatMaxUs; us > m; m = s_aLatMaxUs)
            if (InterlockedCompareExchange(&s_aLatMaxUs, us, m) == m) break;
        AcquireSRWLockExclusive(&s_lock);
        auto it = s_aPending.find(a->key);
        if (it != s_aPending.end() && it->second == a) s_aPending.erase(it);
        ReleaseSRWLockExclusive(&s_lock);
        a->FreeInputs();
        a->Release();   // the worker's reference
    }
}

// Command lists skipping draws: their pipeline is a stand-in still compiling. Each list
// is recorded by one thread at a time, so only that thread adds or removes its entry.
// 64 cache-line-sized buckets of 8 pointers (512 slots) + 64-slot overflow: lock-free O(1) lookup.
static const int SKIP_BUCKETS = 64, SKIP_PER_BUCKET = 8, SKIP_OVERFLOW = 64;
static alignas(64) void* volatile s_skip[SKIP_BUCKETS][SKIP_PER_BUCKET];
static void* volatile s_skipOv[SKIP_OVERFLOW];
static volatile LONG s_skipN, s_skipOvN;
static inline size_t SkipBucket(const void* l)
{
    return (size_t)((((uintptr_t)l >> 4) * 11400714819323198485ull) >> 58) & (SKIP_BUCKETS - 1);
}
static bool SkipHas(const void* l)
{
    void* volatile* b = s_skip[SkipBucket(l)];
    for (int i = 0; i < SKIP_PER_BUCKET; ++i) if (b[i] == l) return true;
    if (s_skipOvN)
        for (int i = 0; i < SKIP_OVERFLOW; ++i) if (s_skipOv[i] == l) return true;
    return false;
}
static bool SkipSet(void* l)
{
    if (SkipHas(l)) return true;
    void* volatile* b = s_skip[SkipBucket(l)];
    for (int i = 0; i < SKIP_PER_BUCKET; ++i)
        if (!b[i] && InterlockedCompareExchangePointer(&b[i], l, NULL) == NULL) { InterlockedIncrement(&s_skipN); return true; }
    for (int i = 0; i < SKIP_OVERFLOW; ++i)
        if (!s_skipOv[i] && InterlockedCompareExchangePointer(&s_skipOv[i], l, NULL) == NULL)
        { InterlockedIncrement(&s_skipOvN); InterlockedIncrement(&s_skipN); return true; }
    InterlockedIncrement(&s_aNoRoom);
    return false;
}
static void SkipClear(const void* l)
{
    if (!s_skipN) return;
    void* volatile* b = s_skip[SkipBucket(l)];
    for (int i = 0; i < SKIP_PER_BUCKET; ++i)
        if (b[i] == l) { InterlockedExchangePointer(&b[i], NULL); InterlockedDecrement(&s_skipN); return; }
    if (s_skipOvN)
        for (int i = 0; i < SKIP_OVERFLOW; ++i)
            if (s_skipOv[i] == l) { InterlockedExchangePointer(&s_skipOv[i], NULL); InterlockedDecrement(&s_skipOvN); InterlockedDecrement(&s_skipN); return; }
}
static inline bool Skipping(const void* l) { return s_skipN && SkipHas(l); }

typedef ID3D12GraphicsCommandList CL;
typedef HRESULT (STDMETHODCALLTYPE* PFN_Close)(CL*);
typedef HRESULT (STDMETHODCALLTYPE* PFN_Reset)(CL*, ID3D12CommandAllocator*, ID3D12PipelineState*);
typedef void (STDMETHODCALLTYPE* PFN_ClearState)(CL*, ID3D12PipelineState*);
typedef void (STDMETHODCALLTYPE* PFN_Draw)(CL*, UINT, UINT, UINT, UINT);
typedef void (STDMETHODCALLTYPE* PFN_DrawIdx)(CL*, UINT, UINT, UINT, INT, UINT);
typedef void (STDMETHODCALLTYPE* PFN_SetPSO)(CL*, ID3D12PipelineState*);
typedef void (STDMETHODCALLTYPE* PFN_ExecInd)(CL*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
typedef void (STDMETHODCALLTYPE* PFN_Mesh)(CL*, UINT, UINT, UINT);
typedef void (STDMETHODCALLTYPE* PFN_Dispatch)(CL*, UINT, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCL)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
static const int MAX_CL_HOOKS = 8;
// MinHook code-hook slots per command-list method (up to 8 different target functions per method; 4 until 0.8.0).
// Code-hooking the underlying D3D12Core entry points ensures even wrapper mods / saved function pointers /
// CreateCommandList1 lists cannot bypass stand-in unwrapping.
static void*          s_tClose[MAX_CL_HOOKS];     static PFN_Close      o_mClose[MAX_CL_HOOKS];     static int s_nClose;
static void*          s_tReset[MAX_CL_HOOKS];     static PFN_Reset      o_mReset[MAX_CL_HOOKS];     static int s_nReset;
static void*          s_tClear[MAX_CL_HOOKS];     static PFN_ClearState o_mClear[MAX_CL_HOOKS];     static int s_nClear;
static void*          s_tDraw[MAX_CL_HOOKS];      static PFN_Draw       o_mDraw[MAX_CL_HOOKS];      static int s_nDraw;
static void*          s_tDrawIdx[MAX_CL_HOOKS];   static PFN_DrawIdx    o_mDrawIdx[MAX_CL_HOOKS];   static int s_nDrawIdx;
static void*          s_tSetPSO[MAX_CL_HOOKS];    static PFN_SetPSO     o_mSetPSO[MAX_CL_HOOKS];    static int s_nSetPSO;
static void*          s_tExecInd[MAX_CL_HOOKS];   static PFN_ExecInd    o_mExecInd[MAX_CL_HOOKS];   static int s_nExecInd;
static void*          s_tMesh[MAX_CL_HOOKS];      static PFN_Mesh       o_mMesh[MAX_CL_HOOKS];      static int s_nMesh;
static void*          s_tDispatch[MAX_CL_HOOKS];  static PFN_Dispatch   o_mDispatch[MAX_CL_HOOKS];  static int s_nDispatch;

// Fallback vtable-patch state (used only if MinHook fails on a specific stub)
struct ListOrig
{
    void* vt;
    PFN_Close Close; PFN_Reset Reset; PFN_ClearState ClearState; PFN_Draw Draw; PFN_DrawIdx DrawIdx;
    PFN_SetPSO SetPSO; PFN_ExecInd ExecInd; PFN_Mesh Mesh; PFN_Dispatch Dispatch;
};
static ListOrig s_lo[MAX_CL_HOOKS];
static volatile LONG s_nlo;
static PFN_CCL o_CCL;
static inline const ListOrig& LO(const CL* l)
{
    void* vt = *(void* const*)l;
    for (LONG i = 1; i < s_nlo; ++i) if (s_lo[i].vt == vt) return s_lo[i];
    return s_lo[0];
}

// a stand-in being set: the real pipeline if ready, else skip (or, with no room to skip, wait)
static ID3D12PipelineState* Settle(CL* l, ID3D12PipelineState* p, bool* skip)
{
    *skip = false;
    if (!IsProxy(p)) { SkipClear(l); return p; }
    AsyncPso* a = static_cast<AsyncPso*>(p);
    ID3D12PipelineState* r = RealOf(p, false);
    if (r) { SkipClear(l); return r; }
    if (a->state == 2) { SkipSet(l); *skip = true; return NULL; }   // never compiled: what it draws stays hidden
    if (a->waitOnDraw)   // 0.7.7: a pass that is never skipped - wait for this one pipeline (boosted to the front)
    {
        r = RealOf(p, true);
        if (r) { SkipClear(l); return r; }
        SkipSet(l); *skip = true; return NULL;
    }
    AsyncBoost(a);
    if (SkipSet(l)) { *skip = true; return NULL; }
    r = RealOf(p, true);
    SkipClear(l);
    if (!r) { SkipSet(l); *skip = true; }
    return r;
}

static inline void DoSetPSO(CL* l, ID3D12PipelineState* p, PFN_SetPSO orig)
{
    bool skip; ID3D12PipelineState* r = Settle(l, p, &skip);
    if (!skip) orig(l, r);
}
static inline HRESULT DoReset(CL* l, ID3D12CommandAllocator* al, ID3D12PipelineState* p, PFN_Reset orig)
{
    SkipClear(l);
    bool skip; ID3D12PipelineState* r = Settle(l, p, &skip);
    if (!skip) return orig(l, al, r);
    HRESULT hr = orig(l, al, NULL);
    if (FAILED(hr)) SkipClear(l);
    return hr;
}
static inline void DoClearState(CL* l, ID3D12PipelineState* p, PFN_ClearState orig)
{
    bool skip; ID3D12PipelineState* r = Settle(l, p, &skip);
    orig(l, skip ? NULL : r);
}
static inline HRESULT DoClose(CL* l, PFN_Close orig) { SkipClear(l); return orig(l); }
static inline void DoDraw(CL* l, UINT a, UINT b, UINT c, UINT d, PFN_Draw orig)
{
    if (Skipping(l)) { InterlockedIncrement64(&s_aDrawsSkipped); return; }
    orig(l, a, b, c, d);
}
static inline void DoDrawIdx(CL* l, UINT a, UINT b, UINT c, INT d, UINT e, PFN_DrawIdx orig)
{
    if (Skipping(l)) { InterlockedIncrement64(&s_aDrawsSkipped); return; }
    orig(l, a, b, c, d, e);
}
static inline void DoExecInd(CL* l, ID3D12CommandSignature* s, UINT n, ID3D12Resource* a, UINT64 ao, ID3D12Resource* c, UINT64 co, PFN_ExecInd orig)
{
    if (Skipping(l)) { InterlockedIncrement64(&s_aDrawsSkipped); return; }
    if (s_asyncCompute && s_asyncGuard)
    {
        bool hold = s_aComputePending > 0;
        if (!hold && s_aGuardUntil) { LARGE_INTEGER t; QueryPerformanceCounter(&t); hold = t.QuadPart < s_aGuardUntil; }
        if (hold) { InterlockedIncrement64(&s_aIndirectHeld); return; }
    }
    orig(l, s, n, a, ao, c, co);
}
static inline void DoDispatch(CL* l, UINT x, UINT y, UINT z, PFN_Dispatch orig)
{
    if (Skipping(l)) { InterlockedIncrement64(&s_aDispatchSkipped); return; }
    orig(l, x, y, z);
}
static inline void DoMesh(CL* l, UINT x, UINT y, UINT z, PFN_Mesh orig)
{
    if (Skipping(l)) { InterlockedIncrement64(&s_aDrawsSkipped); return; }
    orig(l, x, y, z);
}

template <int I> static void    STDMETHODCALLTYPE h_MSetPSO(CL* l, ID3D12PipelineState* p) { DoSetPSO(l, p, o_mSetPSO[I]); }
template <int I> static HRESULT STDMETHODCALLTYPE h_MReset(CL* l, ID3D12CommandAllocator* al, ID3D12PipelineState* p) { return DoReset(l, al, p, o_mReset[I]); }
template <int I> static void    STDMETHODCALLTYPE h_MClear(CL* l, ID3D12PipelineState* p) { DoClearState(l, p, o_mClear[I]); }
template <int I> static HRESULT STDMETHODCALLTYPE h_MClose(CL* l) { return DoClose(l, o_mClose[I]); }
template <int I> static void    STDMETHODCALLTYPE h_MDraw(CL* l, UINT a, UINT b, UINT c, UINT d) { DoDraw(l, a, b, c, d, o_mDraw[I]); }
template <int I> static void    STDMETHODCALLTYPE h_MDrawIdx(CL* l, UINT a, UINT b, UINT c, INT d, UINT e) { DoDrawIdx(l, a, b, c, d, e, o_mDrawIdx[I]); }
template <int I> static void    STDMETHODCALLTYPE h_MExecInd(CL* l, ID3D12CommandSignature* s, UINT n, ID3D12Resource* a, UINT64 ao, ID3D12Resource* c, UINT64 co) { DoExecInd(l, s, n, a, ao, c, co, o_mExecInd[I]); }
template <int I> static void    STDMETHODCALLTYPE h_MDispatch(CL* l, UINT x, UINT y, UINT z) { DoDispatch(l, x, y, z, o_mDispatch[I]); }
template <int I> static void    STDMETHODCALLTYPE h_MMesh(CL* l, UINT x, UINT y, UINT z) { DoMesh(l, x, y, z, o_mMesh[I]); }

static void* const DET_SETPSO[MAX_CL_HOOKS] = { (void*)h_MSetPSO<0>, (void*)h_MSetPSO<1>, (void*)h_MSetPSO<2>, (void*)h_MSetPSO<3>, (void*)h_MSetPSO<4>, (void*)h_MSetPSO<5>, (void*)h_MSetPSO<6>, (void*)h_MSetPSO<7> };
static void* const DET_RESET[MAX_CL_HOOKS] = { (void*)h_MReset<0>, (void*)h_MReset<1>, (void*)h_MReset<2>, (void*)h_MReset<3>, (void*)h_MReset<4>, (void*)h_MReset<5>, (void*)h_MReset<6>, (void*)h_MReset<7> };
static void* const DET_CLEAR[MAX_CL_HOOKS] = { (void*)h_MClear<0>, (void*)h_MClear<1>, (void*)h_MClear<2>, (void*)h_MClear<3>, (void*)h_MClear<4>, (void*)h_MClear<5>, (void*)h_MClear<6>, (void*)h_MClear<7> };
static void* const DET_CLOSE[MAX_CL_HOOKS] = { (void*)h_MClose<0>, (void*)h_MClose<1>, (void*)h_MClose<2>, (void*)h_MClose<3>, (void*)h_MClose<4>, (void*)h_MClose<5>, (void*)h_MClose<6>, (void*)h_MClose<7> };
static void* const DET_DRAW[MAX_CL_HOOKS] = { (void*)h_MDraw<0>, (void*)h_MDraw<1>, (void*)h_MDraw<2>, (void*)h_MDraw<3>, (void*)h_MDraw<4>, (void*)h_MDraw<5>, (void*)h_MDraw<6>, (void*)h_MDraw<7> };
static void* const DET_DRAWIDX[MAX_CL_HOOKS] = { (void*)h_MDrawIdx<0>, (void*)h_MDrawIdx<1>, (void*)h_MDrawIdx<2>, (void*)h_MDrawIdx<3>, (void*)h_MDrawIdx<4>, (void*)h_MDrawIdx<5>, (void*)h_MDrawIdx<6>, (void*)h_MDrawIdx<7> };
static void* const DET_EXECIND[MAX_CL_HOOKS] = { (void*)h_MExecInd<0>, (void*)h_MExecInd<1>, (void*)h_MExecInd<2>, (void*)h_MExecInd<3>, (void*)h_MExecInd<4>, (void*)h_MExecInd<5>, (void*)h_MExecInd<6>, (void*)h_MExecInd<7> };
static void* const DET_DISPATCH[MAX_CL_HOOKS] = { (void*)h_MDispatch<0>, (void*)h_MDispatch<1>, (void*)h_MDispatch<2>, (void*)h_MDispatch<3>, (void*)h_MDispatch<4>, (void*)h_MDispatch<5>, (void*)h_MDispatch<6>, (void*)h_MDispatch<7> };
static void* const DET_MESH[MAX_CL_HOOKS] = { (void*)h_MMesh<0>, (void*)h_MMesh<1>, (void*)h_MMesh<2>, (void*)h_MMesh<3>, (void*)h_MMesh<4>, (void*)h_MMesh<5>, (void*)h_MMesh<6>, (void*)h_MMesh<7> };

static void    STDMETHODCALLTYPE h_LSetPSO(CL* l, ID3D12PipelineState* p) { DoSetPSO(l, p, LO(l).SetPSO); }
static HRESULT STDMETHODCALLTYPE h_LReset(CL* l, ID3D12CommandAllocator* al, ID3D12PipelineState* p) { return DoReset(l, al, p, LO(l).Reset); }
static void    STDMETHODCALLTYPE h_LClearState(CL* l, ID3D12PipelineState* p) { DoClearState(l, p, LO(l).ClearState); }
static HRESULT STDMETHODCALLTYPE h_LClose(CL* l) { return DoClose(l, LO(l).Close); }
static void    STDMETHODCALLTYPE h_LDraw(CL* l, UINT a, UINT b, UINT c, UINT d) { DoDraw(l, a, b, c, d, LO(l).Draw); }
static void    STDMETHODCALLTYPE h_LDrawIdx(CL* l, UINT a, UINT b, UINT c, INT d, UINT e) { DoDrawIdx(l, a, b, c, d, e, LO(l).DrawIdx); }
static void    STDMETHODCALLTYPE h_LExecInd(CL* l, ID3D12CommandSignature* s, UINT n, ID3D12Resource* a, UINT64 ao, ID3D12Resource* c, UINT64 co) { DoExecInd(l, s, n, a, ao, c, co, LO(l).ExecInd); }
static void    STDMETHODCALLTYPE h_LDispatch(CL* l, UINT x, UINT y, UINT z) { DoDispatch(l, x, y, z, LO(l).Dispatch); }
static void    STDMETHODCALLTYPE h_LMesh(CL* l, UINT x, UINT y, UINT z) { DoMesh(l, x, y, z, LO(l).Mesh); }

static HRESULT STDMETHODCALLTYPE h_CCL(ID3D12Device* d, UINT mask, D3D12_COMMAND_LIST_TYPE t, ID3D12CommandAllocator* al,
                                      ID3D12PipelineState* p, REFIID riid, void** pp)
{
    if (!IsProxy(p)) return o_CCL(d, mask, t, al, p, riid, pp);
    AsyncPso* a = static_cast<AsyncPso*>(p);
    ID3D12PipelineState* r = RealOf(p, false);
    if (r) return o_CCL(d, mask, t, al, r, riid, pp);
    if (a->state == 0) AsyncBoost(a);
    HRESULT hr = o_CCL(d, mask, t, al, NULL, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp)
    {
        CL* cl = NULL;
        if (SUCCEEDED(((IUnknown*)*pp)->QueryInterface(IID_PPV_ARGS(&cl))) && cl)
        {
            if (!SkipSet(cl) && a->state != 2)
            {
                r = RealOf(p, true);
                if (r) cl->SetPipelineState(r);
            }
            cl->Release();
        }
    }
    return hr;
}

// True when a command list's function table belongs to a module. Newer D3D12Core (1.619 on) gives a list a table of its
// own on the heap, with the driver's functions in it: from CreateCommandList1 right away, from CreateCommandList after
// the first Reset. Such a table dies with its list and says nothing about the next one.
bool GpListTableShared(void* const* vt)
{
    MEMORY_BASIC_INFORMATION m = {};
    return vt && VirtualQuery(vt, &m, sizeof(m)) && m.State == MEM_COMMIT && m.Type == MEM_IMAGE;
}

template <class PFN>
static bool HookListMethod(void** vt, int idx, void* targets[MAX_CL_HOOKS], PFN origs[MAX_CL_HOOKS], int& count,
                           void* const detours[MAX_CL_HOOKS], void* vtDet, PFN* vtOrigSlot, int& codeHooks, int& vtHooks)
{
    void* target = vt[idx];
    if (!target) return true;
    for (int i = 0; i < count; ++i)
        if (targets[i] == target) return true;   // already code-hooked across vtables
    if (count < MAX_CL_HOOKS)
    {
        if (GpHookCode(target, detours[count], (void**)&origs[count]))
        {
            targets[count] = target;
            ++count;
            ++codeHooks;
            return true;
        }
    }
    if (!vtOrigSlot) return false;   // a list's own table: patching it would only reach this one list
    void* orig = NULL;
    *vtOrigSlot = (PFN)target;
    if (GpPatchSlot(vt, idx, vtDet, &orig)) { ++vtHooks; return true; }
    return false;
}

// Hooks every command list vtable the device hands out (direct, bundle, compute, CreateCommandList1, and what a list
// turns into after a Reset). The lists stay alive until the hooks are in: a table of their own is freed with them, and
// CONTROL Resonant crashed in the driver when that memory was reused before we read it - SetPipelineState went
// unhooked and the first stand-in reached the driver (2026-12-14).
static bool AsyncInstall(ID3D12Device* dev)
{
    static const int MAX_VTS = 12;
    void* vts[MAX_VTS] = {};
    bool mesh[MAX_VTS] = {};
    int nvt = 0;
    std::vector<ID3D12GraphicsCommandList*> lists;
    std::vector<ID3D12CommandAllocator*> allocs;
    struct Free
    {
        std::vector<ID3D12GraphicsCommandList*>& l; std::vector<ID3D12CommandAllocator*>& a;
        ~Free() { for (auto p : l) p->Release(); for (auto p : a) p->Release(); }
    } free_ = { lists, allocs };
    auto addList = [&](ID3D12GraphicsCommandList* l)
    {
        void* vt = *(void**)l;
        for (int i = 0; i < nvt; ++i) if (vts[i] == vt) return;
        if (nvt < MAX_VTS)
        {
            ID3D12GraphicsCommandList6* l6 = NULL;
            if (SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l6)))) { mesh[nvt] = true; l6->Release(); }
            vts[nvt++] = vt;
        }
    };
    D3D12_COMMAND_LIST_TYPE types[3] = { D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_BUNDLE, D3D12_COMMAND_LIST_TYPE_COMPUTE };
    ID3D12GraphicsCommandList* plain[3] = {};
    ID3D12CommandAllocator* plainAl[3] = {};
    for (int i = 0; i < 3; ++i)
    {
        ID3D12CommandAllocator* al = NULL; ID3D12GraphicsCommandList* l = NULL;
        if (SUCCEEDED(dev->CreateCommandAllocator(types[i], IID_PPV_ARGS(&al))) && al)
        {
            allocs.push_back(al);
            if (SUCCEEDED(dev->CreateCommandList(0, types[i], al, NULL, IID_PPV_ARGS(&l))) && l)
            {
                lists.push_back(l);
                addList(l);
                if (SUCCEEDED(l->Close())) { plain[i] = l; plainAl[i] = al; }
            }
        }
    }
    ID3D12Device4* dev4 = NULL;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev4))) && dev4)
    {
        for (auto t : types)
        {
            ID3D12GraphicsCommandList* l = NULL;
            if (SUCCEEDED(dev4->CreateCommandList1(0, t, D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(&l))) && l)
            {
                lists.push_back(l);
                addList(l);
            }
        }
        dev4->Release();
    }
    if (!nvt) { PLOG("SHADERS: couldn't make a command list - stand-ins stay off"); return false; }
    int codeHooks = 0, vtHooks = 0, own = 0, hookedVts = 0;
    auto hookVt = [&](int i) -> bool
    {
        void** vt = (void**)vts[i];
        const bool inModule = GpListTableShared(vt);
        ListOrig* o = NULL;
        if (inModule)
        {
            if (s_nlo >= MAX_CL_HOOKS) return false;
            o = &s_lo[s_nlo];
            o->vt = vt;
            InterlockedIncrement(&s_nlo);
        }
        else ++own;
        bool ok = true;
        ok &= HookListMethod(vt, VT_L_Close, s_tClose, o_mClose, s_nClose, DET_CLOSE, (void*)h_LClose, o ? &o->Close : NULL, codeHooks, vtHooks);
        ok &= HookListMethod(vt, VT_L_Reset, s_tReset, o_mReset, s_nReset, DET_RESET, (void*)h_LReset, o ? &o->Reset : NULL, codeHooks, vtHooks);
        ok &= HookListMethod(vt, VT_L_ClearState, s_tClear, o_mClear, s_nClear, DET_CLEAR, (void*)h_LClearState, o ? &o->ClearState : NULL, codeHooks, vtHooks);
        ok &= HookListMethod(vt, VT_L_DrawInstanced, s_tDraw, o_mDraw, s_nDraw, DET_DRAW, (void*)h_LDraw, o ? &o->Draw : NULL, codeHooks, vtHooks);
        ok &= HookListMethod(vt, VT_L_DrawIndexedInstanced, s_tDrawIdx, o_mDrawIdx, s_nDrawIdx, DET_DRAWIDX, (void*)h_LDrawIdx, o ? &o->DrawIdx : NULL, codeHooks, vtHooks);
        ok &= HookListMethod(vt, VT_L_SetPipelineState, s_tSetPSO, o_mSetPSO, s_nSetPSO, DET_SETPSO, (void*)h_LSetPSO, o ? &o->SetPSO : NULL, codeHooks, vtHooks);
        ok &= HookListMethod(vt, VT_L_ExecuteIndirect, s_tExecInd, o_mExecInd, s_nExecInd, DET_EXECIND, (void*)h_LExecInd, o ? &o->ExecInd : NULL, codeHooks, vtHooks);
        if (mesh[i])
            ok &= HookListMethod(vt, VT_L_DispatchMesh, s_tMesh, o_mMesh, s_nMesh, DET_MESH, (void*)h_LMesh, o ? &o->Mesh : NULL, codeHooks, vtHooks);
        if (s_asyncCompute)
            ok &= HookListMethod(vt, VT_L_Dispatch, s_tDispatch, o_mDispatch, s_nDispatch, DET_DISPATCH, (void*)h_LDispatch, o ? &o->Dispatch : NULL, codeHooks, vtHooks);
        return ok;
    };
    for (; hookedVts < nvt; ++hookedVts)
        if (!hookVt(hookedVts)) { PLOG("SHADERS: couldn't hook the command lists - stand-ins stay off"); return false; }
    // a plain list can change its table on the first Reset: the functions it has from then on must be hooked too
    for (int i = 0; i < 3; ++i)
        if (plain[i] && SUCCEEDED(plainAl[i]->Reset()) && SUCCEEDED(plain[i]->Reset(plainAl[i], NULL)))
        {
            addList(plain[i]);
            plain[i]->Close();
        }
    for (; hookedVts < nvt; ++hookedVts)
        if (!hookVt(hookedVts)) { PLOG("SHADERS: couldn't hook the command lists - stand-ins stay off"); return false; }
    void* cclTarget = (*(void***)dev)[VT_CreateCommandList];
    bool cclCode = GpHookCode(cclTarget, (void*)h_CCL, (void**)&o_CCL);
    if (cclCode) { ++codeHooks; }
    else
    {
        void* dorig = NULL;
        o_CCL = (PFN_CCL)cclTarget;
        if (!GpPatchSlot(*(void***)dev, VT_CreateCommandList, (void*)h_CCL, &dorig)) return false;
        ++vtHooks;
    }
    char ownText[96] = "";
    if (own) _snprintf_s(ownText, _TRUNCATE, " | this D3D12 gives each list its own function table (%d looked at)", own);
    PLOG("SHADERS: stand-in pipelines ON%s - %d command list type%s hooked (%d code, %d vtable), %d compile threads%s",
         s_asyncCompute ? " (compute too)" : "", nvt - own, nvt - own == 1 ? "" : "s", codeHooks, vtHooks, s_asyncThreads, ownText);
    return true;
}


// ----------------------------------------------------------------------------
// The scout ([Shaders] Scout = 1) - GLIDEPATH 0.4, research
// ----------------------------------------------------------------------------
//  How early is a shader's code in the game's memory, compared with when the
//  game first asks Direct3D for a pipeline that uses it? A background thread
//  scans the game's private memory for shader containers ("DXBC" + checksum)
//  and writes each one's first sighting to glidepath_scout.txt; every first
//  pipeline request is written there too, with its shaders. The lead time
//  between the two says whether pipelines could be built ahead of the game
//  (with Unreal's r.CreateShadersOnLoad = 1 shaders are made when a level
//  loads, not at first use).
//    S <seconds> <digest> <bytes> <type>          a shader seen in memory
//    P <seconds> <c|g> <digest> [<digest> ...]    a pipeline first asked for
#ifdef GP_DEV
static int s_scout = 0;
static FILE* s_scoutFile;
static SRWLOCK s_scoutLock = SRWLOCK_INIT;
static std::unordered_set<std::string> s_scoutSeen;
static LONGLONG s_scoutT0;
static double ScoutSecs() { LARGE_INTEGER n; QueryPerformanceCounter(&n); return (n.QuadPart - s_scoutT0) / (double)s_freq; }
#endif
static void Hex(const char* d, char out[33]) { for (int i = 0; i < 16; ++i) sprintf_s(out + i * 2, 3, "%02x", (unsigned char)d[i]); }

struct ScoutHit { BYTE digest[16]; UINT32 size; int type; const BYTE* p; const BYTE* lo; const BYTE* hi; UINT64 addr; };
static const UINT32 CC_SHEX = 0x58454853, CC_SHDR = 0x52444853, CC_DXIL = 0x4C495844;
// One region, read under SEH (the game may free it mid-scan). POD only in here.
// "DXBC" is looked for 16 positions at a time (SSE2): a 13 GB game was 50 s a pass with
// memchr on one thread, too slow to stay ahead of the game (Khazan, 2026-12-01).
static inline bool ScoutCheck(const BYTE* q, const BYTE* start, const BYTE* end, ScoutHit* hits, int& got, int maxHits)
{
    if (q + 36 > end) return false;
    UINT32 one = *(const UINT32*)(q + 20), size = *(const UINT32*)(q + 24), chunks = *(const UINT32*)(q + 28);
    static const BYTE zero[16] = {};
    if (!(one == 1 && size >= 64 && size <= (8u << 20) && chunks >= 1 && chunks <= 32 &&
          memcmp(q + 4, zero, 16) != 0 && 32 + chunks * 4 <= size)) return false;
    // type 99: the header is a shader's but the rest can't be checked here - a compressed copy
    // (LZ4 keeps the first bytes as they are), or one running past this run of pages
    int type = 99;
    if (q + size <= end)
        for (UINT32 c = 0; c < chunks; ++c)
        {
            UINT32 off = *(const UINT32*)(q + 32 + c * 4);
            if (off > size - 12) break;   // not off + 12 > size: that wraps for offsets near 4 GB and reads 4 GB past the copy (Witcher 3 crash, 2026-12-08)
            UINT32 cc = *(const UINT32*)(q + off);
            if (cc == CC_SHEX || cc == CC_SHDR || cc == CC_DXIL) { UINT32 t = *(const UINT32*)(q + off + 8) >> 16; if (t <= 16) type = (int)t; break; }
        }
    if (got >= maxHits) return false;
    memcpy(hits[got].digest, q + 4, 16); hits[got].size = size; hits[got].type = type; hits[got].p = q; hits[got].lo = start; hits[got].hi = end; hits[got].addr = (UINT64)(UINT_PTR)q; ++got;
    return true;
}
static int ScoutRegion(const BYTE* p, SIZE_T n, ScoutHit* hits, int maxHits)
{
    int got = 0;
    __try
    {
        const BYTE* end = p + n;
        const BYTE* q = p;
        const __m128i cD = _mm_set1_epi8(0x44), cX = _mm_set1_epi8(0x58), cB = _mm_set1_epi8(0x42), cC = _mm_set1_epi8(0x43);
        for (; q + 19 <= end; q += 16)
        {
            __m128i m = _mm_and_si128(
                _mm_and_si128(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)q), cD), _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(q + 1)), cX)),
                _mm_and_si128(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(q + 2)), cB), _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(q + 3)), cC)));
            unsigned mask = (unsigned)_mm_movemask_epi8(m);
            while (mask)
            {
                unsigned long i; _BitScanForward(&i, mask); mask &= mask - 1;
                ScoutCheck(q + i, p, end, hits, got, maxHits);
            }
        }
        for (; q + 4 <= end; ++q)
            if (q[0] == 0x44 && q[1] == 0x58 && q[2] == 0x42 && q[3] == 0x43) ScoutCheck(q, p, end, hits, got, maxHits);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return got;
}

static std::vector<BYTE> s_recipeBuf;

#ifdef GP_DEV   // GLIDEPATH 0.8.1: the scout's own log ([Shaders] Scout) is a research tool; the search above serves the build-ahead
static DWORD WINAPI ScoutThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"Glidepath shader scout");
    if (s_loaded) WaitForSingleObject(s_loaded, INFINITE);   // wait so s_fileBuf's range is settled
    static ScoutHit hits[65536];
    for (int pass = 1;; ++pass)
    {
        LARGE_INTEGER a; QueryPerformanceCounter(&a);
        const BYTE* file0 = NULL; const BYTE* file1 = NULL;
        AcquireSRWLockShared(&s_lock);
        if (!s_fileBuf.empty()) { file0 = s_fileBuf.data(); file1 = file0 + s_fileBuf.size(); }
        ReleaseSRWLockShared(&s_lock);
        const BYTE* rec0 = s_recipeBuf.empty() ? NULL : s_recipeBuf.data();
        const BYTE* rec1 = rec0 ? rec0 + s_recipeBuf.size() : NULL;
        SIZE_T scanned = 0; int fresh = 0;
        MEMORY_BASIC_INFORMATION mbi;
        for (BYTE* p = NULL; VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi); p = (BYTE*)mbi.BaseAddress + mbi.RegionSize)
        {
            if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE || (mbi.Protect & 0xFF) != PAGE_READWRITE || (mbi.Protect & PAGE_GUARD)) continue;
            const BYTE* r0 = (const BYTE*)mbi.BaseAddress; const BYTE* r1 = r0 + mbi.RegionSize;
            if (file0 && r0 < file1 && r1 > file0) continue;   // skip Glidepath's own glidepath_pipelines.bin
            if (rec0 && r0 < rec1 && r1 > rec0) continue;      // skip Glidepath's own glidepath_recipes.bin
            int n = ScoutRegion(r0, mbi.RegionSize, hits, 65536);
            scanned += mbi.RegionSize;
            if (!n) continue;
            double t = ScoutSecs();
            AcquireSRWLockExclusive(&s_scoutLock);
            for (int i = 0; i < n; ++i)
                if (s_scoutSeen.insert(std::string((const char*)hits[i].digest, 16)).second)
                {
                    char hx[33]; Hex((const char*)hits[i].digest, hx);
                    fprintf(s_scoutFile, "S %.2f %s %u %d\n", t, hx, hits[i].size, hits[i].type);
                    ++fresh;
                }
            ReleaseSRWLockExclusive(&s_scoutLock);
        }
        LARGE_INTEGER b; QueryPerformanceCounter(&b);
        double ms = (b.QuadPart - a.QuadPart) * 1000.0 / s_freq;
        AcquireSRWLockExclusive(&s_scoutLock);
        fprintf(s_scoutFile, "# pass %d at %.1f s: %.0f MB scanned in %.0f ms, %d new shaders (%zu in all)\n", pass, ScoutSecs(), scanned / 1048576.0, ms, fresh, s_scoutSeen.size());
        fflush(s_scoutFile);
        size_t all = s_scoutSeen.size();
        ReleaseSRWLockExclusive(&s_scoutLock);
        if (pass <= 3 || pass % 20 == 0)
            PLOG("SCOUT: pass %d - %.0f MB scanned in %.0f ms, %zu shaders seen in memory so far", pass, scanned / 1048576.0, ms, all);
        Sleep(ms > 1000 ? 1000 : 1500);
    }
}

static void ScoutPipeline(const std::string& key, const std::vector<ShaderRef>& shaders)
{
    if (!s_scoutFile) return;
    bool compute = false;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4];
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS && len >= 20 && *(const UINT32*)&key[q + 8 + 16]) compute = true;
        q += 8 + len;
    }
    double t = ScoutSecs();
    AcquireSRWLockExclusive(&s_scoutLock);
    fprintf(s_scoutFile, "P %.2f %c", t, compute ? 'c' : 'g');
    for (auto& s : shaders) { char hx[33]; Hex(s.digest.data(), hx); fprintf(s_scoutFile, " %s", hx); }
    fputc('\n', s_scoutFile);
    ReleaseSRWLockExclusive(&s_scoutLock);
}

static void ScoutInit(const char* ini, const char* dir)
{
    s_scout = GetPrivateProfileIntA("Shaders", "Scout", 0, ini) ? 1 : 0;
    if (!s_scout) return;
    char path[MAX_PATH]; _snprintf_s(path, sizeof(path), _TRUNCATE, "%sglidepath_scout.txt", dir);
    if (fopen_s(&s_scoutFile, path, "w") || !s_scoutFile) { s_scout = 0; return; }
    LARGE_INTEGER n; QueryPerformanceCounter(&n); s_scoutT0 = n.QuadPart;
    fprintf(s_scoutFile, "# Glidepath shader scout: S <s> <digest> <bytes> <type 0 pixel 1 vertex 2 geometry 3 hull 4 domain 5 compute> | P <s> <c|g> <digests>\n");
    PLOG("SCOUT: on - shader code seen in memory and first pipeline requests go to glidepath_scout.txt");
    HANDLE t = CreateThread(NULL, 0, ScoutThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}
#endif

// ----------------------------------------------------------------------------
// Building ahead of the game ([Shaders] Ahead = 1) - GLIDEPATH 0.5
// ----------------------------------------------------------------------------
//  The cold-boot fix. Direct3D 12 only shows a shader's code when the game
//  asks for a whole pipeline, which is why a first playthrough hitches - but
//  the engine has the code in memory well before that (the scout, Khazan
//  2026-12-01: every pipeline's shaders were there 2 s to minutes ahead).
//  glidepath_recipes.bin lists pipelines without any shader code: each one's
//  settings, the hashes of its shaders, its root signature (a recording with
//  the shaders taken out - tools/make_recipes.py - so it can ship with a
//  release). The game's memory is scanned for the shaders the recipes still
//  need; each one found is copied, and a recipe whose shaders are all there is
//  built on background threads and held. When the game asks, it is ready -
//  compute pipelines too, with nothing skipped. The scan stops once every
//  shader the recipes name has been found.
struct Recipe { std::string key; LONG missing; UINT32 seconds; bool compute; bool guess; };
static int s_ahead = 0, s_aheadThreads = 0, s_aheadScanThreads = 8, s_aheadStopAt = 0;
static std::vector<Recipe> s_recipes;
static std::unordered_map<std::string, std::vector<int>> s_aheadWants;      // digest -> recipes waiting for it (s_aheadLock)
static std::unordered_map<std::string, UINT32> s_aheadSize;                 // digest -> the size the recipe names
static std::unordered_map<std::string, std::vector<BYTE>> s_aheadShader;    // digest -> the code, copied from the game's memory
static std::unordered_map<UINT64, Blob> s_aheadRs;                          // root signatures (into s_recipeBuf)
static SRWLOCK s_aheadLock = SRWLOCK_INIT;
static SRWLOCK s_abLock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_abCv = CONDITION_VARIABLE_INIT;
static std::deque<int> s_abQueue;                                           // recipes ready to build
static std::vector<int> s_guessQueue;                                       // guessed compute pipelines: taken newest first, after the recipes
static volatile LONG s_aheadFound, s_aheadBuilt, s_aheadHad, s_aheadFailed, s_aheadReady, s_aheadScanning, s_aheadPasses, s_aheadBad;
static std::unordered_map<std::string, UINT32> s_aheadCrc;                  // digest -> CRC-32 of the whole shader ('H' records)
static LONGLONG s_aheadT0;
static volatile LONG s_aheadLate, s_aheadUnpacked;
static int s_aheadDump; static char s_aheadDumpPath[MAX_PATH];
// Compute pipelines nobody recorded ([Shaders] AheadCompute). In Khazan every compute
// pipeline is { node mask 1, root signature, shader }, and the root signature follows from
// the number of constant buffers the shader declares - 181 of 181 recorded ones, 9 root
// signatures for 0 to 8 buffers (tools/compute_layouts.py, 2026-12-01). The recipe file
// carries that table ('L' records). Every verified compute shader found in memory that no
// recipe names gets its pipeline built ahead the same way; a wrong guess is a pipeline
// the game never asks for.
static int s_aheadCompute = 1;
static int s_aheadWant = 0;               // [Shaders] Ahead = 1 (even without a recipe file)
static int s_aheadLiveOnly = 0;           // 1 when running live recipe-less compute build-ahead
static volatile LONG s_liveStarted = 0;
struct ComputeLayout { std::string prefix; std::string suffix; int hits = 0; bool ready = false; bool conflict = false; bool locked = false; };
struct PendingGuess { std::string dg; std::vector<BYTE> code; UINT64 shape = 0; };
// GLIDEPATH 0.6.9: compute layouts by resource 'shape' (ShaderStageAndCbs). Each shape keeps
// templates with their hit counts; the most-seen one is used once it has two hits and no other
// has more than a quarter of that (plugin shaders with their own root signatures land in
// Unreal's shapes now and then - 17 of 24,804 in Wukong).
// GLIDEPATH 0.8.0: it kept four templates and compared the best with all the others together.
// Wukong's upscaler makes its pipelines first, each with a root signature of its own: six of
// them in one shape and seven in another filled the four places before the engine's own layout
// came (200 pipelines of it), so those two shapes never got a layout and 789 of the file's
// shaders waited for their exact bindings - five were compiled on the RHI thread in play
// (2026-12-14, 13-15 ms each). Now SHAPE_CANDS places, a new template takes the place of a
// one-off when they are full, and the best is compared with the next best.
static const size_t SHAPE_CANDS = 16;
struct ShapeCand { std::string prefix, suffix; int hits = 0; };
struct ShapeLayout { std::vector<ShapeCand> c; int total = 0; bool ready = false; };
static std::unordered_map<UINT64, ShapeLayout> s_shapeLayouts;                  // (s_aheadLock)
static int s_liveShapeLayouts = 0, s_liveShapeConfirmed = 0, s_liveShapeOutliers = 0, s_liveShapeTotalHits = 0;
static volatile LONG s_guessByShape = 0;
static const ShapeCand* ShapeBest(const ShapeLayout& sl)
{
    const ShapeCand* b = NULL;
    for (auto& c : sl.c) if (!b || c.hits > b->hits) b = &c;
    return b;
}
static ComputeLayout s_layouts[65];
static bool s_layoutHave[65];
static std::unordered_map<UINT64, ComputeLayout> s_bindLayouts;                 // DXIL PSV0 resource-binding hash -> layout (s_aheadLock)
static std::unordered_map<UINT64, std::vector<PendingGuess>> s_bindWait;        // DXIL shaders waiting for their binding layout (s_aheadLock)
static size_t s_bindWaitBytes = 0;
static const size_t BIND_LAYOUT_MAX = 4096;
static const size_t BIND_WAIT_MAX_BYTES = 64 * 1024 * 1024;
static int s_liveLayouts = 0, s_liveConfirmed = 0, s_liveConflicts = 0, s_liveTotalHits = 0;
static int s_liveBindLayouts = 0, s_liveBindConfirmed = 0, s_liveBindConflicts = 0, s_liveBindTotalHits = 0;
static std::unordered_set<std::string> s_liveLearnSeen;  // CS digests already used for layout learning (s_aheadLock)
static std::unordered_set<std::string> s_guessSeen;      // digests looked at already (s_aheadLock)
static std::unordered_set<std::string> s_guessKeys;      // pipeline keys built by guess (s_aheadLock)
static volatile LONG s_guessShaders, s_guessBuilt, s_guessHad, s_guessFailed, s_guessUsed, s_guessNoLayout, s_guessUnpacked;
static const size_t GUESS_MAX = 30000;
// GLIDEPATH 0.6.9: [Shaders] AheadComputeFile - compute shaders listed in a local file ("GPCS", a count, then
// size + DXBC container each) are queued like shaders found in memory, from the start of live build-ahead.
// For an engine that keeps in-play compute shaders packed until the moment of use, where the memory scan
// can't see them in time (Wukong 2026-12-06: 67-77 compute pipelines made in play, none found ahead).
struct FileCs { UINT32 off, len; };
static char s_csFilePath[MAX_PATH] = "";
static const BYTE* s_csFile = NULL;   // a read-only view of the file: the memory scan reads only private read-write memory, so it never finds these
static std::vector<FileCs> s_csFileEnt;
static std::vector<UINT8> s_csFileDone;                                         // (s_aheadLock)
static std::unordered_map<UINT64, std::vector<UINT32>> s_csFileByShape, s_csFileByBind;   // waiting for a layout (s_aheadLock)
static volatile LONG s_csFileQueued, s_csFileWaiting, s_csFileSkipped, s_csFileLoaded;
static double AheadSecs() { LARGE_INTEGER n; QueryPerformanceCounter(&n); return (n.QuadPart - s_aheadT0) / (double)s_freq; }
static UINT32 Crc32(const BYTE* p, size_t n)
{
    static UINT32 table[256]; static volatile LONG made;
    if (!made)
    {
        for (UINT32 i = 0; i < 256; ++i) { UINT32 c = i; for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1; table[i] = c; }
        InterlockedExchange(&made, 1);
    }
    UINT32 c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
static volatile LONG64 s_aheadScannedMB;

static bool AheadShaderBytes(const std::string& digest, Blob& out)
{
    AcquireSRWLockShared(&s_aheadLock);
    auto it = s_aheadShader.find(digest);
    bool ok = it != s_aheadShader.end();
    if (ok) out = { it->second.data(), (UINT32)it->second.size() };   // never erased or resized once in
    ReleaseSRWLockShared(&s_aheadLock);
    return ok;
}
static bool AheadRsBytes(UINT64 h, Blob& out)
{
    auto it = s_aheadRs.find(h);   // filled once at load, read-only after
    if (it == s_aheadRs.end()) return false;
    out = it->second; return true;
}

// An LZ4 block decoded into exactly dstSize bytes, reading at most maxIn; false if it isn't one.
// Under SEH: the source is the game's memory. Unreal 4 keeps a shader's code LZ4-compressed
// from when its level loads until the shader is first used - for the compute shaders it
// makes at the last moment, that compressed copy is the only one in memory ahead of time
// (Khazan, 2026-12-01: found by their headers, which LZ4 leaves as they are, but not usable).
static bool Lz4Decode(const BYTE* s, size_t maxIn, BYTE* dst, size_t dstSize)
{
    __try
    {
        const BYTE* se = s + maxIn; BYTE* d = dst; BYTE* de = dst + dstSize;
        for (;;)
        {
            if (s >= se) return false;
            unsigned token = *s++;
            size_t lit = token >> 4;
            if (lit == 15) { unsigned b; do { if (s >= se) return false; b = *s++; lit += b; } while (b == 255); }
            if (lit > (size_t)(de - d) || lit > (size_t)(se - s)) return false;
            memcpy(d, s, lit); d += lit; s += lit;
            if (d == de) return true;                       // the last sequence is literals only
            if (se - s < 2) return false;
            size_t off = s[0] | ((size_t)s[1] << 8); s += 2;
            if (!off || off > (size_t)(d - dst)) return false;
            size_t len = token & 15;
            if (len == 15) { unsigned b; do { if (s >= se) return false; b = *s++; len += b; } while (b == 255); }
            len += 4;
            if (len > (size_t)(de - d)) return false;
            const BYTE* m = d - off;
            for (size_t i = 0; i < len; ++i) d[i] = m[i];   // may overlap
            d += len;
            if (d == de) return true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The same decoder for Unreal's compressed shader code as it really is (Khazan dump,
// 2026-12-01): the block holds the engine's own header for the shader (its resource table:
// 24 zero bytes when empty, compressed to "1F 00 01 00 04") and then the shader, whose first
// bytes are the literal run found by the scan. Decoding starts at `start`, some bytes before
// that run; `litRun` is where the run's bytes are. *lead = how many bytes come out before
// the shader; true once lead + size bytes are out. The shader's later matches reach back
// into the engine's header, so a wrong start gives wrong bytes - the caller checks the CRC.
static bool Lz4Extract(const BYTE* start, const BYTE* litRun, size_t maxIn, BYTE* work, size_t workCap, size_t size, size_t* lead)
{
    __try
    {
        const BYTE* s = start; const BYTE* se = start + maxIn; BYTE* d = work;
        bool found = false; size_t need = workCap;
        for (;;)
        {
            if (s >= se) return false;
            unsigned token = *s++;
            size_t lit = token >> 4;
            if (lit == 15) { unsigned b; do { if (s >= se) return false; b = *s++; lit += b; } while (b == 255); }
            if (!found)
            {
                if (s <= litRun && litRun < s + lit)         // this literal run holds the shader's header
                { found = true; *lead = (size_t)(d - work) + (size_t)(litRun - s); need = *lead + size; if (need > workCap) return false; }
                else if (s > litRun) return false;           // this start doesn't put a literal run there
            }
            if (lit > (size_t)(se - s)) return false;
            size_t room = need - (size_t)(d - work);
            if (lit >= room) { if (!found) return false; memcpy(d, s, room); return true; }
            memcpy(d, s, lit); d += lit; s += lit;
            if (se - s < 2) return false;
            size_t off = s[0] | ((size_t)s[1] << 8); s += 2;
            if (!off || off > (size_t)(d - work)) return false;
            size_t len = token & 15;
            if (len == 15) { unsigned b; do { if (s >= se) return false; b = *s++; len += b; } while (b == 255); }
            len += 4;
            room = need - (size_t)(d - work);
            bool last = len >= room;
            if (last) { if (!found) return false; len = room; }
            const BYTE* m = d - off;
            for (size_t i = 0; i < len; ++i) d[i] = m[i];
            d += len;
            if (last) return true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// The DXBC container's own checksum: a modified MD5 over everything after the first 20
// bytes, stored at offset 4 (checked against 600 of Khazan's shaders, tools/dxbc_checksum.py).
// It lets a shader found in memory be verified when no recipe names it.
static void Md5Block(UINT32 st[4], const BYTE* blk)
{
    static const BYTE S[64] = { 7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22, 5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
                                4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23, 6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21 };
    static UINT32 K[64]; static volatile LONG made;
    if (!made)
    {
        for (int i = 0; i < 64; ++i) { double v = sin((double)(i + 1)); if (v < 0) v = -v; K[i] = (UINT32)(UINT64)(v * 4294967296.0); }
        InterlockedExchange(&made, 1);
    }
    UINT32 m[16]; memcpy(m, blk, 64);
    UINT32 a = st[0], b = st[1], c = st[2], d = st[3];
    for (int i = 0; i < 64; ++i)
    {
        UINT32 f; int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
        else { f = c ^ (b | ~d); g = (7 * i) & 15; }
        f = f + a + K[i] + m[g];
        a = d; d = c; c = b;
        b = b + ((f << S[i]) | (f >> (32 - S[i])));
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}
static bool DxbcChecksumOk(const BYTE* code, size_t size)
{
    if (size < 32 || memcmp(code, "DXBC", 4) != 0) return false;
    const BYTE* data = code + 20; size_t n = size - 20;
    UINT32 bits = (UINT32)(n * 8), bits2 = (bits >> 2) | 1;
    UINT32 st[4] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u };
    size_t full = n - (n & 63);
    for (size_t i = 0; i < full; i += 64) Md5Block(st, data + i);
    size_t last = n - full; BYTE blk[64] = {};
    if (last >= 56)
    {
        memcpy(blk, data + full, last); blk[last] = 0x80;
        Md5Block(st, blk);
        memset(blk, 0, 64); memcpy(blk, &bits, 4); memcpy(blk + 60, &bits2, 4);
        Md5Block(st, blk);
    }
    else
    {
        memcpy(blk, &bits, 4); memcpy(blk + 4, data + full, last); blk[4 + last] = 0x80; memcpy(blk + 60, &bits2, 4);
        Md5Block(st, blk);
    }
    return memcmp(st, code + 4, 16) == 0;
}
// From a verified shader's code: its stage (5 = compute) and how many constant buffers it
// declares (highest register + 1). Unreal strips the reflection data, so the declarations
// at the start of the code are read. -1 if the code can't be followed.
static int ShaderStageAndCbs(const BYTE* code, size_t size, int* cbs, UINT64* bindHash = NULL, UINT64* shapeKey = NULL)
{
    if (bindHash) *bindHash = 0;
    if (shapeKey) *shapeKey = 0;
    if (!code || size < 32 || memcmp(code, "DXBC", 4) != 0) return -1;
    UINT32 chunks = *(const UINT32*)(code + 28);
    for (UINT32 c = 0; c < chunks && 32 + c * 4 + 4 <= size; ++c)
    {
        UINT32 off = *(const UINT32*)(code + 32 + c * 4);
        if (off + 16 > size) return -1;
        UINT32 cc = *(const UINT32*)(code + off);
        if (cc != CC_SHEX && cc != CC_SHDR) continue;
        const UINT32* t = (const UINT32*)(code + off + 8);
        UINT32 n = t[1];
        if ((size_t)off + 8 + (size_t)n * 4 > size || n < 2) return -1;
        int stage = (int)(t[0] >> 16), top = 0;
        for (UINT32 i = 2; i < n; )
        {
            UINT32 op = t[i] & 0x7FF, len = op == 0x35 ? (i + 1 < n ? t[i + 1] : 0) : (t[i] >> 24) & 0x7F;
            if (!len || i + len > n) break;
            if (op == 0x59)                                   // dcl_constantbuffer
            {
                UINT32 j = i + 1;
                if (t[i] & 0x80000000u) { while (j < n && (t[j] & 0x80000000u)) ++j; ++j; }
                if (j < n && (t[j] & 0x80000000u)) { ++j; while (j < n && (t[j] & 0x80000000u)) ++j; ++j; } else ++j;
                if (j < n && (int)t[j] + 1 > top && t[j] < 64) top = (int)t[j] + 1;
            }
            i += len;
        }
        *cbs = top;
        return stage;
    }
    // DXIL (shader model 6): the stage from the DXIL part's program header (same layout as
    // SHEX's version token), the constant buffers and full sorted resource-binding signature
    // from the PSV0 part's resource table (FF7 Rebirth: cb count alone conflicts on 10/11
    // buckets, while sorted PSV0 (type, space, lower, upper) has 0 conflicts across all 17,744
    // compute pipelines).
    // GLIDEPATH 0.6.9: plus a coarser 'shape' key - which kinds of resource the shader uses in
    // space 0 (textures/buffers, samplers, GPU-written), its highest constant buffer + 1, and
    // which kinds it uses in every other space. Unreal builds a compute root signature from
    // exactly that (a 64-slot SRV table if any, a 16-slot sampler table if any, a 16-slot UAV
    // table if any, one root CBV per buffer): in Wukong 24,787 of 24,804 recorded compute
    // pipelines follow it with 41 keys (the exact bindings need 779), Galactic Racer 9,852 of
    // 9,869, Cronos 6,990 of 7,007 - the rest are plugin shaders (upscaler/denoiser) with
    // root signatures of their own (2026-12-06, scratchpad dxil_rule2.py).
    int stage = -1, top = -1;
    UINT64 bhash = 0, shape = 0;
    for (UINT32 c = 0; c < chunks && 32 + c * 4 + 4 <= size; ++c)
    {
        UINT32 off = *(const UINT32*)(code + 32 + c * 4);
        if ((size_t)off + 12 > size) return -1;
        UINT32 cc = *(const UINT32*)(code + off), len = *(const UINT32*)(code + off + 4);
        if ((size_t)off + 8 + len > size) return -1;
        const BYTE* d = code + off + 8;
        if (cc == CC_DXIL && len >= 4) stage = (int)(*(const UINT32*)d >> 16);
        else if (cc == 0x30565350 && len >= 8)                 // 'PSV0'
        {
            UINT32 rs = *(const UINT32*)d;
            size_t p = 4 + (size_t)rs;
            if (p + 4 > len) return -1;
            UINT32 count = *(const UINT32*)(d + p); p += 4;
            top = 0;
            if (count)
            {
                if (p + 4 > len) return -1;
                UINT32 es = *(const UINT32*)(d + p); p += 4;
                if (es < 16 || p + (size_t)count * es > len) return -1;
                struct BindRec { UINT32 v[4]; };
                std::vector<BindRec> recs;
                if (bindHash && count <= 1024) recs.reserve(count);
                UINT32 kinds0 = 0, top0 = 0;                                       // space 0: 1 SRV, 2 sampler, 4 UAV
                std::vector<UINT64> other;                                         // (space << 8 | kind) elsewhere
                for (UINT32 i = 0; i < count; ++i)
                {
                    const UINT32* e = (const UINT32*)(d + p + (size_t)i * es);   // type, space, lower, upper
                    if (bindHash && count <= 1024) recs.push_back({ { e[0], e[1], e[2], e[3] } });
                    UINT32 kind = e[0] == 1 ? 2 : (e[0] >= 3 && e[0] <= 5) ? 1 : (e[0] >= 6 && e[0] <= 9) ? 4 : e[0] == 2 ? 8 : 0;
                    if (kind && kind != 8)
                    {
                        if (e[1] == 0) kinds0 |= kind;
                        else if (other.size() < 64) other.push_back(((UINT64)e[1] << 8) | kind);
                    }
                    if (e[0] != 2) continue;                                       // CBV
                    UINT32 hi = e[3] == 0xFFFFFFFFu ? e[2] : e[3];
                    if (hi < 64 && (int)hi + 1 > top) top = (int)hi + 1;
                    if (e[1] != 0) { if (other.size() < 64) other.push_back(((UINT64)e[1] << 8) | 8); }
                    else if (hi < 64 && hi + 1 > top0) top0 = hi + 1;
                }
                if (shapeKey)
                {
                    std::sort(other.begin(), other.end());
                    other.erase(std::unique(other.begin(), other.end()), other.end());
                    other.push_back(((UINT64)kinds0 << 32) | top0 | (1ull << 40));
                    shape = Fnv(other.data(), other.size() * sizeof(UINT64)) | 1ull;
                }
                if (bindHash && count <= 1024)
                {
                    std::sort(recs.begin(), recs.end(), [](const BindRec& a, const BindRec& b) {
                        for (int k = 0; k < 4; ++k) if (a.v[k] != b.v[k]) return a.v[k] < b.v[k];
                        return false;
                    });
                    bhash = Fnv(recs.data(), recs.size() * sizeof(BindRec)) | 1ull;
                }
            }
            else if (bindHash)
            {
                bhash = Fnv("PSV0", 4) | 1ull;
            }
            if (!count && shapeKey)
            {
                UINT64 none = 1ull << 40;
                shape = Fnv(&none, sizeof(none)) | 1ull;
            }
        }
    }
    if (stage < 0 || top < 0) return -1;
    *cbs = top;
    if (bindHash) *bindHash = bhash;
    if (shapeKey) *shapeKey = shape;
    return stage;
}

static SRWLOCK s_triedLock = SRWLOCK_INIT;
static std::unordered_set<UINT64> s_tried;   // (address ^ digest) already tried and failed: not again every pass

// The processors this process may run on - fewer than the machine's when [Advanced] CacheCores
// keeps the game on one die. Thread counts come from this: 30 compile threads plus 30 build
// threads on 16 processors held up Stellar Blade's startup for 60 s (2026-12-02).
static DWORD UsableProcessors(DWORD all)
{
    DWORD_PTR proc = 0, sys = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) || !proc) return all;
    DWORD n = 0; for (DWORD_PTR m = proc; m; m &= m - 1) ++n;
    return n < all ? n : all;
}

// GLIDEPATH 0.6.1: automatic thread counts that leave a small CPU to the game. From 12 logical
// processors up, big = the count used before (all but two, within [lo, hi]); below that a
// background job takes at most one processor in 'share' (4 or 6 logical processors: 1 thread).
static int AutoThreads(int share, int lo, int hi)
{
    SYSTEM_INFO si; GetSystemInfo(&si);
    int usable = (int)UsableProcessors(si.dwNumberOfProcessors);
    int n = usable >= 12 ? usable - 2 : usable / share;
    if (usable >= 12 && n < lo) n = lo;
    if (n > hi) n = hi;
    return n < 1 ? 1 : n;
}

static bool SafeCopy(BYTE* dst, const BYTE* src, size_t n)
{
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), src, dst, n, &got) && got == n;
}

// A shader in memory that no recipe names. Its code is taken (as it is, or unpacked from the
// engine's compressed copy) and verified by its own checksum; if it is a compute shader with
// a known layout, its pipeline is queued to be built.
static void AheadGuess(const ScoutHit& h, const std::string& dg)
{
    std::vector<BYTE> copy(h.size);
    bool ok = h.type == 5 && (size_t)(h.hi - h.p) >= h.size && SafeCopy(copy.data(), h.p, h.size) &&
              memcmp(copy.data() + 4, h.digest, 16) == 0 && DxbcChecksumOk(copy.data(), copy.size());
    bool unpacked = false;
    // Compressed copies too - and not only the ones the scan couldn't type (99): a compute shader's code
    // chunk sits so near the start that LZ4 often leaves its tag in place, and the copy reads as type 5.
    // Limiting this to 99 left a level's compute shaders unfound until the game unpacked them itself
    // (Khazan, 2026-12-01: 32 late, stalls up to 830 ms).
    if (!ok)
    {
        UINT64 id = h.addr ^ *(const UINT64*)h.digest;
        AcquireSRWLockShared(&s_triedLock);
        bool tried = s_tried.count(id) != 0;
        ReleaseSRWLockShared(&s_triedLock);
        if (tried) return;
        std::vector<BYTE> work(4096 + h.size);
        size_t maxBack = (size_t)(h.p - h.lo);
        for (int n = 0; n < 2 + 399 && !ok; ++n)     // the same starts as for a shader a recipe needs
        {
            int back = n == 0 ? 7 : n == 1 ? 17 : n;
            if (n >= 2 && (back == 7 || back == 17)) continue;
            if ((size_t)back > maxBack) continue;    // never step before the mapped page run (avoids VEH crashes in mods like RE4RS)
            const BYTE* start = h.p - back;
            size_t avail = (size_t)(h.hi - start);
            size_t wantIn = (size_t)h.size + (h.size >> 6) + back + 64;
            size_t lead = 0;
            if (Lz4Extract(start, h.p, wantIn < avail ? wantIn : avail, work.data(), work.size(), h.size, &lead) &&
                memcmp(work.data() + lead + 4, h.digest, 16) == 0 && DxbcChecksumOk(work.data() + lead, h.size))
            {
                memcpy(copy.data(), work.data() + lead, h.size);
                ok = true; unpacked = true;
            }
        }
        if (!ok)
        {
            AcquireSRWLockExclusive(&s_triedLock);
            if (s_tried.size() > 2000000) s_tried.clear();
            s_tried.insert(id);
            ReleaseSRWLockExclusive(&s_triedLock);
            return;
        }
    }
    if (!ok) return;                                  // a plain copy still being written: looked at again next pass
    int cbs = 0;
    UINT64 bindHash = 0, shape = 0;
    int stage = ShaderStageAndCbs(copy.data(), copy.size(), &cbs, &bindHash, &shape);
    int idx = -1;
    AcquireSRWLockExclusive(&s_aheadLock);
    bool first = s_guessSeen.insert(dg).second;
    if (first && stage == 5)
    {
        InterlockedIncrement(&s_guessShaders);
        if (unpacked) InterlockedIncrement(&s_guessUnpacked);
        if (AheadSecs() > 35 && s_guessShaders < 2600) PLOG("AHEAD: unrecorded compute shader found at %.1f s (%s copy, %u bytes)", AheadSecs(), unpacked ? "compressed" : "plain", h.size);
        const ComputeLayout* lay = NULL;
        ComputeLayout fromShape;
        if (bindHash)
        {
            auto it = s_bindLayouts.find(bindHash);
            if (it != s_bindLayouts.end() && it->second.ready && !it->second.conflict)
                lay = &it->second;
        }
        if (!lay && shape)
        {
            auto it = s_shapeLayouts.find(shape);
            const ShapeCand* b = it != s_shapeLayouts.end() && it->second.ready ? ShapeBest(it->second) : NULL;
            if (b) { fromShape.prefix = b->prefix; fromShape.suffix = b->suffix; lay = &fromShape; InterlockedIncrement(&s_guessByShape); }
        }
        if (!lay && cbs >= 0 && cbs <= 64 && s_layoutHave[cbs] &&
            (s_layouts[cbs].locked || s_liveConflicts == 0 || s_liveBindConfirmed == 0))
            lay = &s_layouts[cbs];
        if (!lay)
        {
            InterlockedIncrement(&s_guessNoLayout);
            if (bindHash && !s_aheadStop && !s_aheadShader.count(dg) && !s_liveLearnSeen.count(dg))
            {
                auto it = s_bindLayouts.find(bindHash);
                if ((it == s_bindLayouts.end() || !it->second.conflict) &&
                    s_bindWaitBytes + copy.size() <= BIND_WAIT_MAX_BYTES)
                {
                    s_bindWaitBytes += copy.size();
                    s_bindWait[bindHash].push_back({ dg, std::move(copy), shape });
                }
            }
        }
        else if (s_recipes.size() < s_recipes.capacity() && !s_aheadShader.count(dg))
        {
            // Rebuild the exact key shape (prefix + CS + suffix) observed for this engine & layout
            Recipe r; r.missing = 0; r.seconds = 0; r.compute = true; r.guess = true;
            r.key = lay->prefix;
            Put32(r.key, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS); Put32(r.key, 20); r.key.append(dg); Put32(r.key, h.size);
            r.key += lay->suffix;
            s_guessKeys.insert(r.key);
            s_aheadShader.emplace(dg, std::move(copy));
            idx = (int)s_recipes.size();
            s_recipes.push_back(std::move(r));        // capacity was reserved: nothing moves
        }
    }
    ReleaseSRWLockExclusive(&s_aheadLock);
    if (idx < 0) return;
    AcquireSRWLockExclusive(&s_abLock);
    s_guessQueue.push_back(idx);
    ReleaseSRWLockExclusive(&s_abLock);
    WakeConditionVariable(&s_abCv);
}

// A shader found in memory: if a recipe still needs it, copy it and see which recipes are complete.
static void AheadFound(const ScoutHit& h)
{
    std::string dg((const char*)h.digest, 16);
    AcquireSRWLockShared(&s_aheadLock);
    auto sz = s_aheadSize.find(dg);
    bool need = sz != s_aheadSize.end() && sz->second == h.size && !s_aheadShader.count(dg);
    bool unknown = sz == s_aheadSize.end() && s_aheadCompute && (h.type == 5 || h.type == 99) && !s_guessSeen.count(dg);
    ReleaseSRWLockShared(&s_aheadLock);
    if (unknown)
    {
        // Never re-scrape shaders already recorded/preloaded from glidepath_pipelines.bin
        // (avoids scraping the GPU driver's in-memory copies of tens of thousands of preloaded shaders).
        AcquireSRWLockShared(&s_lock);
        bool known = s_knownShader.count(dg) != 0;
        ReleaseSRWLockShared(&s_lock);
        if (known)
        {
            AcquireSRWLockExclusive(&s_aheadLock);
            s_guessSeen.insert(dg);
            ReleaseSRWLockExclusive(&s_aheadLock);
            return;
        }
        AheadGuess(h, dg);
        return;
    }
    if (!need) return;
    std::vector<BYTE> copy(h.size);
    auto crc = s_aheadCrc.find(dg);
    // as it is: the whole shader must be what was recorded (a buffer still being filled has the header first)
    bool ok = h.type != 99 && SafeCopy(copy.data(), h.p, h.size) &&
              memcmp(copy.data(), "DXBC", 4) == 0 && memcmp(copy.data() + 4, h.digest, 16) == 0 &&
              (crc == s_aheadCrc.end() || Crc32(copy.data(), copy.size()) == crc->second);
    if (!ok && crc != s_aheadCrc.end())
    {   // or compressed, the engine's way: see Lz4Extract
        UINT64 id = h.addr ^ *(const UINT64*)h.digest;
        AcquireSRWLockShared(&s_triedLock);
        bool tried = s_tried.count(id) != 0;
        ReleaseSRWLockShared(&s_triedLock);
        if (tried) return;
        const size_t LEADMAX = 4096;
        std::vector<BYTE> work(LEADMAX + h.size);
        // Where the block starts isn't known: every start up to 400 bytes before the header is
        // tried, the two usual ones first (7 = an empty resource table, 17 = a one-entry one;
        // Khazan dump: 105 of 119). A wrong start nearly always stops within a few bytes.
        size_t maxBack = (size_t)(h.p - h.lo);
        for (int n = 0; n < 2 + 399 && !ok; ++n)
        {
            int back = n == 0 ? 7 : n == 1 ? 17 : n;      // n = 2..400 are the starts 2..400 themselves
            if (n >= 2 && (back == 7 || back == 17)) continue;
            if ((size_t)back > maxBack) continue;          // never step before the mapped page run
            const BYTE* start = h.p - back;
            size_t avail = (size_t)(h.hi - start);
            size_t wantIn = (size_t)h.size + (h.size >> 6) + back + 64;
            size_t lead = 0;
            if (Lz4Extract(start, h.p, wantIn < avail ? wantIn : avail, work.data(), work.size(), h.size, &lead) &&
                memcmp(work.data() + lead, "DXBC", 4) == 0 && memcmp(work.data() + lead + 4, h.digest, 16) == 0 &&
                Crc32(work.data() + lead, h.size) == crc->second)
            {
                memcpy(copy.data(), work.data() + lead, h.size);
                ok = true;
            }
        }
        if (ok) InterlockedIncrement(&s_aheadUnpacked);
        else
        {
            AcquireSRWLockExclusive(&s_triedLock);
            if (s_tried.size() > 2000000) s_tried.clear();
            s_tried.insert(id);
            ReleaseSRWLockExclusive(&s_triedLock);
        }
    }
    if (!ok)
    {
        InterlockedIncrement(&s_aheadBad);
        // [Shaders] AheadDump: the first failed copies of each shader still missing, as they are in
        // memory (128 bytes before the header, then up to the shader's size), for tools/badcopies.py
        if (s_aheadDump && AheadSecs() > 20)
        {
            static SRWLOCK dl = SRWLOCK_INIT; static std::unordered_map<std::string, int> per; static int total;
            AcquireSRWLockExclusive(&dl);
            int& n = per[dg];
            if (n < 3 && total < 400)
            {
                ++n; ++total;
                const size_t before = 128;
                std::vector<BYTE> raw(before + h.size);
                size_t got = 0;
                // page by page: the copy may stop at the end of what is readable
                for (size_t off = 0; off < raw.size(); off += 4096)
                {
                    size_t len = raw.size() - off < 4096 ? raw.size() - off : 4096;
                    if (!SafeCopy(raw.data() + off, h.p - before + off, len)) break;
                    got = off + len;
                }
                FILE* f = NULL;
                if (got > before && fopen_s(&f, s_aheadDumpPath, "ab") == 0 && f)
                {
                    UINT64 addr = (UINT64)(UINT_PTR)h.p; UINT32 sz = h.size, g = (UINT32)got; float t = (float)AheadSecs();
                    fwrite("BADC", 1, 4, f); fwrite(h.digest, 1, 16, f); fwrite(&sz, 4, 1, f); fwrite(&g, 4, 1, f);
                    fwrite(&addr, 8, 1, f); fwrite(&t, 4, 1, f); fwrite(raw.data(), 1, got, f);
                    fclose(f);
                }
            }
            ReleaseSRWLockExclusive(&dl);
        }
        return;
    }
    std::vector<int> ready;
    AcquireSRWLockExclusive(&s_aheadLock);
    if (s_aheadShader.emplace(dg, std::move(copy)).second)
    {
        InterlockedIncrement(&s_aheadFound);
        auto w = s_aheadWants.find(dg);
        if (w != s_aheadWants.end())
            for (int r : w->second)
                if (InterlockedDecrement(&s_recipes[r].missing) == 0) ready.push_back(r);
    }
    ReleaseSRWLockExclusive(&s_aheadLock);
    if (ready.empty()) return;
    AcquireSRWLockExclusive(&s_abLock);
    for (int r : ready)
    {   // compute and the pipelines first seen mid-play go to the front: they are the ones that hitch
        if (s_recipes[r].compute || s_recipes[r].seconds >= 60) s_abQueue.push_front(r); else s_abQueue.push_back(r);
    }
    ReleaseSRWLockExclusive(&s_abLock);
    InterlockedAdd(&s_aheadReady, (LONG)ready.size());
    WakeAllConditionVariable(&s_abCv);
}

// GLIDEPATH 0.8.0: for readymsg.cpp, with [Shaders] AheadDuringCompile = 1: the preload of recorded pipelines, the
// compute build-ahead and the game's own compile screen as one piece of work. 0 nothing yet, 1 busy, 2 done, 3 stopped.
// Without the option it is PsoPreloadProgress, as before. Called from the message's thread only.
// GLIDEPATH 0.8.1: [Shaders] PreloadMessageGame = 1 - also busy while the game compiles 40 or more pipelines a second
// itself, on any thread (stand-ins included). Witchfire (UE 4.27, cold run 2026-12-14) compiled ~300 a second of its
// shipped pipeline cache on its high-priority task threads for 70 s in the main menu, which the 0.8.0 count (low-
// priority threads only, and only with AheadDuringCompile) didn't see. How many it has left can't be known: *share is
// then -1 and the message shows no percentage.
int PsoPreloadProgress(double* share, double* secs);
int PsoReadyProgress(double* share, double* secs)
{
    int st = PsoPreloadProgress(share, secs);
    const bool aheadOn = s_aheadDuring && s_ahead;
    if ((!aheadOn && !s_msgGame) || !s_freq) return st;
    static LONGLONG first, quiet, rateAt; static LONG rateBg, rateAll; static bool screen, gameBusy, said;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    double left = 0, done = 0;
    if (aheadOn)
    {
        AcquireSRWLockShared(&s_abLock);
        left = (double)(s_guessQueue.size() + s_abQueue.size());
        ReleaseSRWLockShared(&s_abLock);
        left += s_aheadActive > 0 ? s_aheadActive : 0;
        done = (double)s_guessBuilt + s_guessFailed + s_guessHad + s_aheadBuilt + s_aheadHad + s_aheadFailed;
    }
    const LONG all = s_compiled + s_aMade;                 // the game's own: compiled by the driver, or given a stand-in
    if (!rateAt) { rateAt = now.QuadPart; rateBg = s_gameBgCompiles; rateAll = all; }
    else if (Secs(now.QuadPart - rateAt) >= 0.5)
    {   // the game's compile screen: 40 or more of its own background compiles per second
        const double dt = Secs(now.QuadPart - rateAt);
        LONG bg = s_gameBgCompiles;
        screen = aheadOn && (bg - rateBg) / dt >= 40.0;
        gameBusy = s_msgGame && (all - rateAll) / dt >= 40.0;
        if (gameBusy && !said) { said = true; PLOG("SHADERS: the game is compiling %.0f pipelines a second itself - the shader message counts it", (all - rateAll) / dt); }
        rateAt = now.QuadPart; rateBg = bg; rateAll = all;
    }
    bool busy = st == 1 || left > 0 || screen || gameBusy;
    if (busy)
    {
        if (!first) first = now.QuadPart;
        quiet = 0;
        double pre = st == 1 ? (double)s_preTotal : 0, preDone = st == 1 ? *share * pre : 0;
        *share = gameBusy ? -1.0 : done + left + pre > 0 ? (done + preDone) / (done + left + pre) : 0;
        *secs = Secs(now.QuadPart - first);
        return 1;
    }
    if (!first) return st == 3 ? 3 : 0;                 // nothing of it has started
    if (!quiet) quiet = now.QuadPart;
    *secs = Secs(now.QuadPart - first);
    if (Secs(now.QuadPart - quiet) < 4.0) { *share = 1; return 1; }   // shaders that waited for their layout come in a little later
    *share = 1;
    return 2;
}

static DWORD WINAPI AheadBuildWorker(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);   // under the scan: finding shaders comes first
    SetThreadDescription(GetCurrentThread(), L"Glidepath build-ahead");
    for (;;)
    {
        if (s_aheadStop) break;
        AcquireSRWLockExclusive(&s_abLock);
        while (!s_aheadStop && ((s_abQueue.empty() && s_guessQueue.empty()) || !s_dev || !s_oCPS || !s_gameReady))
            SleepConditionVariableSRW(&s_abCv, &s_abLock, 250, 0);
        if (s_aheadStop) { ReleaseSRWLockExclusive(&s_abLock); break; }
        // Brief settle after the game's first real command queue so driver/NVAPI init finishes first
        if (!s_asked && s_gameReadyAt)
        {
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            if ((now.QuadPart - s_gameReadyAt) * 1000.0 / s_freq < 500.0)
            {
                ReleaseSRWLockExclusive(&s_abLock);
                Sleep(50);
                continue;
            }
        }
        int r = -1;
        bool takingGuess = false;
        // Speculative guesses are capped to at most 4 concurrent workers so thousands of unrecorded guesses
        // never saturate the CPU or starve gameplay / real recipes.
        if (s_abQueue.empty() || (!s_guessQueue.empty() && s_guessQueue.size() <= 32))
        {
            if (s_guessActive < AheadGuessCap())
            {
                r = s_guessQueue.back(); s_guessQueue.pop_back();
                InterlockedIncrement(&s_guessActive);
                takingGuess = true;
            }
            else if (!s_abQueue.empty())
            {
                r = s_abQueue.front(); s_abQueue.pop_front();
            }
            else
            {
                SleepConditionVariableSRW(&s_abCv, &s_abLock, 100, 0);
                ReleaseSRWLockExclusive(&s_abLock);
                continue;
            }
        }
        else if (!s_abQueue.empty()) { r = s_abQueue.front(); s_abQueue.pop_front(); }
        ReleaseSRWLockExclusive(&s_abLock);
        if (r < 0) continue;
        const std::string& key = s_recipes[r].key;
        AcquireSRWLockShared(&s_lock);
        bool have = s_held.count(key) != 0;
        ReleaseSRWLockShared(&s_lock);
        if (s_recipes[r].guess)
        {
            if (have)
            {
                if (takingGuess) InterlockedDecrement(&s_guessActive);
                if (InterlockedIncrement(&s_guessHad) <= 80)
                    PLOG("AHEAD: too late for a guessed compute pipeline at %.1f s - the game had already made it", AheadSecs());
                continue;
            }
            while ((AheadGameBusy() || (s_aheadCold && s_asked >= 500 && s_aheadActive >= AheadGuessCap())) && !s_aheadStop) Sleep(5);
            if (s_aheadStop) { if (takingGuess) InterlockedDecrement(&s_guessActive); break; }
            ID3D12PipelineState* gp = NULL; const char* gw = "";
            InterlockedIncrement(&s_aheadActive);
            LARGE_INTEGER gt0, gt1; QueryPerformanceCounter(&gt0);
            HRESULT ghr = BuildFromKey(key, &gp, &gw);
            QueryPerformanceCounter(&gt1);
            InterlockedDecrement(&s_aheadActive);
            double gms = (gt1.QuadPart - gt0.QuadPart) * 1000.0 / s_freq;
            if (gms >= 3.0) InterlockedExchange(&s_aheadCold, 1);
            else if (gms < 1.0) InterlockedExchange(&s_aheadCold, 0);
            if (takingGuess) InterlockedDecrement(&s_guessActive);
            if (SUCCEEDED(ghr) && gp)
            {
                Hold(key, gp, false);
                InterlockedExchange(&s_aheadFailRun, 0);
                LONG nb = InterlockedIncrement(&s_guessBuilt);
                if (nb % 500 == 0)
                {
                    AcquireSRWLockShared(&s_abLock);
                    size_t left = s_guessQueue.size();
                    ReleaseSRWLockShared(&s_abLock);
                    PLOG("AHEAD: %ld guessed compute pipelines built at %.0f s, %zu waiting", nb, AheadSecs(), left);
                }
            }
            else
            {
                if (InterlockedIncrement(&s_guessFailed) <= 3)
                    PLOG("AHEAD: a guessed compute pipeline couldn't be built (%s, 0x%08lX)", gw, (unsigned long)ghr);
                if (ghr != E_INVALIDARG)
                {
                    LONG run = InterlockedIncrement(&s_aheadFailRun);
                    if (ghr == E_OUTOFMEMORY || ghr == DXGI_ERROR_DEVICE_REMOVED || ghr == DXGI_ERROR_DEVICE_RESET ||
                        ghr == DXGI_ERROR_DEVICE_HUNG || run >= AHEAD_MAX_FAILS_IN_A_ROW)
                    {
                        if (InterlockedExchange(&s_aheadStop, 1) == 0)
                        {
                            PLOG("AHEAD: build-ahead STOPPED after %ld built (driver: 0x%08lX, %ld failures in a row) - leaving the driver to the game",
                                 s_aheadBuilt, (unsigned long)ghr, run);
                            WakeAllConditionVariable(&s_abCv);
                        }
                    }
                }
            }
            if (s_aheadCold && s_asked >= 500) Sleep(1);
            continue;
        }
        if (takingGuess) InterlockedDecrement(&s_guessActive);
        if (have)
        {
            InterlockedIncrement(&s_aheadHad);
            if (AheadSecs() > 45 && InterlockedIncrement(&s_aheadLate) <= 200)
                PLOG("AHEAD: too late for a %s pipeline at %.1f s - the game had already made it", s_recipes[r].compute ? "compute" : "graphics", AheadSecs());
            continue;
        }
        while ((AheadGameBusy() || (s_aheadCold && s_asked >= 500 && s_aheadActive >= AheadGuessCap())) && !s_aheadStop) Sleep(5);
        if (s_aheadStop) break;
        ID3D12PipelineState* pso = NULL; const char* why = "";
        InterlockedIncrement(&s_aheadActive);
        LARGE_INTEGER at0, at1; QueryPerformanceCounter(&at0);
        HRESULT hr = BuildFromKey(key, &pso, &why);
        QueryPerformanceCounter(&at1);
        InterlockedDecrement(&s_aheadActive);
        double ams = (at1.QuadPart - at0.QuadPart) * 1000.0 / s_freq;
        if (ams >= 3.0) InterlockedExchange(&s_aheadCold, 1);
        else if (ams < 1.0) InterlockedExchange(&s_aheadCold, 0);
        if (SUCCEEDED(hr) && pso)
        {
            Hold(key, pso, false);
            InterlockedExchange(&s_aheadFailRun, 0);
            LONG nb = InterlockedIncrement(&s_aheadBuilt);
            if (AheadSecs() > 45 && nb % 1 == 0 && s_aheadLate < 200 && InterlockedIncrement(&s_aheadLate) <= 200)
                PLOG("AHEAD: built a %s pipeline ahead at %.1f s", s_recipes[r].compute ? "compute" : "graphics", AheadSecs());
        }
        else
        {
            if (InterlockedIncrement(&s_aheadFailed) <= 6)
                PLOG("AHEAD: a %s recipe couldn't be built (%s, 0x%08lX) at %.0f s", s_recipes[r].compute ? "compute" : "graphics", why, (unsigned long)hr, AheadSecs());
            if (hr != E_INVALIDARG && hr != NO_LAYOUT)
            {
                LONG run = InterlockedIncrement(&s_aheadFailRun);
                if (hr == E_OUTOFMEMORY || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                    hr == DXGI_ERROR_DEVICE_HUNG || run >= AHEAD_MAX_FAILS_IN_A_ROW)
                {
                    if (InterlockedExchange(&s_aheadStop, 1) == 0)
                    {
                        PLOG("AHEAD: build-ahead STOPPED after %ld built (driver: 0x%08lX, %ld failures in a row) - leaving the driver to the game",
                             s_aheadBuilt, (unsigned long)hr, run);
                        WakeAllConditionVariable(&s_abCv);
                    }
                }
            }
        }
        if (s_aheadCold && s_asked >= 500) Sleep(1);
    }
    return 0;
}

struct ScanChunk { const BYTE* p; SIZE_T n; };
static std::vector<ScanChunk> s_scanChunks;      // runs of pages that are in use
static volatile LONG s_scanNext, s_scanBusy, s_scanGentle;
static volatile LONG64 s_scanRead;
// What to read: the game's working set, taken in ONE call (QueryWorkingSet lists every page
// in use), not asked about page by page. History (Khazan, 2026-12-01): reading every
// committed page grew the game from 5 to 12.8 GB and took 43-60 s a pass; asking Windows
// about each of 3.5 million pages (QueryWorkingSetEx) took 12 s a pass on one thread and
// still 8.4 s on eight - the question itself is serialized inside Windows.
static volatile bool s_scanConfined = false;   // 0.7.8: this pass reads with one thread on the game's own cores
static DWORD WINAPI AheadScanWorker(LPVOID)
{
    const SIZE_T SLICE = 4u << 20, OVERLAP = 1u << 20;
    ScoutHit* hits = (ScoutHit*)VirtualAlloc(NULL, sizeof(ScoutHit) * 16384, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    BYTE* scratch = (BYTE*)VirtualAlloc(NULL, SLICE + OVERLAP, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    HANDLE me = GetCurrentProcess();
    SetThreadPriority(GetCurrentThread(), s_scanGentle ? THREAD_PRIORITY_LOWEST : THREAD_PRIORITY_BELOW_NORMAL);
    // 0.7.8: these threads are new each pass and live 0.1-0.5 s, so the half-second loop that moves Glidepath's threads
    // off the game's cores ([Advanced] CacheCores = split) never got to them in time. Eight of them read gigabytes
    // through the V-Cache die's cache and the same frame work took 3.4x as long (tools/scantest); in Stellar Blade both
    // bursts of 20-28 ms frames after loading were exactly the two reads (run 14, 2026-12-12).
    SetThreadDescription(GetCurrentThread(), L"Glidepath shader scan");
    if (!GpUseSpareCores() && s_scanConfined) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    for (;;)
    {
        LONG i = InterlockedIncrement(&s_scanNext) - 1;
        if (i >= (LONG)s_scanChunks.size() || !hits || !scratch) break;
        const ScanChunk& sc = s_scanChunks[i];
        // Copy via ReadProcessMemory into our own buffer so pages freed by the game mid-scan
        // never raise a 0xc0000005 exception (which Vectored Exception Handlers in mods like RE4RS
        // intercept before __try/__except and treat as a fatal crash).
        for (SIZE_T off = 0; off < sc.n; off += SLICE)
        {
            SIZE_T want = (sc.n - off) > (SLICE + OVERLAP) ? (SLICE + OVERLAP) : (sc.n - off);
            SIZE_T got = 0;
            ReadProcessMemory(me, sc.p + off, scratch, want, &got);
            if (got < 36) continue;
            int n = ScoutRegion(scratch, got, hits, 16384);
            InterlockedAdd64(&s_scanRead, (LONG64)got);
            for (int h = 0; h < n; ++h)
            {
                hits[h].addr = (UINT64)(UINT_PTR)(sc.p + off + (hits[h].p - scratch));
                AheadFound(hits[h]);
            }
        }
    }
    if (scratch) VirtualFree(scratch, 0, MEM_RELEASE);
    if (hits) VirtualFree(hits, 0, MEM_RELEASE);
    InterlockedDecrement(&s_scanBusy);
    return 0;
}

static DWORD WINAPI AheadScanThread(LPVOID)
{
    SetThreadDescription(GetCurrentThread(), L"Glidepath shader scan");
    GpUseSpareCores();   // 0.7.8
    if (s_loaded) WaitForSingleObject(s_loaded, INFINITE);   // wait so s_fileBuf's address range is settled before scanning
    const SIZE_T CHUNK = 16u << 20, OVERLAP = 2u << 20;   // a shader across a slice's end is caught by the overlap
    LONG lastFound = -1; int idle = 0;
    // After the recipes' shaders are nearly all in (or nothing new has turned up for a few passes),
    // the scan stays quiet so K32QueryWorkingSet doesn't hold Windows' working-set lock for
    // 100-200 ms every ~500 ms during play (Stellar Blade, 2026-12-03: 32 MB normal streaming
    // oscillation repeatedly woke full-blast scanning and caused 242 hitches).
    // While quiet, a cheap GetProcessMemoryInfo poll wakes a single gentle pass only if private
    // memory climbs 256+ MB above its previous high-water mark (genuine new area load).
    LONG lastGuess = -1; LONG64 lastMB = -1; double activeUntil = 0;
    SIZE_T peakPriv = 0;
    SIZE_T cap = 4u << 20;                                 // entries; grows to fit
    ULONG_PTR* buf = NULL;
    std::vector<ULONG_PTR> pages;
    for (;;)
    {
        if (s_aheadStop) break;
        size_t total = s_aheadSize.size();
        static bool complete = false;
        if (total > 0 && (size_t)s_aheadFound >= total && !complete)
        {
            complete = true;
            PLOG("AHEAD: every shader the recipes name has been found (%ld) - %s | %ld pipelines built ahead, %ld the game had first, %ld failed",
                 s_aheadFound, s_aheadCompute ? "the scan goes on, less often, for compute shaders nobody recorded" : "the scan stops",
                 s_aheadBuilt, s_aheadHad, s_aheadFailed);
            if (!s_aheadCompute) break;
        }
        bool mostlyDone = total > 0 && (size_t)s_aheadFound * 100 >= total * 98;
        // 0.7.8: [Shaders] AheadStopAt = percent - with that share of the shaders found, the rest isn't worth reading
        // gigabytes for while the game is played
        if (s_aheadStopAt && total > 0 && (size_t)s_aheadFound * 100 >= total * s_aheadStopAt)
        {
            PLOG("AHEAD: %ld of %zu shaders found (%d%% or more) at %.1f s - the scan stops for this session ([Shaders] AheadStopAt) | %ld pipelines built ahead so far",
                 s_aheadFound, total, s_aheadStopAt, AheadSecs(), s_aheadBuilt);
            break;
        }
        // Gentle once nearly all recipes' shaders are found or nothing new turned up for a few passes.
        bool quiet = (s_aheadLiveOnly ? (idle >= 2) : (complete || mostlyDone || idle >= 6)) && AheadSecs() > activeUntil;
        if (quiet)
        {
            PROCESS_MEMORY_COUNTERS_EX pm = { sizeof(pm) };
            if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm)))
                if (pm.PrivateUsage > peakPriv) peakPriv = pm.PrivateUsage;
            // Wait 30 s when >=98% found (or live-compute-only), else 15 s, waking for a gentle pass only on a real 256+ MB new-area jump
            int steps = (complete || mostlyDone || s_aheadLiveOnly) ? 60 : 30;
            for (int w = 0; w < steps && !s_aheadStop; ++w)
            {
                Sleep(500);
                if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm)))
                {
                    if (pm.PrivateUsage > peakPriv + (256u << 20))
                    {
                        peakPriv = pm.PrivateUsage;
                        break;   // run ONE gentle scan for the new area without re-entering full-blast mode
                    }
                }
            }
            if (s_aheadStop) break;
        }
        LARGE_INTEGER a; QueryPerformanceCounter(&a);
        // the working set: [0] = number of entries, then one word a page (page number << 12 | flags)
        for (int tries = 0; tries < 4; ++tries)
        {
            if (!buf) buf = (ULONG_PTR*)VirtualAlloc(NULL, (cap + 1) * sizeof(ULONG_PTR), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!buf) break;
            if (K32QueryWorkingSet(GetCurrentProcess(), buf, (DWORD)((cap + 1) * sizeof(ULONG_PTR)))) break;
            SIZE_T need = buf[0] + (buf[0] >> 2) + 65536;     // too small: [0] says how many there are
            VirtualFree(buf, 0, MEM_RELEASE); buf = NULL;
            if (GetLastError() != ERROR_BAD_LENGTH || need <= cap) { cap = need > cap ? need : cap * 2; }
            else cap = need;
        }
        // Exclude Glidepath's own file buffers (s_fileBuf = glidepath_pipelines.bin, s_recipeBuf) so
        // scanning on a second launch never scrapes our own preloaded shaders or duplicates 150+ MB.
        const BYTE* file0 = NULL; const BYTE* file1 = NULL;
        AcquireSRWLockShared(&s_lock);
        if (!s_fileBuf.empty()) { file0 = s_fileBuf.data(); file1 = file0 + s_fileBuf.size(); }
        ReleaseSRWLockShared(&s_lock);
        const BYTE* rec0 = s_recipeBuf.empty() ? NULL : s_recipeBuf.data();
        const BYTE* rec1 = rec0 ? rec0 + s_recipeBuf.size() : NULL;
        s_scanChunks.clear(); pages.clear();
        SIZE_T inUse = 0;
        if (buf)
        {
            SIZE_T n = buf[0] <= cap ? (SIZE_T)buf[0] : 0;
            inUse = n << 12;
            pages.reserve(n);
            const BYTE* self0 = (const BYTE*)buf; const BYTE* self1 = self0 + (cap + 1) * sizeof(ULONG_PTR);
            for (SIZE_T i = 1; i <= n; ++i)
            {
                ULONG_PTR e = buf[i];
                // private (not shared), read-write: flags are protection (bits 0-4), share count (5-7), shared (bit 8)
                if ((e & 0x100) || (e & 0x1F) != 4) continue;
                const BYTE* va = (const BYTE*)(e & ~(ULONG_PTR)0xFFF);
                if (va >= self0 && va < self1) continue;
                if (file0 && va >= file0 && va < file1) continue;
                if (rec0 && va >= rec0 && va < rec1) continue;
                pages.push_back((ULONG_PTR)va);
            }
            std::sort(pages.begin(), pages.end());
            for (size_t i = 0; i < pages.size(); )
            {
                size_t e = i + 1;
                while (e < pages.size() && pages[e] == pages[e - 1] + 4096) ++e;
                const BYTE* run = (const BYTE*)pages[i]; SIZE_T len = (e - i) << 12;
                for (SIZE_T off = 0; off < len; off += CHUNK)
                    s_scanChunks.push_back({ run + off, (len - off) > CHUNK + OVERLAP ? CHUNK + OVERLAP : (len - off) });
                i = e;
            }
        }
        LARGE_INTEGER q; QueryPerformanceCounter(&q);
        InterlockedExchange(&s_scanNext, 0);
        InterlockedExchange64(&s_scanRead, 0);
        bool gentle = quiet;
        int nThreads = gentle && s_aheadScanThreads > 2 ? 2 : s_aheadScanThreads;
        // 0.7.8: where the threads can't leave the game's cores, one at the lowest priority: the same frame work takes 1.3x
        // as long meanwhile, with four it took 1.7x (tools/scantest, rounds). Not while a recipe file's shaders are still
        // coming in: there being early is what saves the shader hitches.
        s_scanConfined = !GpUseSpareCores() && (s_aheadLiveOnly || mostlyDone || quiet);
        if (s_scanConfined) nThreads = 1;
        InterlockedExchange(&s_scanGentle, gentle ? 1 : 0);
        InterlockedExchange(&s_scanBusy, nThreads);
        for (int i = 0; i < nThreads; ++i)
        {
            HANDLE t = CreateThread(NULL, 0, AheadScanWorker, NULL, 0, NULL);
            if (t) CloseHandle(t); else InterlockedDecrement(&s_scanBusy);
        }
        while (s_scanBusy > 0) Sleep(5);
        LARGE_INTEGER b; QueryPerformanceCounter(&b);
        double ms = (b.QuadPart - a.QuadPart) * 1000.0 / s_freq, listMs = (q.QuadPart - a.QuadPart) * 1000.0 / s_freq;
        LONG pass = InterlockedIncrement(&s_aheadPasses);
        InterlockedAdd64(&s_aheadScannedMB, (LONG64)(s_scanRead >> 20));
        if (s_aheadLiveOnly)
        {
            if (pass <= 3 || s_guessShaders != lastGuess || pass % 40 == 0)
                PLOG("AHEAD (live compute): scan %ld at %.1f s - %.0f MB read in %.0f ms (%.0f ms listing) | compute shaders found %ld (%ld unpacked), built %ld, game had first %ld, used %ld",
                     pass, AheadSecs(), s_scanRead / 1048576.0, ms, listMs, s_guessShaders, s_guessUnpacked, s_guessBuilt, s_guessHad, s_guessUsed);
        }
        else if (pass <= 3 || s_aheadFound != lastFound || pass % 40 == 0)
            PLOG("AHEAD: scan %ld at %.1f s - %.0f MB private memory in use (of %.0f MB in use in all) read in %.0f ms (%.0f ms listing it) | shaders found %ld of %zu | recipes ready %ld of %zu, built %ld, the game had first %ld, unpacked %ld, bad copies %ld",
                 pass, AheadSecs(), s_scanRead / 1048576.0, inUse / 1048576.0, ms, listMs, s_aheadFound, total, s_aheadReady, s_recipes.size(), s_aheadBuilt, s_aheadHad, s_aheadUnpacked, s_aheadBad);
        else if (gentle)   // 0.7.8: say when it ran, to set against the HITCH lines
            PLOG("AHEAD: quiet scan from %.1f to %.1f ms (%d threads, %.0f MB, %.0f ms listing) - nothing new",
                 (a.QuadPart - GpQpc0()) * 1000.0 / s_freq, (b.QuadPart - GpQpc0()) * 1000.0 / s_freq, nThreads, s_scanRead / 1048576.0, listMs);
        LONG deltaFound = s_aheadLiveOnly ? (lastGuess >= 0 ? (s_guessShaders - lastGuess) : 0)
                                          : (lastFound >= 0 ? (s_aheadFound - lastFound) : 0);
        idle = (s_aheadLiveOnly ? (deltaFound < 8) : (deltaFound == 0)) ? idle + 1 : 0;
        lastFound = s_aheadFound;
        LONG64 mb = (LONG64)(s_scanRead >> 20);
        // Only extend fast scanning when a meaningful batch (>=10 shaders) is still loading in
        // (0.7.8: never once nearly all of them are found - 24 late ones out of 25387 put Stellar Blade's load-in back
        // under eight scanning threads)
        if ((!s_aheadLiveOnly && s_guessShaders != lastGuess && !mostlyDone) || lastMB < 0 || (deltaFound >= 10 && !mostlyDone)) activeUntil = AheadSecs() + 3;
        lastGuess = s_guessShaders; lastMB = mb;
        if (s_aheadLiveOnly && pass >= 6)
        {
            if (s_guessFailed >= 25 && s_guessFailed > s_guessBuilt * 2)
            {
                if (InterlockedExchange(&s_aheadStop, 1) == 0)
                {
                    AcquireSRWLockExclusive(&s_aheadLock);
                    s_bindWait.clear(); s_bindWaitBytes = 0;
                    ReleaseSRWLockExclusive(&s_aheadLock);
                    WakeAllConditionVariable(&s_abCv);
                    PLOG("AHEAD (live compute): stopped - too many guesses failed (%ld failed vs %ld built)", s_guessFailed, s_guessBuilt);
                }
                break;
            }
            if (listMs >= 80.0 && idle >= 2)
            {
                PLOG("AHEAD (live compute): scan stopped - working-set listing took %.0f ms on %.0f MB (avoids mid-play lock stalls)",
                     listMs, s_scanRead / 1048576.0);
                break;
            }
        }
        {
            PROCESS_MEMORY_COUNTERS_EX pm = { sizeof(pm) };
            if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm)))
                if (pm.PrivateUsage > peakPriv) peakPriv = pm.PrivateUsage;
        }
        if (!quiet) Sleep(s_asked >= 200 ? 600 : 250);
    }
    if (buf) VirtualFree(buf, 0, MEM_RELEASE);
    InterlockedExchange(&s_aheadScanning, 0);
    return 0;
}

// GLIDEPATH 0.6.9: for a compute stand-in's log line - had build-ahead seen this shader before the game asked?
static const char* AheadComputeNote(const std::string& key)
{
    if (!s_ahead || !s_aheadLiveOnly) return "";
    std::string dg;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q];
        UINT32 len = *(const UINT32*)&key[q + 4];
        if (q + 8 + len > key.size()) break;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS && len >= 20) { dg.assign(&key[q + 8], 16); break; }
        q += 8 + len;
    }
    if (dg.empty()) return "";
    AcquireSRWLockShared(&s_aheadLock);
    bool seen = s_guessSeen.count(dg) != 0, taken = s_aheadShader.count(dg) != 0, guessed = s_guessKeys.count(key) != 0;
    ReleaseSRWLockShared(&s_aheadLock);
    if (!seen) return " | build-ahead: shader not found in memory before this";
    if (guessed) return " | build-ahead: found, pipeline queued but not built yet";
    if (taken) return " | build-ahead: found, but built with a different layout";
    return " | build-ahead: found, no layout known";
}

static void LibServed(const std::string& key);
static void AheadServed(const std::string& key)
{
    LibServed(key);
    if (!s_ahead || !s_aheadCompute) return;
    AcquireSRWLockShared(&s_aheadLock);
    bool g = s_guessKeys.count(key) != 0;
    ReleaseSRWLockShared(&s_aheadLock);
    if (g) InterlockedIncrement(&s_guessUsed);
}

// ----------------------------------------------------------------------------
// The engine's own compute shaders, from the game's files ([Shaders] AheadLibrary) - GLIDEPATH 0.7.8
// ----------------------------------------------------------------------------
//  The live build-ahead above learns a layout (root signature) from pipelines the game has made and finds the code
//  once it is in memory. FF7 Rebirth's first world frame still built 12 of the engine's global compute shaders on the
//  RHI thread (637 ms): their root signatures had never been made before, and the guesses wait until the game stops
//  compiling, which at its title screen is 80 s. Here the code comes from the pak (uearchive.cpp) and the root
//  signature from the resource counts stored next to it, by the engine's own rule: a table of 64 SRVs, the samplers,
//  16 UAVs, one root CBV each, then one unbounded SRV table per listed space (188 of 188 kinds in a Rebirth
//  recording, 2026-12-12). The rule is never trusted blind: building starts once it has given the exact root
//  signature of three of the game's own pipelines, and one miss turns it off for the session.
enum { LIB_OFF, LIB_READING, LIB_CHECKING, LIB_BUILDING };
struct LibShader { std::string dg; UINT32 size = 0; UeCounts counts; std::string key; };
static int s_libWant = 0;                       // [Shaders] AheadLibrary
static wchar_t s_libPaks[MAX_PATH];
static volatile LONG s_libState = LIB_OFF;
static SRWLOCK s_libLock = SRWLOCK_INIT;        // everything below until building starts; read-only after
static std::vector<LibShader> s_lib;
static std::unordered_map<std::string, int> s_libBy;
static std::vector<std::pair<std::string, std::string>> s_libEarly;   // digest, key: asked for while the file was being read
static std::unordered_set<UINT64> s_libRsOk;
static std::unordered_set<std::string> s_libKeys;
static std::vector<int> s_libJobs;
static int s_libMatches = 0;
static volatile LONG s_libNext, s_libBuilt, s_libHad, s_libFailed, s_libFailRun, s_libUsed, s_libLeft;
static LONGLONG s_libT0;
static const int LIB_THREADS = 4;

// Two rules: 0 = FF7 Rebirth's engine (only what the shader uses), 1 = the standard 4.27 on binding tier 3, read in High
// on Life's FD3D12QuantizedBoundShaderState::InitShaderRegisterCounts: 64 SRVs, 16 samplers and 16 UAVs, used or not.
static const int LIB_RULES = 2;
static int s_libRules = (1 << LIB_RULES) - 1;   // the ones every pipeline so far agrees with
static bool LibRootSig(const UeCounts& c, int rule, const D3D12_ROOT_SIGNATURE_DESC1& like, std::vector<BYTE>& blob)
{
    if (c.cbs > 16) return false;                // the rest goes in a table of its own: not seen yet
    const UINT samplers = rule == 1 ? 16 : c.samplers; const bool all = rule == 1;
    typedef HRESULT (WINAPI* PFN_SER)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
    static PFN_SER ser = (PFN_SER)GetProcAddress(GetModuleHandleA("d3d12.dll"), "D3D12SerializeVersionedRootSignature");
    if (!ser) return false;
    std::vector<D3D12_ROOT_PARAMETER1> par; D3D12_DESCRIPTOR_RANGE1 rg[3 + 32]; int nr = 0;
    par.reserve(3 + 255 + 32);
    auto table = [&](D3D12_DESCRIPTOR_RANGE_TYPE t, UINT n, UINT space, D3D12_DESCRIPTOR_RANGE_FLAGS fl)
    {
        rg[nr] = { t, n, 0, space, fl, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND };
        D3D12_ROOT_PARAMETER1 q = {}; q.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        q.DescriptorTable = { 1, &rg[nr++] }; q.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; par.push_back(q);
    };
    const D3D12_DESCRIPTOR_RANGE_FLAGS SRV = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
    if (c.srvs || all) table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 64, 0, SRV);
    if (samplers) table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, samplers, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE);
    if (c.uavs || all) table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 16, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);
    for (UINT i = 0; i < c.cbs; ++i)
    {
        D3D12_ROOT_PARAMETER1 q = {}; q.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        q.Descriptor = { i, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC }; q.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; par.push_back(q);
    }
    for (UINT i = 0; i < c.nSpaces && i < 32; ++i) table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, c.spaces[i], SRV);
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {}; d.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    d.Desc_1_1 = like; d.Desc_1_1.NumParameters = (UINT)par.size(); d.Desc_1_1.pParameters = par.data();
    ID3DBlob* b = NULL; ID3DBlob* e = NULL;
    HRESULT hr = ser(&d, &b, &e);
    if (e) e->Release();
    if (FAILED(hr) || !b) { if (b) b->Release(); return false; }
    blob.assign((const BYTE*)b->GetBufferPointer(), (const BYTE*)b->GetBufferPointer() + b->GetBufferSize());
    b->Release();
    return true;
}

static DWORD WINAPI LibBuildWorker(LPVOID arg)
{
    const int me = (int)(INT_PTR)arg;
    // like the game's own precompile threads: at the lowest priority nothing would get built next to them
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"Glidepath engine shaders");
    while (!s_aheadStop && s_libState == LIB_BUILDING)
    {
        // a compile the frame may be waiting for goes first; without the game's own background compile running
        // (a menu, or play) two threads are enough - every build takes the driver's memory lock
        if (s_gameCompilingFg > 0 || (me >= 2 && s_gameCompiling == 0)) { if (s_libNext >= (LONG)s_libJobs.size()) break; Sleep(5); continue; }
        LONG i = InterlockedIncrement(&s_libNext) - 1;
        if (i >= (LONG)s_libJobs.size()) break;
        const std::string& key = s_lib[s_libJobs[i]].key;
        AcquireSRWLockShared(&s_lock);
        bool have = s_held.count(key) != 0;
        ReleaseSRWLockShared(&s_lock);
        if (have) InterlockedIncrement(&s_libHad);
        else
        {
            ID3D12PipelineState* pso = NULL; const char* why = "";
            HRESULT hr = BuildFromKey(key, &pso, &why);
            if (SUCCEEDED(hr) && pso) { Hold(key, pso, false); InterlockedIncrement(&s_libBuilt); InterlockedExchange(&s_libFailRun, 0); }
            else
            {
                if (InterlockedIncrement(&s_libFailed) <= 3) PLOG("AHEAD LIBRARY: a pipeline couldn't be built (%s, 0x%08lX)", why, (unsigned long)hr);
                if (hr == E_OUTOFMEMORY || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
                    InterlockedIncrement(&s_libFailRun) >= 24)
                {
                    if (InterlockedExchange(&s_libState, LIB_OFF) != LIB_OFF)
                        PLOG("AHEAD LIBRARY: stopped after %ld built (0x%08lX)", s_libBuilt, (unsigned long)hr);
                    break;
                }
            }
        }
    }
    if (InterlockedDecrement(&s_libLeft) == 0)
    {
        LARGE_INTEGER n; QueryPerformanceCounter(&n);
        PLOG("AHEAD LIBRARY: done in %.1f s - %ld of the engine's compute pipelines built ahead, the game had %ld first, %ld failed",
             (n.QuadPart - s_libT0) / (double)s_freq, s_libBuilt, s_libHad, s_libFailed);
    }
    return 0;
}

// One of the game's own compute pipelines against the rule. Caller holds s_libLock exclusively.
static void LibCheckLocked(const std::string& dg, const std::string& key)
{
    if (s_libState != LIB_CHECKING) return;
    auto it = s_libBy.find(dg);
    if (it == s_libBy.end()) return;               // not one of the engine's: a material's, or a plugin's
    size_t rsAt = 0, csAt = 0;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4];
        if (len > key.size() - q - 8) return;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE && len == 8) rsAt = q + 8;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS && len == 20) csAt = q + 8;
        q += 8 + len;
    }
    if (!rsAt || !csAt) return;
    UINT64 h = *(const UINT64*)&key[rsAt];
    std::vector<BYTE> blob, mine;
    AcquireSRWLockShared(&s_lock);
    auto rt = s_liveRsBytes.find(h);
    if (rt != s_liveRsBytes.end()) blob = rt->second;
    ReleaseSRWLockShared(&s_lock);
    if (blob.empty()) return;                      // made before Glidepath saw it: nothing to compare
    typedef HRESULT (WINAPI* PFN_DES)(LPCVOID, SIZE_T, REFIID, void**);
    static PFN_DES des = (PFN_DES)GetProcAddress(GetModuleHandleA("d3d12.dll"), "D3D12CreateVersionedRootSignatureDeserializer");
    ID3D12VersionedRootSignatureDeserializer* ds = NULL;
    if (!des || FAILED(des(blob.data(), blob.size(), IID_PPV_ARGS(&ds))) || !ds) return;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* d = ds->GetUnconvertedRootSignatureDesc();
    // more constant buffers than LibRootSig knows how to lay out: that says nothing about the game's rule for the others
    if (s_lib[it->second].counts.cbs > 16) { ds->Release(); return; }
    int fits = 0;
    for (int r = 0; r < LIB_RULES; ++r)
        if (d && d->Version == D3D_ROOT_SIGNATURE_VERSION_1_1 && LibRootSig(s_lib[it->second].counts, r, d->Desc_1_1, mine) && mine == blob) fits |= 1 << r;
    s_libRules &= fits;
    if (!s_libRules)
    {
        ds->Release();
        InterlockedExchange(&s_libState, LIB_OFF);
        PLOG("AHEAD LIBRARY: off - this game lays out its compute shaders differently (after %d that matched)", s_libMatches);
        return;
    }
    ++s_libMatches; s_libRsOk.insert(h);
    if (s_libMatches < 3 || s_libRsOk.size() < 2 || (s_libRules & (s_libRules - 1))) { ds->Release(); return; }
    const int rule = s_libRules == 1 ? 0 : 1;

    // proven: the same request with each shader and its root signature put in
    std::unordered_map<std::string, UINT64> known;   // counts -> root signature
    int bad = 0;
    for (int i = 0; i < (int)s_lib.size(); ++i)
    {
        LibShader& l = s_lib[i];
        std::string ck((const char*)&l.counts, sizeof(l.counts));
        auto k = known.find(ck);
        if (k == known.end())
        {
            UINT64 rh = 0;
            if (LibRootSig(l.counts, rule, d->Desc_1_1, mine))
            {
                rh = Fnv(mine.data(), mine.size()) ^ (UINT64)mine.size();
                AcquireSRWLockExclusive(&s_lock);
                if (!s_liveRsBytes.count(rh)) s_liveRsBytes.emplace(rh, mine);
                ReleaseSRWLockExclusive(&s_lock);
            }
            k = known.emplace(ck, rh).first;
        }
        if (!k->second) { ++bad; continue; }
        l.key = key;
        memcpy(&l.key[rsAt], &k->second, 8); memcpy(&l.key[csAt], l.dg.data(), 16); memcpy(&l.key[csAt + 16], &l.size, 4);
        s_libKeys.insert(l.key); s_libJobs.push_back(i);
    }
    ds->Release();
    s_libLeft = LIB_THREADS;
    { LARGE_INTEGER n; QueryPerformanceCounter(&n); s_libT0 = n.QuadPart; }
    InterlockedExchange(&s_libState, LIB_BUILDING);
    PLOG("AHEAD LIBRARY: the layout rule gave the game's own root signature %d times out of %d - building %zu of the engine's compute pipelines (rule %d, %zu shapes, %d without one)",
         s_libMatches, s_libMatches, s_libJobs.size(), rule, known.size(), bad);
    for (int i = 0; i < LIB_THREADS; ++i)
    {
        HANDLE t = CreateThread(NULL, 0, LibBuildWorker, (LPVOID)(INT_PTR)i, 0, NULL);
        if (t) CloseHandle(t); else InterlockedDecrement(&s_libLeft);
    }
}

// Every compute pipeline the game asks for, until the rule is decided.
static void LibNote(const std::string& dg, const std::string& key)
{
    LONG st = s_libState;
    if (st != LIB_READING && st != LIB_CHECKING) return;
    AcquireSRWLockExclusive(&s_libLock);
    if (s_libState == LIB_READING) { if (s_libEarly.size() < 4096) s_libEarly.emplace_back(dg, key); }
    else LibCheckLocked(dg, key);
    ReleaseSRWLockExclusive(&s_libLock);
}

// ----------------------------------------------------------------------------
// The engine's own graphics passes, from the same file ([Shaders] AheadLibraryGraphics) - GLIDEPATH 0.7.8
// ----------------------------------------------------------------------------
//  High on Life, first launch, 2026-12-12: the game builds its list of 10,000 pipelines at the title screen, but 41 of
//  the 55 pipelines its frames then waited for were the engine's own full-screen passes (lights, shadows, reflections,
//  post-processing) - 444 ms on the first frame of the world, 55 and 28 ms after it. The file has their vertex and pixel
//  shaders, not the states they are drawn with. They aren't needed: once a vertex + pixel shader pair has been built, the
//  NVIDIA driver makes the same pair with any other formats, blending or depth state in 0.02 ms (13 ms median, 100 ms
//  longest without; after the same pixel shader with another vertex shader: 4 ms median - so the pair has to be right).
//  Which pairs the engine uses isn't in the file either: every vertex shader whose outputs fit the pixel shader's inputs
//  is a candidate - the ones from the same source file, the ones the game has been seen using and plain full-screen ones
//  first. The pipelines made here are let go at once: it is the driver's cache that keeps the work. As with the compute
//  ones, the root signature rule (the standard 4.2x one) must give the game's own three times first.
struct GfxSig { std::string name; UINT32 idx, type, reg; BYTE mask; };
struct GfxShader { std::string dg; UINT32 size = 0; UeCounts counts; std::vector<int> maps; std::vector<GfxSig> in, out; int attrs = 0; };
static int s_gfxWant = 0;                                        // [Shaders] AheadLibraryGraphics
static int s_gfxPost = 0;                                        // [Shaders] AheadPostMaterials
static volatile LONG s_gfxState = LIB_OFF;
static std::vector<GfxShader> s_gfxVs, s_gfxPs, s_gfxGs;         // filled by the reading thread, read-only once checking starts
static std::unordered_map<std::string, int> s_gfxVsBy, s_gfxPsBy, s_gfxGsBy;
static std::vector<std::vector<int>> s_gfxFits;                  // pixel shader -> vertex shaders that fit
static SRWLOCK s_gfxLock = SRWLOCK_INIT;                         // everything below
static std::vector<std::pair<std::string, std::string>> s_gfxEarly;   // two digests and the key, asked for while the file was being read
static std::unordered_set<int> s_gfxVsUsed;                      // vertex shaders the game has asked for, with any pixel shader
static std::unordered_set<UINT64> s_gfxRsOk;
static std::deque<UINT64> s_gfxJobs;                             // (geometry shader + 1) << 32 | vertex shader << 16 | pixel shader
static std::unordered_set<UINT64> s_gfxQueued, s_gfxDone;
static std::unordered_map<UINT32, UINT64> s_gfxRs;               // constant buffers of the GS + 1, VS and PS, 8 bits each -> root signature
static std::string s_gfxTemplate;                                // one of the game's own requests, for the parts that don't matter
static std::vector<BYTE> s_gfxLike;                              // and its root signature (static samplers, flags)
static int s_gfxMatches = 0;
static volatile LONG s_gfxBuilt, s_gfxFailed, s_gfxFailRun, s_gfxAsked, s_gfxSlow, s_gfxTotal;
static double s_gfxMs = 0, s_gfxMax = 0;
static LONGLONG s_gfxT0;
static const int GFX_PER_PS = 6;                                 // candidates built for each pixel shader before the game shows more

static bool GfxReadSig(const std::vector<BYTE>& c, const char* tag, std::vector<GfxSig>& out)
{
    const size_t lead = tag[3] == '5' ? 4 : 0, step = 24 + lead;   // OSG5 (geometry shaders): the stream number in front
    const size_t size = c.size(); UINT32 chunks; memcpy(&chunks, &c[28], 4);
    for (UINT32 k = 0; k < chunks && 36 + (size_t)k * 4 <= size; ++k)
    {
        UINT32 off; memcpy(&off, &c[32 + (size_t)k * 4], 4);
        if ((size_t)off + 16 > size || memcmp(&c[off], tag, 4) != 0) continue;
        UINT32 len, n; memcpy(&len, &c[off + 4], 4); memcpy(&n, &c[off + 8], 4);
        if ((size_t)off + 8 + len > size || n > 64 || 8 + (size_t)n * step > len) return false;
        const BYTE* p = &c[off + 8];
        for (UINT32 i = 0; i < n; ++i)
        {
            UINT32 e[6]; memcpy(e, p + 8 + (size_t)i * step + lead, 24);   // name, index, system value, type, register, masks
            if (e[0] >= len || !memchr(p + e[0], 0, len - e[0])) return false;
            out.push_back({ (const char*)p + e[0], e[1], e[3], e[4], (BYTE)(e[5] & 255) });
        }
        return true;
    }
    return false;                                                 // shader model 6 stores them differently: not covered
}

static void GfxAdd(UeShader& u, int stage)                        // the reading thread
{
    GfxShader g; char dg[16]; Digest(u.code.data(), u.code.size(), dg);
    g.dg.assign(dg, 16); g.size = (UINT32)u.code.size(); g.counts = u.counts; g.maps = u.maps;
    auto& by = stage == 1 ? s_gfxVsBy : stage == 2 ? s_gfxGsBy : s_gfxPsBy; auto& list = stage == 1 ? s_gfxVs : stage == 2 ? s_gfxGs : s_gfxPs;
    auto f = by.find(g.dg);
    if (f != by.end()) { auto& m = list[f->second].maps; m.insert(m.end(), g.maps.begin(), g.maps.end()); return; }
    if (g.counts.cbs > 16 || g.counts.nSpaces || list.size() >= 65535) return;
    if (!GfxReadSig(u.code, "ISGN", g.in) || !GfxReadSig(u.code, stage == 2 ? "OSG5" : "OSGN", g.out)) return;
    for (auto& s : g.in) if (_strnicmp(s.name.c_str(), "SV_", 3) != 0) ++g.attrs;
    by.emplace(g.dg, (int)list.size());
    AcquireSRWLockExclusive(&s_aheadLock);
    s_aheadShader.emplace(g.dg, std::move(u.code));               // where BuildFromKey looks; kept for the session
    ReleaseSRWLockExclusive(&s_aheadLock);
    list.push_back(std::move(g));
}

// Out of the project's materials (AheadPostMaterials): these only go with the shaders of their own material
static bool GfxOfProject(const GfxShader& g) { return !g.maps.empty() && g.maps[0] >= UE_PROJECT_MAP; }

static bool GfxFits(const GfxShader& v, const GfxShader& p)
{
    if (GfxOfProject(v) || GfxOfProject(p))
    {
        bool same = false;
        for (int a : v.maps) for (int b : p.maps) same |= a == b;
        if (!same) return false;
    }
    static const char* own[] = { "SV_IsFrontFace", "SV_SampleIndex", "SV_PrimitiveID", "SV_Coverage" };   // not from the vertex shader
    for (auto& i : p.in)
    {
        bool skip = false;
        for (auto* o : own) if (!_stricmp(i.name.c_str(), o)) skip = true;
        if (skip) continue;
        bool hit = false;
        for (auto& o : v.out)
            if (o.idx == i.idx && !_stricmp(o.name.c_str(), i.name.c_str()))
            { hit = o.reg == i.reg && o.type == i.type && !(i.mask & ~o.mask); break; }
        if (!hit) return false;
    }
    return true;
}

// The layout the engine makes for a vertex + pixel shader (FD3D12RootSignatureDesc, binding tier 3); gsCbs < 0: no geometry shader
static bool GfxRootSig(int gsCbs, UINT vsCbs, UINT psCbs, const D3D12_ROOT_SIGNATURE_DESC1& like, std::vector<BYTE>& blob)
{
    typedef HRESULT (WINAPI* PFN_SER)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
    static PFN_SER ser = (PFN_SER)GetProcAddress(GetModuleHandleA("d3d12.dll"), "D3D12SerializeVersionedRootSignature");
    if (!ser || vsCbs > 16 || psCbs > 16 || gsCbs > 16) return false;
    D3D12_ROOT_PARAMETER1 par[7 + 48] = {}; D3D12_DESCRIPTOR_RANGE1 rg[7] = {}; UINT n = 0;
    auto table = [&](D3D12_DESCRIPTOR_RANGE_TYPE t, UINT count, D3D12_DESCRIPTOR_RANGE_FLAGS fl, D3D12_SHADER_VISIBILITY vis)
    {
        rg[n] = { t, count, 0, 0, fl, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND };
        par[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; par[n].DescriptorTable = { 1, &rg[n] }; par[n].ShaderVisibility = vis; ++n;
    };
    const D3D12_DESCRIPTOR_RANGE_FLAGS VOL = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE,
                                       SRV = VOL | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE,
                                       UAV = VOL | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
    const D3D12_SHADER_VISIBILITY PS = D3D12_SHADER_VISIBILITY_PIXEL, VS = D3D12_SHADER_VISIBILITY_VERTEX;
    table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 64, SRV, PS);
    table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 16, VOL, PS);
    table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 16, UAV, PS);
    table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 64, SRV, VS);
    table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 16, VOL, VS);
    if (gsCbs >= 0)
    {
        table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 64, SRV, D3D12_SHADER_VISIBILITY_GEOMETRY);
        table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 16, VOL, D3D12_SHADER_VISIBILITY_GEOMETRY);
    }
    auto cbvs = [&](UINT count, D3D12_SHADER_VISIBILITY vis)
    {
        for (UINT i = 0; i < count; ++i, ++n)
        { par[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; par[n].Descriptor = { i, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC }; par[n].ShaderVisibility = vis; }
    };
    cbvs(psCbs, PS); cbvs(vsCbs, VS);
    if (gsCbs > 0) cbvs((UINT)gsCbs, D3D12_SHADER_VISIBILITY_GEOMETRY);
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {}; d.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    d.Desc_1_1 = like; d.Desc_1_1.NumParameters = n; d.Desc_1_1.pParameters = par;
    if (gsCbs >= 0) d.Desc_1_1.Flags &= ~D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;
    ID3DBlob* b = NULL; ID3DBlob* e = NULL;
    HRESULT hr = ser(&d, &b, &e);
    if (e) e->Release();
    if (FAILED(hr) || !b) { if (b) b->Release(); return false; }
    blob.assign((const BYTE*)b->GetBufferPointer(), (const BYTE*)b->GetBufferPointer() + b->GetBufferSize());
    b->Release();
    return true;
}

struct GfxRsDesc   // a root signature's description, alive as long as this is
{
    ID3D12VersionedRootSignatureDeserializer* ds = NULL; const D3D12_ROOT_SIGNATURE_DESC1* d = NULL;
    GfxRsDesc(const std::vector<BYTE>& blob)
    {
        typedef HRESULT (WINAPI* PFN_DES)(LPCVOID, SIZE_T, REFIID, void**);
        static PFN_DES des = (PFN_DES)GetProcAddress(GetModuleHandleA("d3d12.dll"), "D3D12CreateVersionedRootSignatureDeserializer");
        if (!des || blob.empty() || FAILED(des(blob.data(), blob.size(), IID_PPV_ARGS(&ds))) || !ds) return;
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = ds->GetUnconvertedRootSignatureDesc();
        if (v && v->Version == D3D_ROOT_SIGNATURE_VERSION_1_1) d = &v->Desc_1_1;
    }
    ~GfxRsDesc() { if (ds) ds->Release(); }
};

// The pair as a request: the game's own one with the shaders, their root signature and plain states put in
static bool GfxKey(UINT64 job, std::string& key)
{
    const GfxShader& v = s_gfxVs[(job >> 16) & 0xFFFF]; const GfxShader& p = s_gfxPs[job & 0xFFFF];
    const GfxShader* g = job >> 32 ? &s_gfxGs[(size_t)(job >> 32) - 1] : NULL;
    const int gsCbs = g ? (int)g->counts.cbs : -1;
    UINT64 rs = 0; bool gsIn = false;
    const UINT32 rk = (UINT32)(gsCbs + 1) << 16 | (UINT32)v.counts.cbs << 8 | p.counts.cbs;
    AcquireSRWLockExclusive(&s_gfxLock);
    auto it = s_gfxRs.find(rk);
    if (it == s_gfxRs.end())
    {
        GfxRsDesc like(s_gfxLike); std::vector<BYTE> blob;
        if (like.d && GfxRootSig(gsCbs, v.counts.cbs, p.counts.cbs, *like.d, blob))
        {
            rs = Fnv(blob.data(), blob.size()) ^ (UINT64)blob.size();
            AcquireSRWLockExclusive(&s_lock);
            if (!s_liveRsBytes.count(rs)) s_liveRsBytes.emplace(rs, blob);
            ReleaseSRWLockExclusive(&s_lock);
        }
        s_gfxRs.emplace(rk, rs);
    }
    else rs = it->second;
    ReleaseSRWLockExclusive(&s_gfxLock);
    if (!rs) return false;
    key.clear();
    const std::string& t = s_gfxTemplate;
    for (size_t q = 0; q + 8 <= t.size(); )
    {
        UINT type = *(const UINT*)&t[q]; UINT32 len = *(const UINT32*)&t[q + 4];
        std::string pay = t.substr(q + 8, len); q += 8 + (size_t)len;
        switch (type)
        {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: pay.clear(); Put64(pay, rs); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: pay = v.dg; Put32(pay, v.size); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: pay = p.dg; Put32(pay, p.size); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: if (g) { pay = g->dg; Put32(pay, g->size); gsIn = true; } break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
        {
            pay.clear(); Put32(pay, (UINT32)v.attrs); UINT32 at = 0;
            for (auto& e : v.in)
            {
                if (_strnicmp(e.name.c_str(), "SV_", 3) == 0) continue;
                Put32(pay, (UINT32)e.name.size()); pay += e.name; Put32(pay, e.idx);
                Put32(pay, e.type == 1 ? DXGI_FORMAT_R32G32B32A32_UINT : e.type == 2 ? DXGI_FORMAT_R32G32B32A32_SINT : DXGI_FORMAT_R32G32B32A32_FLOAT);
                Put32(pay, 0); Put32(pay, at); Put32(pay, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA); Put32(pay, 0); at += 16;
            }
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
        {
            D3D12_BLEND_DESC bd; memset(&bd, 0, sizeof(bd));
            for (auto& r : bd.RenderTarget)
            {
                r.SrcBlend = r.SrcBlendAlpha = D3D12_BLEND_ONE; r.DestBlend = r.DestBlendAlpha = D3D12_BLEND_ZERO;
                r.BlendOp = r.BlendOpAlpha = D3D12_BLEND_OP_ADD; r.LogicOp = D3D12_LOGIC_OP_NOOP; r.RenderTargetWriteMask = 15;
            }
            pay.assign((const char*)&bd, sizeof(bd)); break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:
            if (pay.size() < 16) return false;
            memset(&pay[0], 0, 8); *(UINT*)&pay[8] = D3D12_COMPARISON_FUNC_ALWAYS; memset(&pay[12], 0, 4);   // test, write and stencil off
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 && pay.size() >= sizeof(D3D12_DEPTH_STENCIL_DESC1))
                memset(&pay[offsetof(D3D12_DEPTH_STENCIL_DESC1, DepthBoundsTestEnable)], 0, 4);
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2 && pay.size() >= sizeof(D3D12_DEPTH_STENCIL_DESC2))
                memset(&pay[offsetof(D3D12_DEPTH_STENCIL_DESC2, DepthBoundsTestEnable)], 0, 4);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: pay.assign(pay.size(), '\0'); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: { DXGI_SAMPLE_DESC sd = { 1, 0 }; pay.assign((const char*)&sd, sizeof(sd)); break; }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: { UINT tri = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; pay.assign((const char*)&tri, 4); break; }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
        {
            D3D12_RT_FORMAT_ARRAY rf; memset(&rf, 0, sizeof(rf));
            for (auto& o : p.out)
                if (!_stricmp(o.name.c_str(), "SV_Target") && o.idx < 8)
                {
                    rf.RTFormats[o.idx] = o.type == 1 ? DXGI_FORMAT_R32G32B32A32_UINT : o.type == 2 ? DXGI_FORMAT_R32G32B32A32_SINT : DXGI_FORMAT_R16G16B16A16_FLOAT;
                    if (o.idx + 1 > rf.NumRenderTargets) rf.NumRenderTargets = o.idx + 1;
                }
            pay.assign((const char*)&rf, sizeof(rf)); break;
        }
        }
        Put32(key, type); Put32(key, (UINT32)pay.size()); key += pay;
    }
    if (g && !gsIn) { Put32(key, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS); Put32(key, 20); key += g->dg; Put32(key, g->size); }
    return true;
}

static DWORD WINAPI GfxWorker(LPVOID arg)
{
    const int me = (int)(INT_PTR)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"Glidepath engine shaders");
    int idle = 0; bool told = false;
    while (!s_aheadStop && s_gfxState == LIB_BUILDING)
    {
        // as for the compute ones: what a frame may be waiting for goes first, and two threads are enough next to a menu
        if (s_gameCompilingFg > 0 || (me >= 2 && s_gameCompiling == 0)) { Sleep(5); if (me >= 2 && ++idle > 24000) break; continue; }
        UINT64 job = 0; bool have = false;
        AcquireSRWLockExclusive(&s_gfxLock);
        if (!s_gfxJobs.empty()) { job = s_gfxJobs.front(); s_gfxJobs.pop_front(); have = true; }
        ReleaseSRWLockExclusive(&s_gfxLock);
        if (!have)
        {
            if (me == 0 && !told)
            {
                told = true;
                LARGE_INTEGER n; QueryPerformanceCounter(&n);
                PLOG("AHEAD GRAPHICS: list done %.1f s after it started - %ld shader pairs built ahead, %ld failed", (n.QuadPart - s_gfxT0) / (double)s_freq, s_gfxBuilt, s_gfxFailed);
            }
            Sleep(100); continue;                                // the game may still show a vertex shader not seen before
        }
        idle = 0;
        std::string key; const char* why = "layout"; HRESULT hr = E_FAIL; ID3D12PipelineState* pso = NULL;
        if (GfxKey(job, key)) hr = BuildFromKey(key, &pso, &why);
        if (SUCCEEDED(hr) && pso)
        {
            pso->Release();
            AcquireSRWLockExclusive(&s_gfxLock); s_gfxDone.insert(job); ReleaseSRWLockExclusive(&s_gfxLock);
            InterlockedIncrement(&s_gfxBuilt); InterlockedExchange(&s_gfxFailRun, 0);
        }
        else
        {
            if (InterlockedIncrement(&s_gfxFailed) <= 3) PLOG("AHEAD GRAPHICS: a pair couldn't be built (%s, 0x%08lX)", why, (unsigned long)hr);
            if (hr == E_OUTOFMEMORY || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
                InterlockedIncrement(&s_gfxFailRun) >= 24)
            {
                if (InterlockedExchange(&s_gfxState, LIB_OFF) != LIB_OFF)
                    PLOG("AHEAD GRAPHICS: stopped after %ld built (0x%08lX)", s_gfxBuilt, (unsigned long)hr);
                break;
            }
        }
    }
    return 0;
}

// Every pixel shader a vertex shader fits, in front of the rest: the game has just been seen using it. Lock held.
static void GfxQueueVs(int v)
{
    int n = 0;
    for (int p = (int)s_gfxPs.size() - 1; p >= 0; --p)
    {
        bool fits = false;
        for (int f : s_gfxFits[p]) if (f == v) { fits = true; break; }
        UINT64 job = (UINT64)v << 16 | (UINT64)p;
        if (fits && s_gfxQueued.insert(job).second) { s_gfxJobs.push_front(job); ++n; }
    }
    InterlockedAdd(&s_gfxTotal, n);
}

static void GfxStartLocked()
{
    struct Cand { int rank; UINT64 job; };
    std::vector<Cand> all; all.reserve(s_gfxPs.size() * GFX_PER_PS);
    int none = 0;
    for (int p = 0; p < (int)s_gfxPs.size(); ++p)
    {
        const GfxShader& P = s_gfxPs[p]; std::vector<std::pair<double, int>> c;
        for (int v : s_gfxFits[p])
        {
            const GfxShader& V = s_gfxVs[v]; bool same = s_gfxVsUsed.count(v) != 0;
            for (int a : V.maps) for (int b : P.maps) same |= a == b;
            // a full-screen pass has a position and a texture coordinate per corner, or only a position
            c.push_back({ (same ? 0 : 1000) + 100 * fabs(V.attrs - 1.6) + 10 * (double)V.in.size() + (double)V.out.size(), v });
        }
        // passes drawn into a volume's slices (volumetric fog, translucency lighting): a geometry shader picks the slice.
        // The pixel shaders no vertex shader fits, and the ones from the same source file as a geometry shader
        std::vector<std::pair<double, UINT64>> gc;
        for (size_t g = 0; g < s_gfxGs.size(); ++g)
        {
            const GfxShader& G = s_gfxGs[g]; bool same = false;
            for (int a : G.maps) for (int b : P.maps) same |= a == b;
            if ((!same && !c.empty()) || !GfxFits(G, P)) continue;
            for (size_t v = 0; v < s_gfxVs.size(); ++v)
            {
                const GfxShader& V = s_gfxVs[v]; bool near_ = s_gfxVsUsed.count((int)v) != 0;
                if (!GfxFits(V, G)) continue;
                for (int a : V.maps) for (int b : G.maps) near_ |= a == b;
                for (int a : V.maps) for (int b : P.maps) near_ |= a == b;
                gc.push_back({ (near_ ? 0 : 1000) + (same ? 0 : 500) + 10 * fabs((double)V.out.size() - (double)G.in.size()), (UINT64)(g + 1) << 32 | (UINT64)v << 16 | (UINT64)p });
            }
        }
        std::sort(gc.begin(), gc.end());
        for (int i = 0; i < (int)gc.size() && i < GFX_PER_PS; ++i) all.push_back({ i, gc[i].second });
        if (c.empty()) { if (gc.empty()) ++none; continue; }
        std::sort(c.begin(), c.end());
        for (int i = 0; i < (int)c.size() && i < GFX_PER_PS; ++i) all.push_back({ GfxOfProject(P) ? i - 1 : i, (UINT64)c[i].second << 16 | (UINT64)p });
    }
    std::stable_sort(all.begin(), all.end(), [](const Cand& a, const Cand& b) { return a.rank < b.rank; });
    // the game's own full-screen effects (few, and known to be right), each pixel shader's best candidate, then everything the vertex shaders already in use fit, then the rest
    auto add = [](UINT64 job) { if (s_gfxQueued.insert(job).second) { s_gfxJobs.push_back(job); InterlockedIncrement(&s_gfxTotal); } };
    size_t i = 0;
    for (; i < all.size() && all[i].rank <= 0; ++i) add(all[i].job);
    for (int p = 0; p < (int)s_gfxPs.size(); ++p) for (int v : s_gfxFits[p]) if (s_gfxVsUsed.count(v)) add((UINT64)v << 16 | (UINT64)p);
    for (; i < all.size(); ++i) add(all[i].job);
    LARGE_INTEGER n; QueryPerformanceCounter(&n); s_gfxT0 = n.QuadPart;
    InterlockedExchange(&s_gfxState, LIB_BUILDING);
    PLOG("AHEAD GRAPHICS: the layout rule gave the game's own root signature %d times out of %d - building %zu pairs (%zu vertex, %zu pixel, %zu geometry shaders, %d pixel shaders without a partner, %zu vertex shaders seen in use)",
         s_gfxMatches, s_gfxMatches, s_gfxJobs.size(), s_gfxVs.size(), s_gfxPs.size(), s_gfxGs.size(), none, s_gfxVsUsed.size());
    for (int t = 0; t < LIB_THREADS; ++t)
    {
        HANDLE h = CreateThread(NULL, 0, GfxWorker, (LPVOID)(INT_PTR)t, 0, NULL);
        if (h) CloseHandle(h);
    }
}

// One of the game's own graphics pipelines. Lock held.
static void GfxSeenLocked(const std::string& a, const std::string& b, const std::string& key)
{
    auto v = s_gfxVsBy.find(a); const std::string* other = &b;
    if (v == s_gfxVsBy.end()) { v = s_gfxVsBy.find(b); other = &a; }
    if (v == s_gfxVsBy.end()) return;
    if (s_gfxVsUsed.insert(v->second).second && s_gfxState == LIB_BUILDING) GfxQueueVs(v->second);
    if (s_gfxState != LIB_CHECKING) return;
    auto p = s_gfxPsBy.find(*other);
    if (p == s_gfxPsBy.end()) return;
    UINT64 h = 0; int parts = 0;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4];
        if (len > key.size() - q - 8) return;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE && len == 8) h = *(const UINT64*)&key[q + 8];
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS ||
            type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS ||
            type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) ++parts;
        q += 8 + (size_t)len;
    }
    if (!h || parts != 5) return;
    std::vector<BYTE> blob, mine;
    AcquireSRWLockShared(&s_lock);
    auto rt = s_liveRsBytes.find(h);
    if (rt != s_liveRsBytes.end()) blob = rt->second;
    ReleaseSRWLockShared(&s_lock);
    if (blob.empty()) return;                                    // made before Glidepath saw it: nothing to compare
    GfxRsDesc d(blob);
    if (!d.d || !GfxRootSig(-1, s_gfxVs[v->second].counts.cbs, s_gfxPs[p->second].counts.cbs, *d.d, mine) || mine != blob)
    {
        InterlockedExchange(&s_gfxState, LIB_OFF);
        PLOG("AHEAD GRAPHICS: off - this game lays out its graphics shaders differently (after %d that matched)", s_gfxMatches);
        return;
    }
    ++s_gfxMatches; s_gfxRsOk.insert(h);
    if (s_gfxMatches < 3 || s_gfxRsOk.size() < 2) return;
    s_gfxTemplate = key; s_gfxLike = blob;
    GfxStartLocked();
}

// Every vertex + pixel (+ geometry) pipeline the game asks for. True when this pair has been built ahead: the driver has it ready,
// so it is made the normal way at once instead of standing in for it.
static bool GfxNote(const std::vector<ShaderRef>& sh, const std::string& key)
{
    LONG st = s_gfxState;
    if (sh.size() == 3)
    {
        if (st != LIB_BUILDING) return false;
        int v = -1, p = -1, g = -1;
        for (auto& s : sh)
        {
            auto x = s_gfxVsBy.find(s.digest); if (x != s_gfxVsBy.end()) { v = x->second; continue; }
            x = s_gfxPsBy.find(s.digest); if (x != s_gfxPsBy.end()) { p = x->second; continue; }
            x = s_gfxGsBy.find(s.digest); if (x != s_gfxGsBy.end()) g = x->second;
        }
        if (v < 0 || p < 0 || g < 0) return false;
        AcquireSRWLockExclusive(&s_gfxLock);
        bool made = s_gfxDone.count((UINT64)(g + 1) << 32 | (UINT64)v << 16 | (UINT64)p) != 0;
        ReleaseSRWLockExclusive(&s_gfxLock);
        return made;
    }
    if (sh.size() != 2) return false;
    const std::string &a = sh[0].digest, &b = sh[1].digest;
    if (st == LIB_READING)
    {
        AcquireSRWLockExclusive(&s_gfxLock);
        if (s_gfxState == LIB_READING) { if (s_gfxEarly.size() < 20000) s_gfxEarly.emplace_back(a + b, key); }
        else if (s_gfxState != LIB_OFF) GfxSeenLocked(a, b, key);
        ReleaseSRWLockExclusive(&s_gfxLock);
        return false;
    }
    if (st != LIB_CHECKING && st != LIB_BUILDING) return false;
    // these maps don't change any more: most of a game's pipelines are its materials' and stop here
    auto v = s_gfxVsBy.find(a); auto p = s_gfxPsBy.find(b);
    if (v == s_gfxVsBy.end()) { v = s_gfxVsBy.find(b); p = s_gfxPsBy.find(a); }
    if (v == s_gfxVsBy.end()) return false;
    bool done = false;
    AcquireSRWLockExclusive(&s_gfxLock);
    GfxSeenLocked(a, b, key);
    if (p != s_gfxPsBy.end()) done = s_gfxDone.count((UINT64)v->second << 16 | (UINT64)p->second) != 0;
    ReleaseSRWLockExclusive(&s_gfxLock);
    // a driver that doesn't reuse the work (never seen on NVIDIA): back to stand-ins
    return done && !(s_gfxSlow >= 3 && s_gfxSlow * 3 > s_gfxAsked);
}

static void GfxServed(double ms)
{
    AcquireSRWLockExclusive(&s_gfxLock);
    LONG n = ++s_gfxAsked;
    s_gfxMs += ms; if (ms > s_gfxMax) s_gfxMax = ms;
    if (ms > 8) ++s_gfxSlow;
    ReleaseSRWLockExclusive(&s_gfxLock);
    if (n <= 100) PLOG("AHEAD GRAPHICS: the game asked for a pair built ahead (%ld so far), made in %.2f ms", n, ms);
}

static void GfxRead()                                            // the reading thread, once everything is in
{
    if (!s_gfxWant) return;
    std::vector<std::vector<int>> fit(s_gfxPs.size()); size_t fits = 0;
    for (size_t p = 0; p < s_gfxPs.size(); ++p)
        for (size_t v = 0; v < s_gfxVs.size(); ++v) if (GfxFits(s_gfxVs[v], s_gfxPs[p])) { fit[p].push_back((int)v); ++fits; }
    const bool any = fits != 0;
    PLOG("AHEAD GRAPHICS: %zu vertex and %zu pixel shaders of the engine's own passes read, %zu pairs fit%s", s_gfxVs.size(), s_gfxPs.size(), fits, any ? "" : " - off");
    AcquireSRWLockExclusive(&s_gfxLock);
    s_gfxFits.swap(fit);
    InterlockedExchange(&s_gfxState, any ? LIB_CHECKING : LIB_OFF);
    if (any) for (auto& e : s_gfxEarly) GfxSeenLocked(e.first.substr(0, 16), e.first.substr(16), e.second);
    s_gfxEarly.clear(); s_gfxEarly.shrink_to_fit();
    ReleaseSRWLockExclusive(&s_gfxLock);
}

static void GfxStatus()
{
    if (!s_gfxBuilt) return;
    PLOG("AHEAD GRAPHICS: %ld of %ld pairs built ahead, %ld failed | the game asked for %ld of them: %.1f ms in all, longest %.2f ms",
         s_gfxBuilt, s_gfxTotal, s_gfxFailed, s_gfxAsked, s_gfxMs, s_gfxMax);
}

static DWORD WINAPI LibReadThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"Glidepath engine shaders");
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    std::vector<UeShader> v; std::string where, why;
    if (!UeGlobalShaders(s_libPaks, v, where, why))
    {
        InterlockedExchange(&s_libState, LIB_OFF);
        InterlockedExchange(&s_gfxState, LIB_OFF);
        PLOG("AHEAD LIBRARY: off - %s", why.c_str());
        return 0;
    }
    std::vector<LibShader> lib; std::unordered_map<std::string, int> by; size_t bytes = 0;
    for (auto& u : v)
    {
        int cbs = 0;
        if (u.counts.vendor) continue;             // built through the vendor's own library: the plain pipeline isn't the same one
        if (u.code.size() < 32) continue;
        const int stage = ShaderStageAndCbs(u.code.data(), u.code.size(), &cbs);
        if ((stage != 5 && !(s_gfxWant && (stage == 0 || stage == 1 || stage == 2))) || !DxbcChecksumOk(u.code.data(), u.code.size())) continue;
        if (stage != 5) { GfxAdd(u, stage); continue; }
        LibShader l; char dg[16]; Digest(u.code.data(), u.code.size(), dg);
        l.dg.assign(dg, 16); l.size = (UINT32)u.code.size(); l.counts = u.counts;
        if (!by.emplace(l.dg, (int)lib.size()).second) continue;
        bytes += u.code.size();
        AcquireSRWLockExclusive(&s_aheadLock);
        s_aheadShader.emplace(l.dg, std::move(u.code));      // where BuildFromKey looks; kept for the session
        ReleaseSRWLockExclusive(&s_aheadLock);
        lib.push_back(std::move(l));
    }
    QueryPerformanceCounter(&b);
    PLOG("AHEAD LIBRARY: %zu of the engine's compute shaders (%.0f MB) read from %s in %.1f s", lib.size(), bytes / 1048576.0, where.c_str(), (b.QuadPart - a.QuadPart) / (double)s_freq);
    AcquireSRWLockExclusive(&s_libLock);
    s_lib.swap(lib); s_libBy.swap(by);
    InterlockedExchange(&s_libState, s_lib.empty() ? LIB_OFF : LIB_CHECKING);
    for (auto& e : s_libEarly) LibCheckLocked(e.first, e.second);
    s_libEarly.clear(); s_libEarly.shrink_to_fit();
    ReleaseSRWLockExclusive(&s_libLock);
    if (s_gfxPost)
    {
        QueryPerformanceCounter(&a);
        const size_t v0 = s_gfxVs.size(), p0 = s_gfxPs.size();
        if (!UeFullscreenShaders(s_libPaks, v, where, why)) PLOG("AHEAD GRAPHICS: no full-screen effects of the game's own materials - %s", why.c_str());
        else
        {
            for (auto& u : v)
            {
                int cbs = 0; const int stage = u.counts.vendor || u.code.size() < 32 ? -1 : ShaderStageAndCbs(u.code.data(), u.code.size(), &cbs);
                if ((stage == 0 || stage == 1) && DxbcChecksumOk(u.code.data(), u.code.size())) GfxAdd(u, stage);
            }
            QueryPerformanceCounter(&b);
            PLOG("AHEAD GRAPHICS: full-screen effects of the game's own materials: %zu vertex and %zu pixel shaders read from %s in %.2f s", s_gfxVs.size() - v0, s_gfxPs.size() - p0, where.c_str(),
                 (b.QuadPart - a.QuadPart) / (double)s_freq);
        }
    }
    GfxRead();
    return 0;
}

static void LibInit(const char* ini)
{
    s_libWant = GetPrivateProfileIntA("Shaders", "AheadLibrary", 0, ini) ? 1 : 0;
    if (!s_libWant || !s_cfg.hold) return;
    s_gfxWant = GetPrivateProfileIntA("Shaders", "AheadLibraryGraphics", 0, ini) ? 1 : 0;
    s_gfxPost = s_gfxWant && GetPrivateProfileIntA("Shaders", "AheadPostMaterials", 0, ini) ? 1 : 0;
    // <Project>\Binaries\Win64\game.exe -> <Project>\Content\Paks
    DWORD n = GetModuleFileNameW(NULL, s_libPaks, MAX_PATH);
    for (int up = 0; up < 3 && n; ++up) { wchar_t* sl = wcsrchr(s_libPaks, L'\\'); if (!sl) { n = 0; break; } *sl = 0; }
    if (!n || n >= MAX_PATH || wcscat_s(s_libPaks, L"\\Content\\Paks") != 0 || GetFileAttributesW(s_libPaks) == INVALID_FILE_ATTRIBUTES)
    { PLOG("AHEAD LIBRARY: off - no Content\\Paks folder next to this game"); return; }
    InterlockedExchange(&s_libState, LIB_READING);
    if (s_gfxWant) InterlockedExchange(&s_gfxState, LIB_READING);
    HANDLE t = CreateThread(NULL, 0, LibReadThread, NULL, 0, NULL);
    if (t) CloseHandle(t); else { InterlockedExchange(&s_libState, LIB_OFF); InterlockedExchange(&s_gfxState, LIB_OFF); }
}

static void LibServed(const std::string& key)
{
    if (s_libState != LIB_BUILDING) return;        // the key list doesn't change any more
    if (!s_libKeys.count(key)) return;
    LONG n = InterlockedIncrement(&s_libUsed);
    if (n <= 100) PLOG("AHEAD LIBRARY: the game asked for one built ahead (%ld so far)", n);
}

static void AheadStatus()
{
    GfxStatus();
    if (s_libBuilt) PLOG("AHEAD LIBRARY: %ld of %zu built ahead, the game had %ld first, %ld failed | the game asked for %ld", s_libBuilt, s_libJobs.size(), s_libHad, s_libFailed, s_libUsed);
    if (!s_ahead) return;
    if (s_aheadLiveOnly)
    {
        PLOG("AHEAD (live compute): %ld shaders found (%ld unpacked) | %d cbv + %d binding + %d shape layouts (%d off-shape) | built %ld (%ld queued by shape), game had first %ld, failed %ld, no layout %ld | used %ld | %ld scans (%s)",
             s_guessShaders, s_guessUnpacked, s_liveLayouts, s_liveBindLayouts, s_liveShapeLayouts, s_liveShapeOutliers, s_guessBuilt, s_guessByShape, s_guessHad, s_guessFailed, s_guessNoLayout, s_guessUsed, s_aheadPasses,
             s_aheadScanning ? "still scanning" : "scan finished");
        if (s_csFileLoaded)
            PLOG("AHEAD FILE: %ld shaders | %ld pipelines queued, %ld still waiting for their layout, %ld skipped", s_csFileLoaded, s_csFileQueued, s_csFileWaiting, s_csFileSkipped);
        return;
    }
    PLOG("AHEAD: shaders found in memory %ld of %zu (%ld unpacked from compressed copies) | recipes ready %ld | built ahead %ld, the game had first %ld, failed %ld | %ld scans (%s)",
         s_aheadFound, s_aheadSize.size(), s_aheadUnpacked, s_aheadReady, s_aheadBuilt, s_aheadHad, s_aheadFailed, s_aheadPasses,
         s_aheadScanning ? "still scanning" : "scan finished");
    if (s_aheadCompute)
        PLOG("AHEAD: unrecorded compute shaders found %ld (%ld unpacked from compressed copies) | pipelines guessed and built %ld, the game had first %ld, failed %ld, no layout known %ld | the game then asked for %ld of them",
             s_guessShaders, s_guessUnpacked, s_guessBuilt, s_guessHad, s_guessFailed, s_guessNoLayout, s_guessUsed);
}

// GLIDEPATH 0.6.9: make the pipeline recipe for a file shader whose layout is now known. Caller holds s_aheadLock.
static void AheadFileMakeLocked(UINT32 i, const std::string& prefix, const std::string& suffix, std::vector<int>& out)
{
    if (i >= s_csFileDone.size() || s_csFileDone[i]) return;
    s_csFileDone[i] = 1;
    InterlockedDecrement(&s_csFileWaiting);
    const FileCs& e = s_csFileEnt[i];
    std::string dg((const char*)&s_csFile[e.off + 4], 16);
    if (s_recipes.size() >= s_recipes.capacity() || s_aheadShader.count(dg) || s_liveLearnSeen.count(dg)) return;
    Recipe r; r.missing = 0; r.seconds = 0; r.compute = true; r.guess = true;
    r.key = prefix;
    Put32(r.key, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS); Put32(r.key, 20); r.key.append(dg); Put32(r.key, e.len);
    r.key += suffix;
    s_guessKeys.insert(r.key);
    s_aheadShader.emplace(dg, std::vector<BYTE>(s_csFile + e.off, s_csFile + e.off + e.len));
    out.push_back((int)s_recipes.size());
    s_recipes.push_back(std::move(r));
    InterlockedIncrement(&s_csFileQueued);
}

static void AheadFileFlushLocked(std::unordered_map<UINT64, std::vector<UINT32>>& m, UINT64 key, const std::string& prefix,
                                 const std::string& suffix, std::vector<int>& out)
{
    auto it = m.find(key);
    if (it == m.end()) return;
    std::vector<UINT32> v = std::move(it->second);
    m.erase(it);
    for (UINT32 i : v) AheadFileMakeLocked(i, prefix, suffix, out);
}

static DWORD WINAPI AheadFileThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"Glidepath build-ahead file");
    HANDLE fh = CreateFileA(s_csFilePath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (fh == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER li = {}; GetFileSizeEx(fh, &li);
    size_t size = (size_t)li.QuadPart;
    HANDLE map = li.QuadPart >= 8 && li.QuadPart <= (2ll << 30) ? CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
    const BYTE* view = map ? (const BYTE*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0) : NULL;
    CloseHandle(fh);
    if (map) CloseHandle(map);                                   // the view keeps the mapping (kept for the session)
    if (!view) { PLOG("AHEAD FILE: %s is unreadable", s_csFilePath); return 0; }
    if (memcmp(view, "GPCS", 4) != 0) { PLOG("AHEAD FILE: %s isn't a compute shader file", s_csFilePath); UnmapViewOfFile(view); return 0; }
    UINT32 count = *(const UINT32*)(view + 4);
    std::vector<FileCs> ent;
    ent.reserve(count < 1000000 ? count : 1000000);
    for (size_t q = 8; q + 4 <= size && ent.size() < count; )
    {
        UINT32 len = *(const UINT32*)(view + q);
        if (len < 32 || q + 4 + len > size) break;
        ent.push_back({ (UINT32)(q + 4), len });
        q += 4 + len;
    }
    AcquireSRWLockExclusive(&s_aheadLock);
    s_csFile = view; s_csFileEnt.swap(ent); s_csFileDone.assign(s_csFileEnt.size(), 1);
    ReleaseSRWLockExclusive(&s_aheadLock);
    LONG known = 0, seen = 0, bad = 0, waiting = 0;
    std::vector<int> ready;
    for (UINT32 i = 0; i < (UINT32)s_csFileEnt.size() && !s_aheadStop; ++i)
    {
        const BYTE* c = &s_csFile[s_csFileEnt[i].off]; UINT32 len = s_csFileEnt[i].len;
        if (memcmp(c, "DXBC", 4) != 0 || *(const UINT32*)(c + 24) != len || !DxbcChecksumOk(c, len)) { ++bad; continue; }
        std::string dg((const char*)c + 4, 16);
        AcquireSRWLockShared(&s_lock);
        bool rec = s_knownShader.count(dg) != 0;              // recorded: the recording builds it
        ReleaseSRWLockShared(&s_lock);
        if (rec) { ++known; continue; }
        int cbs = 0; UINT64 bindHash = 0, shape = 0;
        if (ShaderStageAndCbs(c, len, &cbs, &bindHash, &shape) != 5) { ++bad; continue; }
        AcquireSRWLockExclusive(&s_aheadLock);
        if (!s_guessSeen.insert(dg).second || s_liveLearnSeen.count(dg)) { ++seen; ReleaseSRWLockExclusive(&s_aheadLock); continue; }
        const std::string* pre = NULL; const std::string* suf = NULL;
        if (bindHash)
        {
            auto it = s_bindLayouts.find(bindHash);
            if (it != s_bindLayouts.end() && it->second.ready && !it->second.conflict) { pre = &it->second.prefix; suf = &it->second.suffix; }
        }
        if (!pre && shape)
        {
            auto it = s_shapeLayouts.find(shape);
            const ShapeCand* b = it != s_shapeLayouts.end() && it->second.ready ? ShapeBest(it->second) : NULL;
            if (b) { pre = &b->prefix; suf = &b->suffix; }
        }
        // No guess by constant-buffer count here: at the start only a couple of those are known and they
        // fit few shaders (harness 2026-12-06: 87 of 1384 file pipelines failed that way). A file shader
        // waits for its exact binding or shape layout instead.
        (void)cbs;
        s_csFileDone[i] = 0;
        InterlockedIncrement(&s_csFileWaiting);
        if (pre) AheadFileMakeLocked(i, *pre, *suf, ready);
        else
        {
            ++waiting;
            if (shape) s_csFileByShape[shape].push_back(i);
            if (bindHash) s_csFileByBind[bindHash].push_back(i);
        }
        ReleaseSRWLockExclusive(&s_aheadLock);
        if (ready.size() >= 64 || (i + 1 == (UINT32)s_csFileEnt.size() && !ready.empty()))
        {
            AcquireSRWLockExclusive(&s_abLock);
            for (int idx : ready) s_guessQueue.push_back(idx);
            ReleaseSRWLockExclusive(&s_abLock);
            WakeAllConditionVariable(&s_abCv);
            ready.clear();
        }
    }
    if (!ready.empty())
    {
        AcquireSRWLockExclusive(&s_abLock);
        for (int idx : ready) s_guessQueue.push_back(idx);
        ReleaseSRWLockExclusive(&s_abLock);
        WakeAllConditionVariable(&s_abCv);
    }
    InterlockedExchange(&s_csFileLoaded, (LONG)s_csFileEnt.size());
    InterlockedExchange(&s_csFileSkipped, known + seen + bad);
    PLOG("AHEAD FILE: %zu compute shaders in %s at %.1f s | queued at once %ld, waiting for their layout %ld | skipped: recorded already %ld, found in memory first %ld, not usable %ld",
         s_csFileEnt.size(), s_csFilePath, AheadSecs(), s_csFileQueued, waiting, known, seen, bad);
    return 0;
}

// Lazily start live recipe-less compute build-ahead once the game has confirmed a consistent
// compute layout (by constant-buffer count or DXIL PSV0 resource-binding signature) at runtime.
static void AheadStartLive()
{
    if (InterlockedExchange(&s_liveStarted, 1) != 0) return;
    int cbvLayouts = 0, bindLayouts = 0;
    AcquireSRWLockExclusive(&s_aheadLock);
    if (s_ahead || s_aheadStop) { ReleaseSRWLockExclusive(&s_aheadLock); return; }
    s_recipes.reserve(GUESS_MAX);
    cbvLayouts = s_liveLayouts;
    bindLayouts = s_liveBindLayouts;
    s_aheadLiveOnly = 1;
    s_ahead = 1;
    InterlockedExchange(&s_aheadScanning, 1);
    { LARGE_INTEGER n; QueryPerformanceCounter(&n); s_aheadT0 = n.QuadPart; }
    ReleaseSRWLockExclusive(&s_aheadLock);
    int buildThreads = AutoThreads(4, 2, 4);   // guesses are capped at 4 concurrent workers
    if (s_aheadDuring && s_aheadDuringThreads > buildThreads) buildThreads = s_aheadDuringThreads;   // 0.8.0: more of them during the game's compile screen
    else s_aheadDuringThreads = 0;
    int scanThreads = s_aheadScanThreads > 0 ? s_aheadScanThreads : AutoThreads(4, 4, 4);
    if (scanThreads > 4) scanThreads = 4;
    s_aheadScanThreads = scanThreads;
    PLOG("AHEAD (live compute): started without a recipe file (%d cbv, %d binding layouts learned) - %d build threads, %d scan threads",
         cbvLayouts, bindLayouts, buildThreads, scanThreads);
    HANDLE t = CreateThread(NULL, 0, AheadScanThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    for (int i = 0; i < buildThreads; ++i) { t = CreateThread(NULL, 0, AheadBuildWorker, NULL, 0, NULL); if (t) CloseHandle(t); }
    if (s_csFilePath[0] && GetFileAttributesA(s_csFilePath) != INVALID_FILE_ATTRIBUTES)
    { t = CreateThread(NULL, 0, AheadFileThread, NULL, 0, NULL); if (t) CloseHandle(t); }
}

// GLIDEPATH 0.6.9: a resource shape's layout is now known - every waiting shader of that shape
// (whatever its exact bindings) gets its pipeline queued. Caller holds s_aheadLock exclusively.
static void AheadFlushShapeWaitLocked(UINT64 shape, const ShapeCand& lay, std::vector<int>& outIdxs)
{
    AheadFileFlushLocked(s_csFileByShape, shape, lay.prefix, lay.suffix, outIdxs);
    for (auto it = s_bindWait.begin(); it != s_bindWait.end(); )
    {
        auto& list = it->second;
        for (size_t i = 0; i < list.size(); )
        {
            PendingGuess& pg = list[i];
            if (pg.shape != shape) { ++i; continue; }
            s_bindWaitBytes = s_bindWaitBytes >= pg.code.size() ? s_bindWaitBytes - pg.code.size() : 0;
            if (s_recipes.size() < s_recipes.capacity() && !s_aheadShader.count(pg.dg) && !s_liveLearnSeen.count(pg.dg))
            {
                UINT32 sz = (UINT32)pg.code.size();
                Recipe r; r.missing = 0; r.seconds = 0; r.compute = true; r.guess = true;
                r.key = lay.prefix;
                Put32(r.key, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS); Put32(r.key, 20); r.key.append(pg.dg); Put32(r.key, sz);
                r.key += lay.suffix;
                s_guessKeys.insert(r.key);
                s_aheadShader.emplace(pg.dg, std::move(pg.code));
                outIdxs.push_back((int)s_recipes.size());
                s_recipes.push_back(std::move(r));
                InterlockedDecrement(&s_guessNoLayout);
                InterlockedIncrement(&s_guessByShape);
            }
            list[i] = std::move(list.back());
            list.pop_back();
        }
        if (list.empty()) it = s_bindWait.erase(it); else ++it;
    }
}

// Promote any previously scanned DXIL compute shaders that were waiting for this binding layout.
// Caller holds s_aheadLock exclusively.
static void AheadFlushBindWaitLocked(UINT64 bindHash, const ComputeLayout& lay, std::vector<int>& outIdxs)
{
    AheadFileFlushLocked(s_csFileByBind, bindHash, lay.prefix, lay.suffix, outIdxs);
    auto it = s_bindWait.find(bindHash);
    if (it == s_bindWait.end()) return;
    std::vector<PendingGuess> list = std::move(it->second);
    s_bindWait.erase(it);
    for (auto& pg : list)
    {
        if (s_bindWaitBytes >= pg.code.size()) s_bindWaitBytes -= pg.code.size();
        else s_bindWaitBytes = 0;
        if (s_recipes.size() >= s_recipes.capacity() || s_aheadShader.count(pg.dg) || s_liveLearnSeen.count(pg.dg))
            continue;
        UINT32 sz = (UINT32)pg.code.size();
        Recipe r; r.missing = 0; r.seconds = 0; r.compute = true; r.guess = true;
        r.key = lay.prefix;
        Put32(r.key, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS); Put32(r.key, 20); r.key.append(pg.dg); Put32(r.key, sz);
        r.key += lay.suffix;
        s_guessKeys.insert(r.key);
        s_aheadShader.emplace(pg.dg, std::move(pg.code));
        int idx = (int)s_recipes.size();
        s_recipes.push_back(std::move(r));
        outIdxs.push_back(idx);
        InterlockedDecrement(&s_guessNoLayout);
    }
}

// Learn the engine's compute pipeline template (prefix + CS + suffix) keyed by constant-buffer
// count and (for DXIL SM6) full sorted PSV0 resource-binding signature.
static void AheadLearnCompute(const std::string& key, const BYTE* cs, size_t csLen, const std::string& dg)
{
    if (s_aheadStop || !s_aheadCompute || (!s_ahead && !s_async && !s_aheadWant)) return;
    if (!cs || csLen < 32) return;
    // Fast check before walking subobjects or parsing shader declarations
    AcquireSRWLockShared(&s_aheadLock);
    bool seen = s_liveLearnSeen.count(dg) != 0;
    ReleaseSRWLockShared(&s_aheadLock);
    if (seen) return;

    size_t csStart = std::string::npos, csEnd = 0;
    UINT64 rsHash = 0;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q];
        UINT32 len = *(const UINT32*)&key[q + 4];
        if (q + 8 + len > key.size()) return;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS && len >= 20 && *(const UINT32*)&key[q + 8 + 16]) { csStart = q; csEnd = q + 8 + len; }
        else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE && len == 8)
            rsHash = *(const UINT64*)&key[q + 8];
        else if ((type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS ||
                  type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS ||
                  type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS ||
                  type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) && len >= 20 && *(const UINT32*)&key[q + 8 + 16])
            return;   // graphics pipeline, not compute
        q += 8 + len;
    }
    if (csStart == std::string::npos || !rsHash) return;

    int cbs = 0;
    UINT64 bindHash = 0, shape = 0;
    if (ShaderStageAndCbs(cs, csLen, &cbs, &bindHash, &shape) != 5 || cbs < 0 || cbs > 64) return;
    std::string prefix = key.substr(0, csStart);
    std::string suffix = key.substr(csEnd);

    bool startLive = false, stopLive = false;
    int cbvConf = 0, bindConf = 0;
    std::vector<int> flushed;
    AcquireSRWLockExclusive(&s_aheadLock);
    if (s_liveLearnSeen.insert(dg).second)
    {
        ComputeLayout& cl = s_layouts[cbs];
        if (!cl.locked && !cl.conflict)
        {
            if (cl.hits == 0)
            {
                cl.prefix = prefix;
                cl.suffix = suffix;
                cl.hits = 1;
                ++s_liveTotalHits;
                if (s_liveConfirmed >= 2 && s_liveConflicts == 0 && !s_layoutHave[cbs])
                {
                    s_layoutHave[cbs] = true;
                    ++s_liveLayouts;
                }
            }
            else if (cl.prefix == prefix && cl.suffix == suffix)
            {
                ++cl.hits;
                ++s_liveTotalHits;
                if (cl.hits == 2) ++s_liveConfirmed;
                if (!s_layoutHave[cbs] && cl.hits >= 2)
                {
                    s_layoutHave[cbs] = true;
                    ++s_liveLayouts;
                }
            }
            else
            {
                if (s_layoutHave[cbs]) { s_layoutHave[cbs] = false; --s_liveLayouts; }
                cl.conflict = true;
                ++s_liveConflicts;
            }
        }

        if (bindHash)
        {
            auto it = s_bindLayouts.find(bindHash);
            if (it != s_bindLayouts.end() || s_bindLayouts.size() < BIND_LAYOUT_MAX)
            {
                ComputeLayout& bl = it != s_bindLayouts.end() ? it->second : s_bindLayouts[bindHash];
                if (!bl.locked && !bl.conflict)
                {
                    if (bl.hits == 0)
                    {
                        bl.prefix = prefix;
                        bl.suffix = suffix;
                        bl.hits = 1;
                        ++s_liveBindTotalHits;
                        if (s_liveBindConfirmed >= 2 && s_liveBindConflicts == 0 && !bl.ready)
                        {
                            bl.ready = true;
                            ++s_liveBindLayouts;
                            AheadFlushBindWaitLocked(bindHash, bl, flushed);
                        }
                    }
                    else if (bl.prefix == prefix && bl.suffix == suffix)
                    {
                        ++bl.hits;
                        ++s_liveBindTotalHits;
                        if (bl.hits == 2) ++s_liveBindConfirmed;
                        if (!bl.ready && bl.hits >= 2)
                        {
                            bl.ready = true;
                            ++s_liveBindLayouts;
                            AheadFlushBindWaitLocked(bindHash, bl, flushed);
                        }
                        if (bl.hits == 2 && s_liveBindConfirmed == 2 && s_liveBindConflicts == 0)
                        {
                            for (auto& kv : s_bindLayouts)
                            {
                                if (!kv.second.ready && !kv.second.conflict && kv.second.hits == 1)
                                {
                                    kv.second.ready = true;
                                    ++s_liveBindLayouts;
                                    AheadFlushBindWaitLocked(kv.first, kv.second, flushed);
                                }
                            }
                        }
                    }
                    else
                    {
                        if (bl.ready) { bl.ready = false; --s_liveBindLayouts; }
                        bl.conflict = true;
                        ++s_liveBindConflicts;
                        auto wit = s_bindWait.find(bindHash);
                        if (wit != s_bindWait.end())
                        {
                            for (auto& pg : wit->second)
                                s_bindWaitBytes = s_bindWaitBytes >= pg.code.size() ? s_bindWaitBytes - pg.code.size() : 0;
                            s_bindWait.erase(wit);
                        }
                    }
                }
            }
        }

        if (shape)
        {
            auto it = s_shapeLayouts.find(shape);
            if (it != s_shapeLayouts.end() || s_shapeLayouts.size() < BIND_LAYOUT_MAX)
            {
                ShapeLayout& sl = it != s_shapeLayouts.end() ? it->second : s_shapeLayouts[shape];
                ShapeCand* hit = NULL;
                for (auto& c : sl.c) if (c.prefix == prefix && c.suffix == suffix) { hit = &c; break; }
                if (!hit && sl.c.size() < SHAPE_CANDS) { sl.c.push_back({ prefix, suffix, 0 }); hit = &sl.c.back(); }
                else if (!hit)
                {
                    const ShapeCand* best = ShapeBest(sl); ShapeCand* low = NULL;
                    for (auto& c : sl.c) if (&c != best && (!low || c.hits < low->hits)) low = &c;
                    if (low && low->hits <= 1) { low->prefix = prefix; low->suffix = suffix; low->hits = 0; hit = low; }
                }
                if (hit)
                {
                    ++hit->hits; ++sl.total; ++s_liveShapeTotalHits;
                    const ShapeCand* b = ShapeBest(sl);
                    int others = sl.total - b->hits, second = 0;
                    for (auto& c : sl.c) if (&c != b && c.hits > second) second = c.hits;
                    if (b == hit && hit->hits == 2) ++s_liveShapeConfirmed;
                    if (b != hit) ++s_liveShapeOutliers;
                    bool trusted = s_liveShapeConfirmed >= 2 && s_liveShapeOutliers * 8 <= s_liveShapeTotalHits;
                    bool ready = second * 4 <= b->hits && (b->hits >= 2 || (trusted && others == 0));
                    if (ready && !sl.ready) { ++s_liveShapeLayouts; sl.ready = true; AheadFlushShapeWaitLocked(shape, *b, flushed); }
                    else if (!ready && sl.ready) { --s_liveShapeLayouts; sl.ready = false; }
                    if (hit->hits == 2 && s_liveShapeConfirmed == 2 && trusted)
                    {
                        // two shapes confirmed and little disagreement: shapes seen once become usable too
                        for (auto& kv : s_shapeLayouts)
                        {
                            if (kv.second.ready || kv.second.c.size() != 1) continue;
                            kv.second.ready = true; ++s_liveShapeLayouts;
                            AheadFlushShapeWaitLocked(kv.first, kv.second.c[0], flushed);
                        }
                    }
                }
            }
        }

        bool cbsBad = s_liveConflicts > s_liveConfirmed + 4;
        bool bindBad = s_liveBindTotalHits == 0 || (s_liveBindConflicts > s_liveBindConfirmed + 4);
        bool shapeBad = s_liveShapeTotalHits == 0 || s_liveShapeOutliers * 4 > s_liveShapeTotalHits;
        if (s_aheadLiveOnly && cbsBad && bindBad && shapeBad)
        {
            stopLive = (InterlockedExchange(&s_aheadStop, 1) == 0);
            if (stopLive) { s_bindWait.clear(); s_bindWaitBytes = 0; s_csFileByShape.clear(); s_csFileByBind.clear(); cbvConf = s_liveConflicts; bindConf = s_liveBindConflicts; }
        }

        bool cbsReady = s_liveConfirmed >= 1 && s_liveTotalHits >= 4 && s_liveConflicts <= s_liveConfirmed;
        bool bindReady = s_liveBindConfirmed >= 1 && s_liveBindTotalHits >= 4 && s_liveBindConflicts <= s_liveBindConfirmed;
        bool shapeReady = s_liveShapeConfirmed >= 1 && s_liveShapeTotalHits >= 4 && s_liveShapeOutliers * 4 <= s_liveShapeTotalHits;
        startLive = !s_ahead && !s_aheadStop && !s_liveStarted && (s_async || s_aheadWant) && (cbsReady || bindReady || shapeReady);
    }
    ReleaseSRWLockExclusive(&s_aheadLock);

    if (!flushed.empty() && !s_aheadStop)
    {
        AcquireSRWLockExclusive(&s_abLock);
        for (int idx : flushed) s_guessQueue.push_back(idx);
        ReleaseSRWLockExclusive(&s_abLock);
        WakeAllConditionVariable(&s_abCv);
    }
    if (stopLive)
    {
        WakeAllConditionVariable(&s_abCv);
        PLOG("AHEAD (live compute): stopped - this engine's compute root signatures vary per shader (%d cbv / %d binding conflicts)", cbvConf, bindConf);
    }
    else if (startLive) AheadStartLive();
}

static void AheadInit(const char* ini, const char* dir)
{
    LibInit(ini);
    s_ahead = GetPrivateProfileIntA("Shaders", "Ahead", 0, ini) ? 1 : 0;
    s_aheadWant = s_ahead;
    s_aheadCompute = GetPrivateProfileIntA("Shaders", "AheadCompute", 1, ini) ? 1 : 0;
    s_aheadScanThreads = GetPrivateProfileIntA("Shaders", "AheadScanThreads", 0, ini);   // 0 = automatic
    if (s_aheadScanThreads < 1 || s_aheadScanThreads > 32) s_aheadScanThreads = AutoThreads(4, 8, 8);   // 12+: 8, 8: 2, 4-6: 1
    {
        char fp[MAX_PATH] = "";
        GetPrivateProfileStringA("Shaders", "AheadComputeFile", "glidepath_compute_shaders.bin", fp, sizeof(fp), ini);
        if (fp[0] && strcmp(fp, "0") != 0)
        {
            bool isAbs = fp[0] == '\\' || fp[0] == '/' || (fp[0] && fp[1] == ':');
            _snprintf_s(s_csFilePath, sizeof(s_csFilePath), _TRUNCATE, "%s%s", isAbs ? "" : dir, fp);
        }
    }
    s_aheadDuring = GetPrivateProfileIntA("Shaders", "AheadDuringCompile", 0, ini) == 1 ? 1 : 0;
    s_msgGame = GetPrivateProfileIntA("Shaders", "PreloadMessageGame", 0, ini) == 1 ? 1 : 0;
    if (s_msgGame) PLOG("SHADERS: PreloadMessageGame = 1 - the shader message also counts the pipelines the game itself compiles");
    s_aheadDuringThreads = GetPrivateProfileIntA("Shaders", "AheadThreads", 0, ini);
    if (s_aheadDuringThreads < 0 || s_aheadDuringThreads > 16) s_aheadDuringThreads = 0;
    if (s_aheadDuring) PLOG("AHEAD: AheadDuringCompile = 1 - the build-ahead keeps going while the game compiles on background threads%s", s_aheadDuringThreads > 4 ? ", on more threads" : "");
    if (!s_ahead) return;
    s_aheadThreads = GetPrivateProfileIntA("Shaders", "AheadThreads", 0, ini);
    s_aheadDump = GetPrivateProfileIntA("Shaders", "AheadDump", 0, ini) ? 1 : 0;
    s_aheadStopAt = GetPrivateProfileIntA("Shaders", "AheadStopAt", 0, ini);   // 0.7.8: percent, 0 = never
    if (s_aheadStopAt < 50 || s_aheadStopAt > 100) s_aheadStopAt = 0;
    _snprintf_s(s_aheadDumpPath, sizeof(s_aheadDumpPath), _TRUNCATE, "%sglidepath_badcopies.bin", dir);
    if (s_aheadDump) DeleteFileA(s_aheadDumpPath);
    if (s_aheadThreads <= 0 || s_aheadThreads > 64)
        s_aheadThreads = AutoThreads(3, 4, 16);   // 12+: all but two (4-16), 8: 2, 6: 2, 4: 1
    char path[MAX_PATH]; _snprintf_s(path, sizeof(path), _TRUNCATE, "%sglidepath_recipes.bin", dir);
    FILE* f = NULL;
    if (fopen_s(&f, path, "rb") || !f) { PLOG("AHEAD: no glidepath_recipes.bin - %s", s_aheadCompute ? "will learn compute layouts live" : "nothing to build ahead"); s_ahead = 0; return; }
    _fseeki64(f, 0, SEEK_END); long long size = _ftelli64(f); _fseeki64(f, 0, SEEK_SET);
    if (size < 16 || size > (1ll << 30)) { fclose(f); PLOG("AHEAD: glidepath_recipes.bin is unreadable"); s_ahead = 0; return; }
    s_recipeBuf.resize((size_t)size);
    size_t got = fread(s_recipeBuf.data(), 1, (size_t)size, f);
    fclose(f);
    const BYTE* b = s_recipeBuf.data();
    if (got != (size_t)size || memcmp(b, "GPRCP001", 8) != 0) { PLOG("AHEAD: glidepath_recipes.bin isn't a recipe file"); s_ahead = 0; return; }
    UINT64 exe = *(const UINT64*)(b + 8);
    if (exe != s_exeSize && !s_testIgnoreExe)
    {
        PLOG("AHEAD: the recipes were made for another version of the game (exe %llu bytes, this one %llu) - not used",
             (unsigned long long)exe, (unsigned long long)s_exeSize);
        s_ahead = 0; return;
    }
    int nCompute = 0;
    for (size_t q = 16; q + 5 <= (size_t)size; )
    {
        char kind = (char)b[q]; UINT32 len = *(const UINT32*)(b + q + 1);
        if (q + 5 + len > (size_t)size) break;
        const BYTE* pay = b + q + 5;
        if (kind == 'R' && len >= 8) s_aheadRs[*(const UINT64*)pay] = { pay + 8, len - 8 };
        else if (kind == 'H' && len >= 20) s_aheadCrc[std::string((const char*)pay, 16)] = *(const UINT32*)(pay + 16);
        else if (kind == 'L' && len >= 12 && *(const UINT32*)pay <= 64)
        {
            UINT32 cb = *(const UINT32*)pay;
            UINT64 rs = *(const UINT64*)(pay + 4);
            UINT32 one = 1;
            ComputeLayout& cl = s_layouts[cb];
            cl.prefix.clear(); cl.suffix.clear();
            Put32(cl.prefix, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK); Put32(cl.prefix, 4); cl.prefix.append((const char*)&one, 4);
            Put32(cl.prefix, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE); Put32(cl.prefix, 8); Put64(cl.prefix, rs);
            cl.locked = true; cl.hits = 2;
            s_layoutHave[cb] = true;
        }
        else if (kind == 'P' && len >= 4)
        {
            Recipe r; r.seconds = *(const UINT32*)pay; r.key.assign((const char*)pay + 4, len - 4); r.missing = 0; r.compute = false; r.guess = false;
            int idx = (int)s_recipes.size();
            std::unordered_set<std::string> mine;
            for (size_t k = 0; k + 8 <= r.key.size(); )
            {
                UINT type = *(const UINT*)&r.key[k]; UINT32 ln = *(const UINT32*)&r.key[k + 4];
                SubInfo si;
                if (Info(type, si) && si.kind == K_SHADER && ln >= 20)
                {
                    UINT32 n = *(const UINT32*)&r.key[k + 8 + 16];
                    if (n)
                    {
                        std::string dg(&r.key[k + 8], 16);
                        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) r.compute = true;
                        if (mine.insert(dg).second) { s_aheadWants[dg].push_back(idx); s_aheadSize[dg] = n; ++r.missing; }
                    }
                }
                k += 8 + ln;
            }
            if (r.compute) ++nCompute;
            s_recipes.push_back(std::move(r));
        }
        q += 5 + len;
    }
    if (s_recipes.empty()) { PLOG("AHEAD: glidepath_recipes.bin holds no pipelines"); s_ahead = 0; return; }
    {
        int layouts = 0; for (bool b : s_layoutHave) layouts += b ? 1 : 0;
        PLOG("AHEAD: compute pipelines nobody recorded: %s (%d layouts in the recipe file%s)",
             s_aheadCompute ? "guessed and built too" : "off", layouts,
             s_aheadCompute ? ", plus live learning" : "");
    }
    s_recipes.reserve(s_recipes.size() + GUESS_MAX);   // guessed ones are added while threads read the list
    PLOG("AHEAD: on - %zu recipes (%d compute), %zu shaders to find in the game's memory, %zu root signatures | %d build threads, %d scan threads",
         s_recipes.size(), nCompute, s_aheadSize.size(), s_aheadRs.size(), s_aheadThreads, s_aheadScanThreads);
    InterlockedExchange(&s_aheadScanning, 1);
    { LARGE_INTEGER n; QueryPerformanceCounter(&n); s_aheadT0 = n.QuadPart; }
    HANDLE t = CreateThread(NULL, 0, AheadScanThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    for (int i = 0; i < s_aheadThreads; ++i) { t = CreateThread(NULL, 0, AheadBuildWorker, NULL, 0, NULL); if (t) CloseHandle(t); }
}

// ----------------------------------------------------------------------------
// Interface (glidepath.cpp)
// ----------------------------------------------------------------------------
void PsoSetLog(PFN_Log fn) { s_log = fn; }

static void WaitLoaded();
// GLIDEPATH 0.7.4: root signatures the game itself has made this session (hashes)
void PsoLiveRootSigs(std::vector<UINT64>& out)
{
    AcquireSRWLockShared(&s_lock);
    for (auto& kv : s_liveRsBytes) out.push_back(kv.first);
    ReleaseSRWLockShared(&s_lock);
}
// GLIDEPATH 0.7.4: a shader container's own checksum holds (rtpso.cpp's recipe finds code in memory)
bool PsoDxbcOk(const BYTE* code, size_t size) { return DxbcChecksumOk(code, size); }
// GLIDEPATH 0.7.7: keyprobe.cpp ([Diagnostics] CacheKeyLog) - the root signature a pipeline request names, and the
// hash Glidepath tagged it with when it was made (PsoCreateRootSignature)
ID3D12RootSignature* PsoStreamRootSig(const D3D12_PIPELINE_STATE_STREAM_DESC* d)
{
    if (!d || !d->pPipelineStateSubobjectStream || !d->SizeInBytes) return NULL;
    const BYTE* p = (const BYTE*)d->pPipelineStateSubobjectStream;
    const BYTE* end = p + d->SizeInBytes;
    while (end - p >= (ptrdiff_t)sizeof(UINT))
    {
        SubInfo si;
        if (!Info(*(const UINT*)p, si) || (size_t)(end - p) < si.off + si.innerSize) return NULL;
        if (si.kind == K_ROOTSIG) return *(ID3D12RootSignature* const*)(p + si.off);
        p += si.size;
    }
    return NULL;
}
void PsoShaderDigest(const void* code, size_t n, char out[16]) { Digest(code, n, out); }
// the shaders a pipeline request names (keyprobe.cpp byte check)
int PsoStreamShaders(const D3D12_PIPELINE_STATE_STREAM_DESC* d, D3D12_SHADER_BYTECODE* out, int max)
{
    if (!d || !d->pPipelineStateSubobjectStream || !d->SizeInBytes) return 0;
    const BYTE* p = (const BYTE*)d->pPipelineStateSubobjectStream;
    const BYTE* end = p + d->SizeInBytes;
    int n = 0;
    while (end - p >= (ptrdiff_t)sizeof(UINT) && n < max)
    {
        SubInfo si;
        if (!Info(*(const UINT*)p, si) || (size_t)(end - p) < si.off + si.innerSize) break;
        if (si.kind == K_SHADER) memcpy(&out[n++], p + si.off, sizeof(D3D12_SHADER_BYTECODE));
        p += si.size;
    }
    return n;
}
// GLIDEPATH 0.7.8: [Diagnostics] CacheKeyLog salt test - Glidepath's rebuild of the game's stream from its key
// (what the preload and the warm-up build), with the root signature swapped for `rs`
HRESULT PsoRebuildWithRoot(const D3D12_PIPELINE_STATE_STREAM_DESC* game, ID3D12RootSignature* rs, std::string* built,
                           int* shadersFromGame, ID3D12PipelineState** out, const char** why)
{
    std::string key; std::vector<ShaderRef> sh; *why = "no key";
    if (!s_oCPS || !s_dev || !MakeKey(game, key, &sh)) return E_FAIL;
    t_rsOverride = rs; t_capture = built; t_gameShaders = &sh; t_fromGame = 0;
    HRESULT hr = BuildFromKey(key, out, why);
    if (shadersFromGame) *shadersFromGame = t_fromGame;
    t_rsOverride = NULL; t_capture = NULL; t_gameShaders = NULL;
    return hr;
}
PFN_CPS PsoOrigCPS() { return s_oCPS; }
// [Diagnostics] CacheKeyLog real-call test: did the last PsoCreateStream on this thread hand the game's own call to the
// driver (not served from the hold or a stand-in)? Cleared by reading.
bool PsoTakeWentToDriver() { bool v = t_wentToDriver; t_wentToDriver = false; return v; }
const char* PsoTakeAheadNote() { const char* v = t_aheadNote; t_aheadNote = ""; return v ? v : ""; }   // 0.8.1
ID3D12RootSignature* PsoRootSigObject(UINT64 h) { return RootSigFor(h); }
PFN_CRS PsoOrigCRS() { return s_oCRS; }
ID3D12Device* PsoMainDevice() { return s_dev; }
// the subobjects of a stream in order: type, where the inner value starts, its size, 1 = root signature, 2 = shader,
// 3 = cached blob, 0 = other; -1 if the stream can't be read
int PsoStreamWalk(const D3D12_PIPELINE_STATE_STREAM_DESC* d, UINT* type, size_t* off, size_t* size, int* kind, int max)
{
    if (!d || !d->pPipelineStateSubobjectStream) return -1;
    const BYTE* b = (const BYTE*)d->pPipelineStateSubobjectStream; size_t o = 0; int n = 0;
    while (o + sizeof(UINT) <= d->SizeInBytes && n < max)
    {
        UINT t = *(const UINT*)(b + o); SubInfo si;
        if (!Info(t, si) || o + si.off + si.innerSize > d->SizeInBytes) return -1;
        type[n] = t; off[n] = o + si.off; size[n] = si.innerSize;
        kind[n] = si.kind == K_ROOTSIG ? 1 : si.kind == K_SHADER ? 2 : si.kind == K_CACHED ? 3 : 0;
        ++n; o += si.size;
    }
    return n;
}

bool PsoRootSigHashOf(ID3D12RootSignature* rs, UINT64* h)
{
    UINT sz = sizeof(*h);
    return rs && SUCCEEDED(rs->GetPrivateData(GUID_GpRootSigHash, &sz, h)) && sz == sizeof(*h);
}

// GLIDEPATH 0.7.4: a root signature's blob by its hash, for rtpso.cpp's file
bool PsoRootSigBytes(UINT64 h, std::vector<BYTE>& out)
{
    WaitLoaded();
    AcquireSRWLockShared(&s_lock);
    bool ok = false;
    auto lt = s_liveRsBytes.find(h);
    if (lt != s_liveRsBytes.end() && !lt->second.empty()) { out = lt->second; ok = true; }
    else { auto ft = s_rsBytes.find(h); if (ft != s_rsBytes.end()) { out.assign(ft->second.p, ft->second.p + ft->second.n); ok = true; } }
    ReleaseSRWLockShared(&s_lock);
    return ok;
}

static DWORD WINAPI LoadThread(LPVOID) { LoadFile(); SetEvent(s_loaded); return 0; }

void PsoInit(const char* ini, const char* dir)
{
    s_cfg.record  = GetPrivateProfileIntA("Shaders", "Record", 1, ini) ? 1 : 0;
    s_cfg.preload = GetPrivateProfileIntA("Shaders", "Preload", 1, ini) ? 1 : 0;
    s_cfg.hold    = GetPrivateProfileIntA("Shaders", "Hold", 1, ini) ? 1 : 0;
    s_cfg.threads = GetPrivateProfileIntA("Shaders", "PreloadThreads", 0, ini);
    s_cfg.maxHeld = GetPrivateProfileIntA("Shaders", "MaxHeld", 60000, ini);
    { int mb = GetPrivateProfileIntA("Shaders", "MaxRecordingMB", 2048, ini); s_fileMax = (long long)(mb < 1 ? 2048 : mb > 4096 ? 4096 : mb) << 20; }
    if (s_cfg.threads < 0 || s_cfg.threads > 64) s_cfg.threads = 0;
    if (s_cfg.maxHeld < 0) s_cfg.maxHeld = 60000;
    s_cfg.after   = GetPrivateProfileIntA("Shaders", "PreloadAfter", PRELOAD_AFTER_GAME_PSOS, ini);
    if (s_cfg.after < 0) s_cfg.after = PRELOAD_AFTER_GAME_PSOS;
    s_neededFirst = GetPrivateProfileIntA("Shaders", "PreloadNeededFirst", 0, ini) == 1 && s_cfg.preload;
    if (s_neededFirst) { _snprintf_s(s_neededPath, sizeof(s_neededPath), _TRUNCATE, "%sglidepath_needed.bin", dir); NeedLoad(); }
    s_preSparePause = GetPrivateProfileIntA("Shaders", "TestSparePause", 0, ini);
    s_testIgnoreExe = GetPrivateProfileIntA("Shaders", "TestIgnoreExe", 0, ini);
    { LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); s_freq = fq.QuadPart; }
    s_async = GetPrivateProfileIntA("Shaders", "Async", 0, ini) ? 1 : 0;
    s_asyncWithMod = GetPrivateProfileIntA("Shaders", "AsyncWithD3D12Mod", 0, ini);
    s_asyncThreads = GetPrivateProfileIntA("Shaders", "AsyncThreads", 0, ini);
    if (s_asyncThreads <= 0 || s_asyncThreads > 64)
    {
        // Fast stand-in compilation on empty/cold caches while leaving the game enough of the CPU
        s_asyncAutoThreads = 1;
        s_asyncThreads = AutoThreads(3, 4, 12);
    }
    s_asyncPlayThreads = GetPrivateProfileIntA("Shaders", "AsyncPlayThreads", 2, ini);
    s_asyncMaxQueue = GetPrivateProfileIntA("Shaders", "AsyncMaxQueue", 256, ini);
    s_asyncCompute = GetPrivateProfileIntA("Shaders", "AsyncCompute", 0, ini) ? 1 : 0;
    s_asyncEffects = GetPrivateProfileIntA("Shaders", "AsyncEffects", 0, ini);   // 0.7.5
    if (s_asyncEffects < 0 || s_asyncEffects > 2) s_asyncEffects = s_asyncEffects < 0 ? 0 : 1;
    s_asyncGuard = GetPrivateProfileIntA("Shaders", "AsyncComputeGuard", 1, ini) ? 1 : 0;
    s_asyncBackground = GetPrivateProfileIntA("Shaders", "AsyncBackground", 0, ini) ? 1 : 0;
    s_asyncBgThreads = GetPrivateProfileIntA("Shaders", "AsyncBackgroundThreads", 0, ini);
    if (s_asyncBgThreads <= 0 || s_asyncBgThreads > 64) s_asyncBgThreads = AutoThreads(1, 4, 24);
    s_asyncBgMaxMB = GetPrivateProfileIntA("Shaders", "AsyncBackgroundMaxMB", 2048, ini);
    if (s_asyncBgMaxMB < 64) s_asyncBgMaxMB = 64;
    s_asyncAfterLoadMs = GetPrivateProfileIntA("Shaders", "AsyncAfterLoadMs", 3000, ini);
    if (s_asyncMaxQueue < 1) s_asyncMaxQueue = 256;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = f.QuadPart;
    _snprintf_s(s_path, sizeof(s_path), _TRUNCATE, "%sglidepath_pipelines.bin", dir);
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    GetFileAttributesExA(exe, GetFileExInfoStandard, &fa);
    s_exeSize = ((UINT64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    PLOG("config: [Shaders] Record = %d | Preload = %d | Hold = %d | PreloadThreads = %d (0 = auto) | MaxHeld = %d",
         s_cfg.record, s_cfg.preload, s_cfg.hold, s_cfg.threads, s_cfg.maxHeld);
    // Create s_loaded and start LoadThread BEFORE AheadInit so AheadScanThread waits on
    // a valid event handle and always sees s_fileBuf's final address range.
    s_loaded = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, LoadThread, NULL, 0, NULL);
    if (t) CloseHandle(t); else SetEvent(s_loaded);
    AheadInit(ini, dir);
#ifdef GP_DEV
    ScoutInit(ini, dir);
#endif
    if (s_cfg.record && (t = CreateThread(NULL, 0, WriterThread, NULL, 0, NULL))) CloseHandle(t);
}

// GLIDEPATH 0.4.1: stand-ins off when a d3d12.dll mod runs on Windows' own D3D12Core.
// RE4RS without its optional Agility SDK files (RE4RS\bin\D3D12) attaches its own
// objects to pipelines and, when one is replaced, calls into D3D12Core about the
// pipeline - a stand-in isn't a D3D12Core object, and D3D12Core crashes (reported
// on RE4 2026-12-01, reproduced by renaming that folder). With the Agility files
// RE4RS takes another path and stand-ins work.
static bool InSystemDir(const char* path)
{
    char sys[MAX_PATH]; UINT n = GetSystemDirectoryA(sys, MAX_PATH);
    return n && n < MAX_PATH && _strnicmp(path, sys, n) == 0 && (path[n] == '\\' || path[n] == '/');
}

static bool D3D12ModOnSystemCore(ID3D12Device* dev, char* mod, size_t modN)
{
    HMODULE core = NULL; char corePath[MAX_PATH] = "";
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)*(void**)dev, &core) || !GetModuleFileNameA(core, corePath, MAX_PATH))
        return false;
    // RE4 0.4.3: any D3D12Core. A replacement d3d12.dll (e.g. RE4RS, even with Agility SDK)
    // attaches its own objects to pipelines and can crash D3D12Core on a stand-in.
    HMODULE mods[1024]; DWORD need = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) return false;
    for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 1024; ++i)
    {
        char p[MAX_PATH];
        if (!GetModuleFileNameA(mods[i], p, MAX_PATH)) continue;
        const char* base = strrchr(p, '\\'); base = base ? base + 1 : p;
        if (_stricmp(base, "d3d12.dll") == 0 && !InSystemDir(p))
        { strncpy_s(mod, modN, p, _TRUNCATE); return true; }
    }
    return false;
}

void PsoGameQueueReady()
{
    if (InterlockedExchange(&s_gameReady, 1) == 0)
    {
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        InterlockedExchange64(&s_gameReadyAt, now.QuadPart);
        WakeAllConditionVariable(&s_abCv);
    }
}

static void WaitLoaded();
void PsoDeviceReady(ID3D12Device* dev, PFN_CPS oCPS, PFN_CRS oCRS)
{
    if (s_dev || !oCPS) return;
    WaitLoaded();   // the file check runs on its own thread at startup
    if (s_otherExe)
    {
        char old[MAX_PATH];
        _snprintf_s(old, sizeof(old), _TRUNCATE, "%s.old", s_path);
        MoveFileExA(s_path, old, MOVEFILE_REPLACE_EXISTING);
        PLOG("SHADERS: the game's exe changed since the pipelines were recorded (%llu -> %llu bytes) - old file kept as .old, recording anew",
             (unsigned long long)s_otherExe, (unsigned long long)s_exeSize);
        s_otherExe = 0;
    }
    dev->AddRef();
    AcquireSRWLockExclusive(&s_abLock);
    s_oCRS = oCRS; s_oCPS = oCPS; s_dev = dev;
    ReleaseSRWLockExclusive(&s_abLock);
    WakeAllConditionVariable(&s_abCv);
    PLOG("config: [Shaders] Async = %d | AsyncCompute = %d (guard %d) | AsyncThreads = %d (%d at once in play) | AsyncMaxQueue = %d | AsyncBackground = %d | AsyncAfterLoadMs = %d", s_async, s_asyncCompute, s_asyncGuard, s_asyncThreads, s_asyncPlayThreads, s_asyncMaxQueue, s_asyncBackground, s_asyncAfterLoadMs);
    if (s_async && !s_asyncWithMod)
    {
        char mod[MAX_PATH] = "";
        if (D3D12ModOnSystemCore(dev, mod, sizeof(mod)))
        {
            s_async = 0;
            PLOG("SHADERS: stand-in pipelines OFF - a d3d12.dll mod is loaded (%s); "
                 "stand-ins can crash alongside D3D12 wrapper mods ([Shaders] AsyncWithD3D12Mod = 1 forces them on). "
                 "Recording and preloading stay on.", mod);
        }
    }
    if (s_async)
    {
        AsyncPso* probe = new AsyncPso();
        s_proxyVt = *(void**)static_cast<ID3D12PipelineState*>(probe);
        probe->Release();
        s_aOrig = oCPS;
        if (AsyncInstall(dev))
        {
            for (int i = 0; i < s_asyncThreads; ++i)
            {
                HANDLE th = CreateThread(NULL, 0, AsyncWorker, NULL, 0, NULL);
                if (th) CloseHandle(th);
            }
            if (s_asyncBackground)   // 0.7.7: more threads for the game's background requests, at the lowest priority
            {
                for (int i = s_asyncThreads; i < s_asyncBgThreads; ++i)
                {
                    HANDLE th = CreateThread(NULL, 0, AsyncWorker, (LPVOID)1, 0, NULL);
                    if (th) CloseHandle(th);
                }
                PLOG("SHADERS: background stand-ins ON - the game's own background shader builds get a stand-in at once and are built on %d threads (up to %d MB of them waiting)",
                     s_asyncBgThreads > s_asyncThreads ? s_asyncBgThreads : s_asyncThreads, s_asyncBgMaxMB);
            }
        }
        else s_async = 0;
    }
    LARGE_INTEGER now; QueryPerformanceCounter(&now); s_t0 = now.QuadPart;
    HANDLE t = CreateThread(NULL, 0, PreloadStart, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

// The file is read once at startup, before the game's device exists; anything
// that touches what it filled in waits for it (it takes well under a second).
static void WaitLoaded() { if (s_loaded) WaitForSingleObject(s_loaded, INFINITE); }

HRESULT PsoCreateRootSignature(ID3D12Device* d, UINT node, const void* blob, SIZE_T len, REFIID riid, void** pp, PFN_CRS orig)
{
    WaitLoaded();
    HRESULT hr = orig(d, node, blob, len, riid, pp);
    if (FAILED(hr) || !pp || !*pp || !blob || !len) return hr;
    UINT64 h = Fnv(blob, len) ^ (UINT64)len;
    ID3D12Object* o = NULL;
    if (SUCCEEDED(((IUnknown*)*pp)->QueryInterface(IID_PPV_ARGS(&o))) && o)
    {
        o->SetPrivateData(GUID_GpRootSigHash, sizeof(h), &h);
        o->Release();
    }
    AcquireSRWLockExclusive(&s_lock);
    if (s_liveRsBytes.size() < 4096 && !s_liveRsBytes.count(h))
        s_liveRsBytes.emplace(h, std::vector<BYTE>((const BYTE*)blob, (const BYTE*)blob + len));
    bool fresh = s_cfg.record && s_knownRs.insert(h).second;
    ReleaseSRWLockExclusive(&s_lock);
    if (fresh)
    {
        std::string pay;
        Put64(pay, h);
        pay.append((const char*)blob, len);
        Record('R', pay);
    }
    return hr;
}

HRESULT PsoCreateStream(ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** pp, PFN_CPS orig)
{
    WaitLoaded();
    if (!s_gameReady) PsoGameQueueReady();
    InterlockedIncrement(&s_asked);
    std::string key;
    std::vector<ShaderRef> shaders;
    const bool lowPrio = GetThreadPriority(GetCurrentThread()) < THREAD_PRIORITY_NORMAL && !FrameWorkerThread();
    if (!pp || !MakeKey(desc, key, &shaders))
    {
        InterlockedIncrement(&s_notRecordable);
        return orig(d, desc, riid, pp);
    }
    if (s_neededFirst && !lowPrio) NeedNote(key);   // 0.7.8
    if (shaders.size() == 1) LibNote(shaders[0].digest, key);
    const bool gfxAhead = shaders.size() > 1 && s_gfxState != LIB_OFF && GfxNote(shaders, key);   // 0.7.8
    if (shaders.size() == 1)
        AheadLearnCompute(key, (const BYTE*)shaders[0].p, shaders[0].n, shaders[0].digest);
#ifdef GP_DEV
    if (s_scout)
    {
        static SRWLOCK once = SRWLOCK_INIT; static std::unordered_set<std::string> asked;
        AcquireSRWLockExclusive(&once);
        bool first = asked.insert(key).second;
        ReleaseSRWLockExclusive(&once);
        if (first) ScoutPipeline(key, shaders);
    }
#endif
    if (s_cfg.hold)
    {
        AcquireSRWLockShared(&s_lock);
        auto it = s_held.find(key);
        ID3D12PipelineState* held = it != s_held.end() ? it->second : NULL;
        if (held) held->AddRef();
        ReleaseSRWLockShared(&s_lock);
        if (held)
        {
            // only a pipeline of the device asking: after a device-removed recovery, or from a second device (test
            // devices, a frame-generation tool's), one made on the other device would remove this one too
            ID3D12Device* hd = NULL;
            bool sameDev = SUCCEEDED(held->GetDevice(__uuidof(ID3D12Device), (void**)&hd)) && hd == d;
            if (hd) hd->Release();
            HRESULT hr = sameDev ? held->QueryInterface(riid, pp) : E_FAIL;
            held->Release();
            if (SUCCEEDED(hr)) { InterlockedIncrement(&s_served); AheadServed(key); return hr; }
            if (!sameDev) InterlockedIncrement(&s_otherDevice);
        }
    }
    HRESULT hr = S_OK;
    bool stoodIn = false;
    // GLIDEPATH 0.4: a graphics pipeline not held yet - a stand-in at once, compiled in the background
    // a loading burst (the queue already long): made the normal way, as before - stand-ins are for
    // the few new pipelines mid-play, not thousands at once (their objects would stay hidden long)
    const bool bgStand = s_async && s_asyncBackground && lowPrio;   // 0.7.7
    bool busy = s_async && (bgStand ? s_aBgBytes >= ((LONG64)s_asyncBgMaxMB << 20) : s_aQueued >= s_asyncMaxQueue);
    if (busy) InterlockedIncrement(bgStand ? &s_aBgFull : &s_aBusy);
    // GLIDEPATH 0.6.8: a request from a thread below normal priority is a background precompile (Unreal's
    // "Background Worker" threads: 29,482 stand-ins in the two minutes of Black Myth: Wukong's shader
    // compile screen). No frame is waiting for it, so it is made the normal way - the caller gets the
    // real pipeline, and the game's own cache is saved complete.
    bool background = s_async && !busy && !s_asyncBackground && lowPrio;
    if (background) InterlockedIncrement(&s_aBackground);
    double sinceFrame = 0, sinceLoad = 0;
    bool loading = s_async && !busy && !background && !bgStand && LoadingNow(&sinceFrame, &sinceLoad);   // 0.6.8 (0.7.7: not for background ones)
    if (loading) InterlockedIncrement(&s_aLoading);
    if (s_async && !busy && !background && !loading && !gfxAhead && s_aOrig && d == s_dev &&
        (riid == __uuidof(ID3D12PipelineState) || riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Pageable) ||
         riid == __uuidof(ID3D12DeviceChild) || riid == __uuidof(ID3D12Object)))
    {
        AcquireSRWLockExclusive(&s_lock);
        auto it = s_aPending.find(key);
        AsyncPso* a = it != s_aPending.end() ? it->second : NULL;
        if (a) a->AddRef();
        ReleaseSRWLockExclusive(&s_lock);
        if (a)
        {
            *pp = static_cast<ID3D12PipelineState*>(a);
            InterlockedIncrement(&s_aShared);
            return S_OK;   // already recorded with the first request
        }
        a = new AsyncPso();
        a->bg = bgStand;
        for (auto& s : shaders) NvExtAdd(a->nv, s.p, s.n);
        // 0.8.0: the game switched NVIDIA's extensions on for this thread only, so the worker has to do it again. Where
        // that isn't possible the pipeline is made here, the normal way.
        if (CopyStream(desc, a, bgStand) && NvExtKnown(a->nv))
        {
            a->key = key;
            if (a->bg) { a->bytes = a->size; for (auto& bl : a->blobs) a->bytes += bl.size(); }
            LARGE_INTEGER now; QueryPerformanceCounter(&now); a->made = now.QuadPart;
            AcquireSRWLockExclusive(&s_lock);
            auto ins = s_aPending.emplace(key, a);
            AsyncPso* other = ins.second ? NULL : ins.first->second;
            if (other) other->AddRef();
            ReleaseSRWLockExclusive(&s_lock);
            if (other) { a->Release(); *pp = static_cast<ID3D12PipelineState*>(other); InterlockedIncrement(&s_aShared); return S_OK; }
            a->AddRef();   // the worker's
            AcquireSRWLockExclusive(&s_aqLock);
            if (a->bg)
            {
                s_aqBg.push_back(a);
                InterlockedIncrement(&s_aQueuedBg);
                InterlockedAdd64(&s_aBgBytes, (LONG64)a->bytes);
            }
            else { s_aq.push_back(a); InterlockedIncrement(&s_aQueued); }
            ReleaseSRWLockExclusive(&s_aqLock);
            WakeConditionVariable(&s_aqCv);
            *pp = static_cast<ID3D12PipelineState*>(a);
            if (a->bg) { InterlockedIncrement(&s_aBgMade); if (a->waitOnDraw) InterlockedIncrement(&s_aBgWaitOnDraw); }
            else a->no = InterlockedIncrement(&s_aMade);
            if (a->compute) { InterlockedIncrement(&s_aComputeMade); InterlockedIncrement(&s_aComputePending); }
            if (a->no > 0 && a->no <= 400)
            {
                char who[64]; ThreadLabel(who, sizeof(who));
                PLOG("SHADERS: stand-in %ld (%s) asked by %s | last frame ended %.0f ms ago, last load ended %.1f s ago%s",
                     a->no, a->compute ? "compute" : "graphics", who, sinceFrame, sinceLoad < 0 ? -1.0 : sinceLoad / 1000.0,
                     a->compute ? AheadComputeNote(key) : "");
            }
            stoodIn = true;
        }
        else
        {
            // 0.7.5: say which kind of pass got no stand-in, once per pipeline (the first 300)
            if (t_passWhy[0] && InterlockedIncrement(&s_aPassSkipped) <= 300)
            {
                char who[64]; ThreadLabel(who, sizeof(who));
                PLOG("SHADERS: no stand-in for this pass (asked by %s): %s", who, t_passWhy);
            }
            a->Release();   // compute, or a part it can't copy: made the normal way
        }
    }
    if (!stoodIn)
    {
        InterlockedIncrement(&s_gameCompiling);
        if (!lowPrio) InterlockedIncrement(&s_gameCompilingFg); else InterlockedIncrement(&s_gameBgCompiles);
        t_wentToDriver = true;   // [Diagnostics] CacheKeyLog real-call test
        // 0.8.1: a compute pipeline the game compiles itself: why the build-ahead didn't have it, for the PIPELINE line.
        // Witchfire run 2 (2026-12-14): one compute pipeline held the RHI thread 21 ms in play and nothing said why.
        t_aheadNote = AheadComputeNote(key);
        LARGE_INTEGER g0 = {}, g1;
        if (gfxAhead) QueryPerformanceCounter(&g0);
        hr = orig(d, desc, riid, pp);
        if (gfxAhead) { QueryPerformanceCounter(&g1); GfxServed((g1.QuadPart - g0.QuadPart) * 1000.0 / s_freq); }
        if (!lowPrio) InterlockedDecrement(&s_gameCompilingFg);
        InterlockedDecrement(&s_gameCompiling);
        InterlockedIncrement(&s_compiled);
        if (FAILED(hr) || !*pp) return hr;
        ID3D12PipelineState* pso = NULL;
        if (s_cfg.hold && SUCCEEDED(((IUnknown*)*pp)->QueryInterface(IID_PPV_ARGS(&pso))) && pso)
        {
            Hold(key, pso, true);
            pso->Release();
        }
    }
    if (s_cfg.record)
    {
        std::vector<const ShaderRef*> newShaders;
        AcquireSRWLockExclusive(&s_lock);
        bool fresh = s_knownPso.insert(key).second;
        if (fresh)
            for (auto& s : shaders)
                if (s_knownShader.insert(s.digest).second) newShaders.push_back(&s);
        ReleaseSRWLockExclusive(&s_lock);
        if (fresh)
        {
            for (auto* s : newShaders)
            {
                std::string pay = s->digest;
                pay.append((const char*)s->p, s->n);
                Record('S', pay);
            }
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            std::string pay;
            Put32(pay, s_t0 ? (UINT32)Secs(now.QuadPart - s_t0) : 0);
            pay += key;
            Record('P', pay);
            InterlockedIncrement(&s_recorded);
        }
    }
    return hr;
}

// GLIDEPATH 0.6.1: for the in-game overlay - pipelines the driver built while playing, and how many are kept ready
void PsoCounts(long* compiledInGame, long* held)
{
    *compiledInGame = s_compiled;
    AcquireSRWLockShared(&s_lock);
    *held = (long)s_held.size();
    ReleaseSRWLockShared(&s_lock);
}
