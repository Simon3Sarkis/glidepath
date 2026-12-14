// ============================================================================
//  rtnowait.cpp - GLIDEPATH 0.7.6: [Shaders] RayTracingNoWait
// ----------------------------------------------------------------------------
//  The goal (2026-12-09): no shader stutter on a FIRST launch, ray traced
//  included, without shipped recipes. Phantom Blade Zero (Unreal Engine 5)
//  froze for 0.46-1.26 s whenever its ray tracing pipeline grew (a new
//  material or effect came into view): the frame waited for the graphics
//  driver to build the new pipeline.
//
//  The engine asks its pipeline cache for ray tracing pipelines through one
//  function (here "Get": initializer, out key, bool non-blocking). A
//  non-blocking request returns at once - the pipeline, or nothing while it is
//  still being built in the background. The renderer's material pipeline
//  request (the function that logs "... ray tracing renders nothing this
//  frame") asks non-blocking only when its fallback pipeline (the last one
//  that was complete) can stand in; otherwise it asks in blocking mode and the
//  frame waits for the build. When a request comes back with nothing, that
//  function already copes: the frame is drawn without ray tracing.
//
//  RayTracingNoWait = 1: the material pipeline request is always made
//  non-blocking. While its pipeline builds, a frame that the fallback can't
//  serve is drawn without ray tracing (the engine's own path), and the
//  pipeline is used as soon as it's ready - no freeze. Every other request is
//  timed and logged (which ones still wait, and how long) for the next step.
//  2 = measure only: nothing changed, every request timed.
//
//  Part 2, [Shaders] RayTracingNoWaitPasses = 1 (EXPERIMENTAL, off by default: in Phantom Blade
//  Zero the passes ran on unfinished pipelines and glitched). The single-effect passes (shadows, water
//  caustics, lighting...).
//  They ask in blocking mode and don't check the answer, so the request comes
//  back with the pipeline's cache entry at once and the engine queues a "wait
//  for the build" step for the thread that feeds the GPU (the RHI thread);
//  that wait was every freeze left in run 2 (0.5-6.2 s). With
//  RayTracingNoWait = 1 that step isn't queued while the build is unfinished,
//  so the commands of that pass run before the pipeline exists:
//    - the binding table writes for a pipeline that isn't built are skipped
//      (D3D12 SetRayTracingBindings would read the missing pipeline);
//    - the ray dispatch for it is skipped (the engine's own
//      r.D3D12.RayTracing.DispatchSafetyFix does that too; checked here as
//      well so it doesn't depend on that setting).
//  That pass's result is missing or stale for those frames; once the build
//  is done the pass runs again. Each pass makes a new binding table every
//  frame, so nothing skipped stays behind.
//
//  Part 3, [Shaders] RayTracingAhead = 1 (route 2, 2026-12-09): build ahead, from the game's own
//  shader library. In Phantom Blade Zero the loading freeze (5-6 s) is ~220 ray tracing collections
//  asked for at once, every engine worker building them, the frame's render tasks starved. Unreal
//  can prebuild one ray tracing shader from its PSO cache ("Precompile": the shader from the
//  library by its hash, a one-shader partial pipeline request, non-blocking). Glidepath lists every
//  ray tracing shader in the game's shader libraries (their hash tables, in memory - the game
//  decrypts and reads them itself) and makes that same request for each, a few at a time, from a
//  background thread. The engine builds the exact collections the game will use (same names, root
//  signatures, payloads) and keeps them; Glidepath's [Shaders] RayTracing holds them too. No shader
//  code or recipe is shipped: it is all the player's own game.
//
//  Found by code: the UTF-16 string "... ray tracing renders nothing this
//  frame", the one function that loads it, and in it the one call made with a
//  byte register as its third argument (movzx r8d, r8b-r15b; call). The call's
//  target is Get. If any of that isn't found exactly once, nothing is hooked.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "readable.h"
#include <intrin.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <algorithm>

#pragma intrinsic(_ReturnAddress)

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
typedef void* (__fastcall* PFN_Get)(void* cmdList, void* init, bool nonBlocking);   // PipelineStateCache::GetAndOrCreateRayTracingPipelineState

static PFN_Log s_log;
static PFN_Get s_get;
static int s_mode;               // 1 fix, 2 measure only
static double s_freq = 1;
static BYTE* s_base;
static BYTE* s_matRet;           // return address of the material pipeline request
static volatile LONG s_logged;
static __declspec(thread) BYTE* t_getRet;   // who asked Get, for the wait hook below
static __declspec(thread) BYTE* t_getInit;  // and with what (the pipeline initializer), for the measure mode
static int s_passMode;            // RayTracingNoWaitPasses: 1 don't wait, 2 measure the waits only

// part 3 (build ahead)
typedef void** (__fastcall* PFN_CreateRT)(void** out, UINT64 platform, const BYTE* hash, UINT64 freq);
static PFN_CreateRT s_createRT;
static BYTE* s_cmdList;            // the engine's immediate command list (what its own precompile passes)
static BYTE** s_collGlobal;        // the engine's shader library collection
static UINT16* s_platform;         // the shader platform its precompile passes
static UINT64 s_hc1, s_hc2;        // the request's per-shader hash: (hc1 + shader hash) ^ hc2
typedef void* (__fastcall* PFN_Layout)(UINT64 platform);
typedef bool (__fastcall* PFN_RtOn)();
static PFN_Layout s_getLayout;     // the renderer's shader binding layout for a platform (a static object, or none)
static PFN_RtOn s_rtOn;
static PFN_Hook s_hook;
static BYTE* s_cmdListSite; static BYTE* s_readyFn;
typedef int (__fastcall* PFN_FindMap)(BYTE* ar, const BYTE* hash);
static PFN_FindMap s_findMap;
static volatile LONG s_mapsLoaded;
static BYTE* volatile s_spc;
static volatile LONG s_readyYes, s_readyNo;
static LONG s_ahHot, s_ahHotQueued, s_ahBg;
static bool EngineBusy(int* inFlight, int* waiting, int* toRead);
static void* s_layout;
static BYTE* volatile s_firstRet; static double s_firstMs; static bool s_ahWant;
static volatile LONG s_ahTotal, s_ahDone, s_ahHad, s_ahTimeouts, s_ahNoShader, s_ahActive;
static int s_ahAtOnce = 4;
static double s_ahT0, s_ahT1, s_startMs;

// part 2
typedef void (__fastcall* PFN_Prereq)(void* cmdList, void* eventRef);
typedef void* (__fastcall* PFN_Ctx8)(void*, void*, void*, void*, void*, void*, void*, void*);
static PFN_Prereq s_prereq;
static PFN_Ctx8 s_bind, s_disp, s_dispInd;
static BYTE* s_prereqRet[8]; static int s_nPrereqRet;
static int s_doneOff;
static volatile LONG s_waitsSkipped, s_waitsKept, s_bindsSkipped, s_dispSkipped, s_logged2;

static double NowMs() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart * 1000.0 / s_freq; }

// Per call site (return address) counters
struct Site
{
    BYTE* volatile ret;
    volatile LONG calls, blocking, forced, nulls, slow;
    volatile LONG64 totalUs, maxUs;
};
static Site s_sites[48];

static Site* SiteFor(BYTE* ret)
{
    for (int i = 0; i < 48; ++i)
    {
        BYTE* r = s_sites[i].ret;
        if (r == ret) return &s_sites[i];
        if (!r && InterlockedCompareExchangePointer((void* volatile*)&s_sites[i].ret, ret, NULL) == NULL) return &s_sites[i];
        if (s_sites[i].ret == ret) return &s_sites[i];
    }
    return NULL;
}

static void* __fastcall Get(void* cmdList, void* init, bool nonBlocking)
{
    BYTE* ret = (BYTE*)_ReturnAddress();
    if (s_ahWant && !s_firstRet) { s_firstMs = NowMs(); s_firstRet = ret; }   // the game's first ray tracing request (when, and who)
    bool force = s_mode == 1 && !nonBlocking && ret == s_matRet;
    double t0 = NowMs();
    BYTE* prevRet = t_getRet; t_getRet = ret;
    BYTE* prevInit = t_getInit; t_getInit = (BYTE*)init;
    void* r = s_get(cmdList, init, force ? true : nonBlocking);
    t_getRet = prevRet; t_getInit = prevInit;
    double ms = NowMs() - t0;
    Site* s = SiteFor(ret);
    if (s)
    {
        InterlockedIncrement(&s->calls);
        if (!nonBlocking && !force) InterlockedIncrement(&s->blocking);
        if (force) InterlockedIncrement(&s->forced);
        if (!r) InterlockedIncrement(&s->nulls);
        LONG64 us = (LONG64)(ms * 1000.0);
        InterlockedAdd64(&s->totalUs, us);
        for (LONG64 m = s->maxUs; us > m; m = s->maxUs)
            if (InterlockedCompareExchange64(&s->maxUs, us, m) == m) break;
        if (ms >= 2.0) InterlockedIncrement(&s->slow);
    }
    if ((ms >= 2.0 || (force && !r)) && InterlockedIncrement(&s_logged) <= 400)
        s_log("RTWAIT: ray tracing pipeline request from exe+0x%llX%s - %s, %.1f ms -> %s",
              (unsigned long long)(ret - s_base), ret == s_matRet ? " (material pipeline)" : "",
              force ? "made non-blocking (the game asked to wait)" : nonBlocking ? "non-blocking" : "blocking (the game waits)",
              ms, r ? "pipeline" : force ? "not ready yet - this frame without ray tracing" : "nothing");
    return r;
}

// The engine's "the next GPU commands must wait for this event" (queued on the
// RHI thread). Called from the pipeline request for a pipeline still building.
// Measure mode (RayTracingNoWaitPasses = 2): every wait queued for a pipeline still building is
// written down - who asked, the pipeline's shader counts - and a watcher logs how long until it was
// built. Nothing in the game changes. The event is only read (under SEH: it may be gone by then).
struct PassWait { BYTE* volatile ev; BYTE* site; double t0; int rg, ms, hg, cs; };
static PassWait s_pw[256];
static volatile LONG s_pwNext, s_pwCount, s_pwLogged;
static volatile LONG s_pwSites[16][2];   // per asking site: waits, ms waited (rough)
static BYTE* s_pwSiteRet[16];
static int ReadCount(BYTE* init, int off)
{
    __try { int n = *(int*)(init + off); return n < 0 || n > 100000 ? -1 : n; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static int EvDone(BYTE* ev)
{
    __try { return ev[s_doneOff] ? 1 : 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static void PassWaitAdd(BYTE* ev)
{
    LONG i = InterlockedIncrement(&s_pwNext) - 1;
    PassWait& w = s_pw[i & 255];
    if (w.ev) return;   // full: 256 waits in flight - drop this one
    BYTE* init = t_getInit;
    w.site = t_getRet; w.t0 = NowMs();
    w.rg = init ? ReadCount(init, 0x48) : -1; w.ms = init ? ReadCount(init, 0x58) : -1;
    w.hg = init ? ReadCount(init, 0x68) : -1; w.cs = init ? ReadCount(init, 0x78) : -1;
    InterlockedIncrement(&s_pwCount);
    w.ev = ev;
}
static DWORD WINAPI PassWaitWatcher(LPVOID)
{
    for (;;)
    {
        Sleep(1);   // the game sets 1 ms timer resolution itself
        for (int i = 0; i < 256; ++i)
        {
            PassWait& w = s_pw[i];
            BYTE* ev = w.ev;
            if (!ev) continue;
            double ms = NowMs() - w.t0;
            int d = EvDone(ev);
            if (d == 0 && ms < 20000) continue;
            int k = 0;
            for (; k < 16; ++k)
            {
                if (s_pwSiteRet[k] == w.site) break;
                if (!s_pwSiteRet[k]) { s_pwSiteRet[k] = w.site; break; }
            }
            if (k < 16) { InterlockedIncrement(&s_pwSites[k][0]); InterlockedAdd(&s_pwSites[k][1], (LONG)ms); }
            if (ms >= 20.0 && InterlockedIncrement(&s_pwLogged) <= 400)
                s_log("RTWAIT pass wait: the pass asking from exe+0x%llX (raygen %d, miss %d, hit groups %d, callable %d) waited for its pipeline - %s %.0f ms after it was queued",
                      (unsigned long long)(w.site ? w.site - s_base : 0), w.rg, w.ms, w.hg, w.cs,
                      d == 1 ? "built" : d < 0 ? "event gone (unreadable)" : "still building", ms);
            w.ev = NULL;
        }
    }
}

static void __fastcall Prereq(void* cmdList, void* eventRef)
{
    BYTE* ret = (BYTE*)_ReturnAddress();
    bool mine = false;
    for (int i = 0; i < s_nPrereqRet; ++i) if (ret == s_prereqRet[i]) mine = true;
    BYTE* ev = eventRef ? *(BYTE**)eventRef : NULL;
    if (s_passMode == 2)
    {
        if (mine && ev && !ev[s_doneOff]) PassWaitAdd(ev);
        else if (mine) InterlockedIncrement(&s_waitsKept);
        s_prereq(cmdList, eventRef);
        return;
    }
    if (!mine || !ev || ev[s_doneOff]) { if (mine) InterlockedIncrement(&s_waitsKept); s_prereq(cmdList, eventRef); return; }
    InterlockedIncrement(&s_waitsSkipped);
    if (InterlockedIncrement(&s_logged2) <= 200)
        s_log("RTWAIT: ray tracing pipeline still building, asked from exe+0x%llX - not waiting for it; that pass is skipped until it's built",
              (unsigned long long)(t_getRet ? t_getRet - s_base : 0));
}

// FD3D12CommandContext::RHISetBindingsOnShaderBindingTable(SBT, pipeline, count, bindings, type)
static void* __fastcall Bind(void* ctx, void* sbt, void* pipeline, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    if (!pipeline) { InterlockedIncrement(&s_bindsSkipped); return NULL; }
    return s_bind(ctx, sbt, pipeline, a3, a4, a5, a6, a7);
}
// RHIRayTraceDispatch / RHIRayTraceDispatchIndirect(pipeline, raygen shader, SBT, ...)
static void* __fastcall Disp(void* ctx, void* pipeline, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    if (!pipeline) { InterlockedIncrement(&s_dispSkipped); return NULL; }
    return s_disp(ctx, pipeline, a2, a3, a4, a5, a6, a7);
}
static void* __fastcall DispInd(void* ctx, void* pipeline, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    if (!pipeline) { InterlockedIncrement(&s_dispSkipped); return NULL; }
    return s_dispInd(ctx, pipeline, a2, a3, a4, a5, a6, a7);
}

static DWORD WINAPI Reporter(LPVOID)
{
    LONG lastTotal = 0;
    for (;;)
    {
        Sleep(30000);
        LONG total = 0;
        for (int i = 0; i < 48 && s_sites[i].ret; ++i) total += s_sites[i].calls;
        if (total == lastTotal && !s_waitsSkipped && !s_findMap) continue;
        lastTotal = total;
        char line[2048]; int n = 0;
        for (int i = 0; i < 48 && s_sites[i].ret && n < (int)sizeof(line) - 200; ++i)
        {
            Site& s = s_sites[i];
            if (!s.slow && !s.forced) continue;
            n += _snprintf_s(line + n, sizeof(line) - n, _TRUNCATE, " | exe+0x%llX%s: %ld asks (%ld blocking, %ld made non-blocking, %ld came back empty), %ld of 2 ms+, longest %.1f ms, %.0f ms in all",
                             (unsigned long long)(s.ret - s_base), s.ret == s_matRet ? " material" : "", s.calls, s.blocking, s.forced, s.nulls, s.slow,
                             s.maxUs / 1000.0, s.totalUs / 1000.0);
        }
        s_log("RTWAIT 30 s: %ld ray tracing pipeline requests so far%s", total, n ? line : " | none took 2 ms or more");
        if (s_createRT && s_findMap)
        {
            int fl = 0, wt = 0, rd = 0; bool eb = EngineBusy(&fl, &wt, &rd);
            s_log("RTWAIT 30 s: ahead - %ld materials loaded, %ld of their ray tracing shaders queued, %ld started (+%ld in the background) | built %ld (%ld were there already), %ld building now, %ld not made, %ld timed out | engine preparation %s (%d compiling, %d waiting, %d to read; ready %ld / not %ld)",
                  s_mapsLoaded, s_ahHotQueued, s_ahHot, s_ahBg, s_ahDone, s_ahHad, s_ahActive, s_ahNoShader, s_ahTimeouts,
                  eb ? "busy" : s_spc ? "idle" : "not seen", fl, wt, rd, s_readyYes, s_readyNo);
        }
        if (s_prereq && s_passMode == 2)
        {
            char pl[900]; int m = 0; pl[0] = 0;
            for (int k = 0; k < 16 && s_pwSiteRet[k] && m < 800; ++k)
                m += _snprintf_s(pl + m, sizeof(pl) - m, _TRUNCATE, " | exe+0x%llX: %ld waits, %.1f s in all",
                                 (unsigned long long)(s_pwSiteRet[k] - s_base), s_pwSites[k][0], s_pwSites[k][1] / 1000.0);
            s_log("RTWAIT 30 s: passes queued %ld waits for unfinished pipelines (%ld more for built ones)%s", s_pwCount, s_waitsKept, m ? pl : "");
        }
        else if (s_prereq)
            s_log("RTWAIT 30 s: waits for unfinished pipelines skipped %ld (kept %ld, already built) | binding writes skipped %ld | ray dispatches skipped %ld",
                  s_waitsSkipped, s_waitsKept, s_bindsSkipped, s_dispSkipped);
    }
}

// ---------------------------------------------------------------- finding it
static IMAGE_SECTION_HEADER* s_sec;
static BYTE* s_end;   // end of the game's image
static int s_nsec;
static void ReadableSecs(IMAGE_NT_HEADERS* nt)
{
    static IMAGE_SECTION_HEADER rs[256];
    s_nsec = GpReadableSections(s_base, IMAGE_FIRST_SECTION(nt), nt->FileHeader.NumberOfSections, rs, 256);
    s_sec = rs;
}

static BYTE* FuncStart(BYTE* addr, BYTE** end)
{
    DWORD64 ib = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)addr, &ib, NULL);
    for (int guard = 0; rf && guard < 32; ++guard)
    {
        BYTE* ui = (BYTE*)ib + rf->UnwindData;
        if (rf->UnwindData & 1) { rf = (PRUNTIME_FUNCTION)((BYTE*)ib + (rf->UnwindData & ~1u)); continue; }
        if (!((ui[0] >> 3) & 0x4)) break;
        int codes = ui[2]; int slots = (codes + 1) & ~1;
        rf = (PRUNTIME_FUNCTION)(ui + 4 + slots * 2);
    }
    if (!rf) return NULL;
    // the end of the whole function: the last chained piece may sit after the primary one
    DWORD64 ib2 = 0; PRUNTIME_FUNCTION r2 = RtlLookupFunctionEntry((DWORD64)addr, &ib2, NULL);
    if (end) *end = (BYTE*)ib + (r2 ? r2->EndAddress : rf->EndAddress);
    return (BYTE*)ib + rf->BeginAddress;
}

static BYTE* FindWide(const wchar_t* s)
{
    size_t nb = (wcslen(s) + 1) * 2;
    for (int i = 0; i < s_nsec; ++i)
    {
        if (s_sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        BYTE* p = s_base + s_sec[i].VirtualAddress; size_t n = s_sec[i].Misc.VirtualSize;
        for (size_t k = 2; k + nb <= n; k += 2)
            if (p[k] == (BYTE)s[0] && p[k + 1] == 0 && !p[k - 2] && !p[k - 1] && memcmp(p + k, s, nb) == 0) return p + k;
    }
    return NULL;
}

static bool Find(BYTE** getOut, BYTE** siteOut, char* why, int cap)
{
    s_base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(s_base + ((IMAGE_DOS_HEADER*)s_base)->e_lfanew);
    ReadableSecs(nt);   // 0.7.7: only readable pages (readable.h)
    s_end = s_base + nt->OptionalHeader.SizeOfImage;
    BYTE* str = FindWide(L" - none usable for this request, ray tracing renders nothing this frame");
    if (!str) { strcpy_s(why, cap, "this game's engine has no non-blocking ray tracing material pipeline (its message isn't in the game)"); return false; }
    BYTE* fn = NULL; BYTE* fnEnd = NULL; int nf = 0;
    for (int i = 0; i < s_nsec; ++i)
    {
        if (!(s_sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        BYTE* p = s_base + s_sec[i].VirtualAddress; size_t n = s_sec[i].Misc.VirtualSize;
        for (size_t k = 0; k + 7 <= n; ++k)
        {
            if ((p[k] != 0x48 && p[k] != 0x4C) || p[k + 1] != 0x8D || (p[k + 2] & 0xC7) != 0x05) continue;
            if (p + k + 7 + *(const INT32*)(p + k + 3) != str) continue;
            BYTE* e = NULL; BYTE* f = FuncStart(p + k, &e);
            if (f && f != fn) { fn = f; fnEnd = e; ++nf; }
        }
    }
    if (nf != 1 || !fnEnd) { _snprintf_s(why, cap, _TRUNCATE, "%d function(s) use the message - expected 1", nf); return false; }
    // movzx r8d, <byte register> (44/45 0F B6 C0-C7) right before a call
    BYTE* site = NULL; int ns = 0;
    for (BYTE* q = fn; q + 9 <= fnEnd; ++q)
        if ((q[0] == 0x44 || q[0] == 0x45) && q[1] == 0x0F && q[2] == 0xB6 && (q[3] & 0xF8) == 0xC0 && q[4] == 0xE8) { site = q + 4; ++ns; }
    if (ns != 1) { _snprintf_s(why, cap, _TRUNCATE, "%d request call(s) with a flag in the material pipeline function - expected 1", ns); return false; }
    *siteOut = site;
    *getOut = site + 5 + *(const INT32*)(site + 1);
    return true;
}

static int SecOf(const BYTE* a)
{
    for (int i = 0; i < s_nsec; ++i)
        if (a >= s_base + s_sec[i].VirtualAddress && a < s_base + s_sec[i].VirtualAddress + s_sec[i].Misc.VirtualSize) return i;
    return -1;
}
static int s_codeSec = -1, s_dataSec = -1;   // part 2 searches only the game's code section and the section of its strings

// callers (E8) of target in the game's code section; returns the count, fills up to cap sites
static int CallersOf(BYTE* target, BYTE** sites, int cap)
{
    int n = 0;
    for (int i = s_codeSec; i == s_codeSec; ++i)
    {
        BYTE* p = s_base + s_sec[i].VirtualAddress; size_t sz = s_sec[i].Misc.VirtualSize;
        for (size_t k = 0; k + 5 <= sz; ++k)
            if (p[k] == 0xE8 && p + k + 5 + *(const INT32*)(p + k + 1) == target) { if (n < cap) sites[n] = p + k; ++n; }
    }
    return n;
}

// the queue-a-wait function: 48 89 5C 24 10 57 48 83 EC 20 48 8B 1A 48 8B F9 48 85 DB 74 ?? F0 FF 43 08
// 80 79 ?? 00 74 ?? 0F B6 05 ?? ?? ?? ?? 84 C0 75 ?? 0F B6 83 <done offset>
static bool IsPrereq(const BYTE* f, int* doneOff)
{
    static const BYTE a[] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x1A, 0x48, 0x8B, 0xF9, 0x48, 0x85, 0xDB, 0x74 };
    if (memcmp(f, a, sizeof(a)) != 0) return false;
    if (f[21] != 0xF0 || f[22] != 0xFF || f[23] != 0x43 || f[24] != 0x08 || f[25] != 0x80 || f[26] != 0x79 || f[28] != 0 || f[29] != 0x74) return false;
    if (f[31] != 0x0F || f[32] != 0xB6 || f[33] != 0x05 || f[38] != 0x84 || f[39] != 0xC0 || f[40] != 0x75) return false;
    if (f[42] != 0x0F || f[43] != 0xB6 || f[44] != 0x83) return false;
    *doneOff = *(const INT32*)(f + 45);
    return *doneOff > 0 && *doneOff < 0x1000;
}

static bool FindPart2(BYTE* get, BYTE** prereq, BYTE** bind, BYTE** disp, BYTE** dispInd, char* why, int cap)
{
    // the request's implementation: a call in Get whose function queues the wait 1-8 times
    BYTE* getEnd = NULL; FuncStart(get, &getEnd);
    for (BYTE* q = get; q + 5 <= get + 0x300 && (!getEnd || q + 5 <= getEnd); ++q)
    {
        if (q[0] != 0xE8) continue;
        BYTE* impl = q + 5 + *(const INT32*)(q + 1);
        if (impl < s_base || impl + 0x3000 > s_end || FuncStart(impl, NULL) != impl) continue;
        for (BYTE* c = impl; c + 5 <= impl + 0x3000; ++c)
        {
            if (c[0] != 0xE8) continue;
            BYTE* t = c + 5 + *(const INT32*)(c + 1);
            int off;
            if (t < s_base || t + 64 > s_end || !IsPrereq(t, &off) || FuncStart(c, NULL) != impl) continue;
            if (*prereq && *prereq != t) { strcpy_s(why, cap, "two different wait functions in the pipeline request"); return false; }
            *prereq = t; s_doneOff = off;
            if (s_nPrereqRet < 8) s_prereqRet[s_nPrereqRet++] = c + 5;
        }
        if (*prereq) break;
    }
    if (!*prereq) { strcpy_s(why, cap, "the pipeline request's wait step wasn't found"); return false; }

    // D3D12 SetRayTracingBindings: the one function that names it
    BYTE* s1 = FindWide(L"SetRayTracingBindings");
    BYTE* s2 = FindWide(L"null ID3D12StateObject");
    if (!s1 || !s2) { strcpy_s(why, cap, "the D3D12 ray tracing binding/dispatch code wasn't found"); return false; }
    s_codeSec = SecOf(get); s_dataSec = SecOf(s1);
    if (s_codeSec < 0 || s_dataSec < 0) { strcpy_s(why, cap, "the game's code section wasn't found"); return false; }
    BYTE* helper = NULL; int nb = 0, nh = 0;
    BYTE* binds[4] = {};
    for (int i = s_codeSec; i == s_codeSec; ++i)
    {
        BYTE* p = s_base + s_sec[i].VirtualAddress; size_t n = s_sec[i].Misc.VirtualSize;
        for (size_t k = 0; k + 7 <= n; ++k)
        {
            if ((p[k] != 0x48 && p[k] != 0x4C) || p[k + 1] != 0x8D || (p[k + 2] & 0xC7) != 0x05) continue;
            BYTE* t = p + k + 7 + *(const INT32*)(p + k + 3);
            if (t == s1) { BYTE* f = FuncStart(p + k, NULL); bool seen = false; for (int j = 0; j < nb && j < 4; ++j) seen |= binds[j] == f; if (f && !seen) { if (nb < 4) binds[nb] = f; ++nb; } }
            if (t == s2) { BYTE* f = FuncStart(p + k, NULL); if (f && f != helper) { helper = f; ++nh; } }
        }
    }
    if (nb < 1 || nb > 4 || nh != 1) { _snprintf_s(why, cap, _TRUNCATE, "binding functions %d, dispatch helpers %d - expected 1-4 and 1", nb, nh); return false; }
    // the two dispatch entry points (direct, indirect) call the helper
    BYTE* sites[8]; int ns = CallersOf(helper, sites, 8);
    if (ns != 2) { _snprintf_s(why, cap, _TRUNCATE, "%d calls of the dispatch helper - expected 2", ns); return false; }
    BYTE* d0 = FuncStart(sites[0], NULL); BYTE* d1 = FuncStart(sites[1], NULL);
    if (!d0 || !d1 || d0 == d1) { strcpy_s(why, cap, "the two dispatch functions weren't told apart"); return false; }
    *disp = d0 < d1 ? d0 : d1; *dispInd = d0 < d1 ? d1 : d0;   // which is which doesn't matter: same check
    // the D3D12 binding function shares the D3D12 context's function table with the dispatch
    // (the game may also carry a Vulkan one that names the same work)
    int nm = 0;
    for (int i = s_dataSec; i == s_dataSec; ++i)
    {
        BYTE** p = (BYTE**)(s_base + ((s_sec[i].VirtualAddress + 7) & ~7u)); size_t n = s_sec[i].Misc.VirtualSize / 8;
        for (size_t k = 128; k + 128 < n; ++k)
        {
            if (p[k] != *disp) continue;
            for (int w = -128; w <= 128; ++w)
                for (int j = 0; j < nb && j < 4; ++j)
                    if (p[k + w] == binds[j] && *bind != binds[j]) { *bind = binds[j]; ++nm; }
        }
    }
    if (nm != 1) { _snprintf_s(why, cap, _TRUNCATE, "%d D3D12 binding functions next to the dispatch - expected 1", nm); return false; }
    return true;
}

// ------------------------------------------------------------- part 3: ahead
static bool Rd(const void* p, void* out, size_t n)
{
    __try { memcpy(out, p, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static BYTE* Pat(BYTE* from, BYTE* to, const char* pat)   // "45 0F ?? ..." in [from, to)
{
    BYTE b[64]; bool any[64]; int n = 0;
    for (const char* c = pat; *c && n < 64; )
    {
        while (*c == ' ') ++c;
        if (!*c) break;
        if (c[0] == '?') { any[n] = true; b[n++] = 0; c += 2; continue; }
        unsigned v; sscanf_s(c, "%2x", &v); b[n] = (BYTE)v; any[n++] = false; c += 2;
    }
    for (BYTE* q = from; q + n <= to; ++q)
    {
        int i = 0;
        while (i < n && (any[i] || q[i] == b[i])) ++i;
        if (i == n) return q;
    }
    return NULL;
}

static bool FindAhead(BYTE* get, BYTE* matSite, char* why, int cap)
{
    s_codeSec = SecOf(get);
    if (s_codeSec < 0) { strcpy_s(why, cap, "the game's code section wasn't found"); return false; }
    BYTE* sites[64]; int ns = CallersOf(get, sites, 64);
    BYTE* pre = NULL;
    for (int i = 0; i < ns && i < 64 && !pre; ++i)
    {
        BYTE* f = FuncStart(sites[i], NULL);
        if (!f || f + 0x1000 > s_end) continue;
        // the precompile: movzx r9d, byte [r15+freq]; lea r8, [r15+hash]; movzx edx, r13w; lea rcx, [rsp+x]; call CreateRayTracingShader
        BYTE* c = Pat(f, f + 0x1000, "45 0F B6 8F ?? ?? 00 00 4D 8D 87 ?? ?? 00 00 41 0F B7 D5 48 8D 4C 24 ?? E8");
        if (!c || FuncStart(c, NULL) != f) continue;
        BYTE* call = c + 24;
        // right before it: call ShouldPrecompileRayTracing; test al, al; je skip
        BYTE* t = c - 13;
        if (t[0] != 0xE8 || t[5] != 0x84 || t[6] != 0xC0 || t[7] != 0x0F || t[8] != 0x84) continue;
        s_rtOn = (PFN_RtOn)(t + 5 + *(const INT32*)(t + 1));
        s_createRT = (PFN_CreateRT)(call + 5 + *(const INT32*)(call + 1));
        pre = f;
    }
    if (!pre) { strcpy_s(why, cap, "the engine's ray tracing precompile wasn't found"); return false; }
    // the request it builds: 8 (attributes), its flags, the shader's payload (+0xA4), the binding layout
    if (!Pat(pre, pre + 0x1000, "C7 45 A0 08 00 00 00 66 44 89 65 C8 44 88 65 CA 8B 88 A4 00 00 00 89 4D A4"))
    { strcpy_s(why, cap, "the precompile's request isn't laid out as expected"); return false; }
    BYTE* h = Pat(pre, pre + 0x1000, "48 8B B0 88 00 00 00 48 B8 ?? ?? ?? ?? ?? ?? ?? ?? 48 B9 ?? ?? ?? ?? ?? ?? ?? ?? 48 03 C6 48 33 C1");
    if (!h) { strcpy_s(why, cap, "the precompile's shader hash step wasn't found"); return false; }
    s_hc1 = *(const UINT64*)(h + 9); s_hc2 = *(const UINT64*)(h + 19);
    // who calls the precompile passes the immediate command list and the shader platform
    BYTE* cs[16]; int nc = CallersOf(pre, cs, 16);
    for (int i = 0; i < nc && i < 16 && !s_cmdList; ++i)
    {
        BYTE* q = Pat(cs[i] - 0x30, cs[i], "48 8D 15 ?? ?? ?? ?? 44 0F B7 05 ?? ?? ?? ??");
        if (!q) continue;
        s_cmdList = q + 7 + *(const INT32*)(q + 3);
        s_cmdListSite = cs[i];
        s_platform = (UINT16*)(q + 15 + *(const INT32*)(q + 11));
    }
    if (!s_cmdList) { strcpy_s(why, cap, "the engine's command list wasn't found"); return false; }
    // the engine's precompile tick: call ReadyForPrecompile; test al, al; je ...; ...; call PreparePipelineBatch
    // (any of the precompile's callers can be the batch function; the engine has more than one)
    for (int c = 0; c < nc && c < 16 && !s_readyFn; ++c)
    {
        BYTE* batch = FuncStart(cs[c], NULL);
        BYTE* bs[8]; int nb = batch ? CallersOf(batch, bs, 8) : 0;
        for (int i = 0; i < nb && i < 8 && !s_readyFn; ++i)
        {
            BYTE* t = bs[i] - 0x1B;
            if (t[0] == 0xE8 && t[5] == 0x84 && t[6] == 0xC0 && t[7] == 0x0F && t[8] == 0x84)
                s_readyFn = t + 5 + *(const INT32*)(t + 1);
        }
    }
    if (!s_readyFn) { strcpy_s(why, cap, "the engine's precompile readiness check wasn't found"); return false; }
    BYTE* g = Pat((BYTE*)s_createRT, (BYTE*)s_createRT + 0x20, "48 8B 0D ?? ?? ?? ??");
    if (!g) { strcpy_s(why, cap, "the engine's shader libraries weren't found"); return false; }
    s_collGlobal = (BYTE**)(g + 7 + *(const INT32*)(g + 3));
    // the renderer's material request: mov [rbp+x], eax; call GetShaderBindingLayout; mov rcx, [rbp+L];
    // test rax, rax; cmovne rcx, rax; mov [rbp+L], rcx   (L = the request's layout field)
    BYTE* mf = FuncStart(matSite, NULL);
    BYTE* l = mf ? Pat(mf, matSite, "89 45 ?? E8 ?? ?? ?? ?? 48 8B 4D ?? 48 85 C0 48 0F 45 C8 48 89 4D ??") : NULL;
    if (!l || l[11] != l[22]) { strcpy_s(why, cap, "the renderer's binding layout wasn't found"); return false; }
    s_getLayout = (PFN_Layout)(l + 8 + *(const INT32*)(l + 4));
    return true;
}

struct AhShader { BYTE hash[20]; BYTE freq; BYTE arch; int idx; };

// The engine's shader libraries (FShaderLibrariesCollection: a sparse map of library instances, each
// holding IoStore archives). An archive's header: shader map hashes +0x38, shader hashes +0x48 (20 bytes
// each), shader map entries +0x68 ({first index, count}), shader entries +0x78 (u64, the shader's kind
// in the low 4 bits - 6 ray generation, 7 miss, 8 hit group, 9 callable), shader indices +0x98.
struct AhArch
{
    BYTE* ar; bool global; wchar_t name[48];
    int nShaders, nMaps, nIdx, nRt, rtByKind[4];
    BYTE* hashes; UINT64* ents; UINT32* maps; INT32* indices;
    volatile LONG* mapSeen; volatile LONG* done; int bgNext;
};
static AhArch s_arch[16];
static volatile LONG s_nArch;

static void RegisterArchives(char* info, int cap)
{
    BYTE* coll = NULL; BYTE* data = NULL; BYTE* heapBits = NULL; int maxIdx = 0;
    if (!Rd(s_collGlobal, &coll, 8) || !coll) return;
    if (!Rd(coll + 8, &data, 8) || !Rd(coll + 0x28, &heapBits, 8) || !Rd(coll + 0x30, &maxIdx, 4) || !data || maxIdx <= 0 || maxIdx > 256) return;
    const BYTE* bits = heapBits ? heapBits : coll + 0x18;
    for (int i = 0; i < maxIdx; ++i)
    {
        UINT32 w = 0;
        if (!Rd(bits + (i / 32) * 4, &w, 4) || !(w & (1u << (i % 32)))) continue;
        BYTE* el = data + (size_t)i * 32;
        BYTE* inst = NULL; wchar_t* nameP = NULL; int nameN = 0;
        if (!Rd(el + 0x10, &inst, 8) || !inst) continue;
        Rd(el, &nameP, 8); Rd(el + 8, &nameN, 4);
        wchar_t name[48] = L"?";
        if (nameP && nameN > 1 && nameN <= 48) { Rd(nameP, name, nameN * sizeof(wchar_t)); name[nameN - 1] = 0; }
        BYTE** comps = NULL; int nComp = 0;
        if (!Rd(inst + 0x80, &comps, 8) || !Rd(inst + 0x88, &nComp, 4) || !comps || nComp <= 0 || nComp > 64) continue;
        for (int j = 0; j < nComp && s_nArch < 16; ++j)
        {
            BYTE* comp = NULL; BYTE* ar = NULL;
            if (!Rd(comps + j, &comp, 8) || !comp || !Rd(comp, &ar, 8) || !ar) continue;
            bool known = false;
            for (int k = 0; k < s_nArch; ++k) if (s_arch[k].ar == ar) known = true;
            if (known) continue;
            AhArch a = {};
            int nh = 0;
            if (!Rd(ar + 0x48, &a.hashes, 8) || !Rd(ar + 0x50, &nh, 4) || !Rd(ar + 0x78, &a.ents, 8) || !Rd(ar + 0x80, &a.nShaders, 4) ||
                !Rd(ar + 0x68, &a.maps, 8) || !Rd(ar + 0x70, &a.nMaps, 4) || !Rd(ar + 0x98, &a.indices, 8) || !Rd(ar + 0xA0, &a.nIdx, 4)) continue;
            if (!a.hashes || !a.ents || nh != a.nShaders || nh <= 0 || nh > 4000000 || a.nMaps < 0 || a.nMaps > 4000000 || (a.nMaps && (!a.maps || !a.indices))) continue;
            std::vector<UINT64> e(a.nShaders);
            if (!Rd(a.ents, e.data(), e.size() * 8)) continue;
            for (UINT64 v : e) { int f = (int)(v & 0xF); if (f >= 6 && f <= 9) { ++a.nRt; ++a.rtByKind[f - 6]; } }
            a.ar = ar; a.global = wcsstr(name, L"Global") != NULL; wcscpy_s(a.name, name);
            a.mapSeen = (volatile LONG*)calloc(a.nMaps / 32 + 1, 4);
            a.done = (volatile LONG*)calloc(a.nShaders / 32 + 1, 4);
            if (!a.mapSeen || !a.done) continue;
            s_arch[s_nArch] = a;
            MemoryBarrier();
            InterlockedIncrement(&s_nArch);
        }
    }
    int n = 0; info[0] = 0;
    for (int k = 0; k < s_nArch; ++k)
    {
        const AhArch& a = s_arch[k];
        n += _snprintf_s(info + n, cap - n, _TRUNCATE, "%s%ls: %d shaders in %d shader maps, ray tracing %d (generation %d, miss %d, hit group %d, callable %d)%s",
                         n ? " | " : "", a.name, a.nShaders, a.nMaps, a.nRt, a.rtByKind[0], a.rtByKind[1], a.rtByKind[2], a.rtByKind[3],
                         a.global ? " - left to the engine (its passes' own shaders; many are never used)" : "");
        if (n >= cap - 1) n = cap - 1;
    }
}

// the game loads a material: the library looks its shader map up (FIoStoreShaderCodeArchive::FindShaderMapIndex)
static SRWLOCK s_mapLock = SRWLOCK_INIT;
static std::vector<UINT32> s_mapQ;   // arch << 24 | shader map
static int __fastcall FindMap(BYTE* ar, const BYTE* hash)
{
    int r = s_findMap(ar, hash);
    if (r >= 0)
    {
        LONG n = s_nArch;
        for (LONG i = 0; i < n; ++i)
        {
            AhArch& a = s_arch[i];
            if (a.ar != ar) continue;
            if (a.global || r >= a.nMaps) break;
            LONG bit = 1L << (r & 31);
            if (InterlockedOr(&a.mapSeen[r >> 5], bit) & bit) break;
            AcquireSRWLockExclusive(&s_mapLock);
            s_mapQ.push_back((UINT32)i << 24 | (UINT32)r);
            ReleaseSRWLockExclusive(&s_mapLock);
            InterlockedIncrement(&s_mapsLoaded);
            break;
        }
    }
    return r;
}

// the engine's own pipeline cache precompile (FShaderPipelineCache): ReadyForPrecompile(this) each tick
typedef bool (__fastcall* PFN_Ready)(BYTE* spc);
static PFN_Ready s_ready;
static volatile ULONGLONG s_readyTick;
static bool __fastcall Ready(BYTE* spc)
{
    s_spc = spc; s_readyTick = GetTickCount64();
    bool r = s_ready(spc);
    InterlockedIncrement(r ? &s_readyYes : &s_readyNo);
    return r;
}
// batches in flight (+0xA0), batches waiting (+0xB0), entries still to read (+0x190)
static bool EngineBusy(int* inFlight, int* waiting, int* toRead)
{
    *inFlight = *waiting = *toRead = 0;
    BYTE* p = s_spc;
    if (!p || GetTickCount64() - s_readyTick > 5000) return false;
    Rd(p + 0xA0, inFlight, 4); Rd(p + 0xB0, waiting, 4); Rd(p + 0x190, toRead, 4);
    return *inFlight > 0 || *waiting > 0 || *toRead > 0;
}

static bool AhTake(int arch, int idx, AhShader& out)   // marks it as taken; false if taken already or not ray tracing
{
    AhArch& a = s_arch[arch];
    if (idx < 0 || idx >= a.nShaders) return false;
    LONG bit = 1L << (idx & 31);
    if (InterlockedOr(&a.done[idx >> 5], bit) & bit) return false;
    UINT64 e = 0;
    if (!Rd(a.ents + idx, &e, 8)) return false;
    int f = (int)(e & 0xF);
    if (f < 6 || f > 9) return false;
    if (!Rd(a.hashes + (size_t)idx * 20, out.hash, 20)) return false;
    out.freq = (BYTE)f; out.arch = (BYTE)arch; out.idx = idx;
    return true;
}

struct AhSlot { void* shader; BYTE init[0x80]; double t0; bool on; };
static AhSlot s_slots[16];

static bool AhStart(AhSlot& sl, const AhShader& a)
{
    sl.shader = NULL;
    void** r = s_createRT(&sl.shader, s_platform ? *s_platform : 0, a.hash, a.freq);
    (void)r;
    if (!sl.shader) { InterlockedIncrement(&s_ahNoShader); return false; }
    BYTE sh[20] = {}; UINT32 pay = 0; UINT64 h8 = 0;
    Rd((BYTE*)sl.shader + 0x88, sh, 20); Rd((BYTE*)sl.shader + 0xA4, &pay, 4); memcpy(&h8, sh, 8);
    if (memcmp(sh, a.hash, 20) != 0)
    {
        static volatile LONG once;
        if (!InterlockedExchange(&once, 1)) s_log("RTWAIT: ahead - the engine's shader object doesn't carry the hash where expected; stopping");
        return false;
    }
    memset(sl.init, 0, sizeof(sl.init));
    *(UINT32*)(sl.init + 0x00) = 8;      // the most attribute bytes
    *(UINT32*)(sl.init + 0x04) = pay;    // the shader's payload
    int slot = a.freq - 6;               // 6 generation, 7 miss, 8 hit group, 9 callable
    *(UINT64*)(sl.init + 0x08 + slot * 8) = (s_hc1 + h8) ^ s_hc2;
    *(UINT16*)(sl.init + 0x28) = 0x0101; // as the engine's precompile sets them (a partial pipeline)
    sl.init[0x2A] = 1;
    *(void**)(sl.init + 0x38) = s_layout;
    *(void***)(sl.init + 0x40 + slot * 0x10) = &sl.shader;
    *(UINT32*)(sl.init + 0x48 + slot * 0x10) = 1;
    sl.t0 = NowMs(); sl.on = true;
    return true;
}

static double s_ahMsSum, s_ahMsMax; static LONG s_ahBuilt;
static void AhBuilt(double ms)   // this thread only
{
    ++s_ahBuilt; s_ahMsSum += ms; if (ms > s_ahMsMax) s_ahMsMax = ms;
    if (s_ahBuilt <= 5 || s_ahBuilt % 500 == 0)
        s_log("RTWAIT: ahead - %ld built (%.0f s in): this one %.0f ms, average %.0f ms, longest %.0f ms",
              s_ahBuilt, (NowMs() - s_ahT0) / 1000.0, ms, s_ahMsSum / s_ahBuilt, s_ahMsMax);
}
static volatile LONG s_ahFault;
static int AhFilter(EXCEPTION_POINTERS* ep, const char* what)
{
    // 0.7.7: only a bad memory access (what a wrong address in an engine build we don't know would do) is caught.
    // Anything else - an engine assert, a C++ exception - goes on to the game's own crash handling as without
    // Glidepath: swallowed, the engine would carry on with whatever it held (locks, half-built state).
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    if (!InterlockedExchange(&s_ahFault, 1))
        s_log("RTWAIT: ahead - exception 0x%08lX at %p (exe+0x%llX) while %s; building ahead stopped, the game goes on",
              ep->ExceptionRecord->ExceptionCode, ep->ExceptionRecord->ExceptionAddress,
              (unsigned long long)((BYTE*)ep->ExceptionRecord->ExceptionAddress - s_base), what);
    return EXCEPTION_EXECUTE_HANDLER;
}
// 1 = started/ready, 0 = skipped, -1 = fault
static int SafeStart(AhSlot& sl, const AhShader& a)
{
    __try { return AhStart(sl, a) ? 1 : 0; }
    __except (AhFilter(GetExceptionInformation(), "making a shader")) { return -1; }
}
static int SafePoll(AhSlot& sl)   // 1 = built, 0 = not yet, -1 = fault
{
    __try { return s_get(s_cmdList, sl.init, true) ? 1 : 0; }
    __except (AhFilter(GetExceptionInformation(), "asking for a pipeline")) { return -1; }
}
static bool SafeRtOn()
{
    __try { return s_rtOn(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool SafeLayout(UINT16 plat)
{
    __try { s_layout = s_getLayout(plat); return true; }
    __except (AhFilter(GetExceptionInformation(), "getting the binding layout")) { return false; }
}

static bool s_ahAll;           // [Shaders] RayTracingAheadAll: also every other ray tracing shader, in the background

static DWORD WINAPI AheadThread(LPVOID)
{
    // start once the engine would precompile ray tracing pipelines itself (ray tracing on, device up)
    // and the game's own shader library is open (not only the engine's Global one)
    char info[1024] = "";
    double tOn = 0; bool ok = false;
    for (int i = 0; i < 2400; ++i, Sleep(250))   // 10 minutes
    {
        if (!SafeRtOn()) continue;
        if (!tOn) tOn = NowMs();
        RegisterArchives(info, sizeof(info));
        bool game = false;
        for (int k = 0; k < s_nArch; ++k) if (!s_arch[k].global && s_arch[k].nRt) game = true;
        if (game) { ok = true; break; }
    }
    if (!ok) { s_log("RTWAIT: ahead - %s; nothing built", tOn ? "the game's shader library never opened (or has no ray tracing shaders)" : "ray tracing never came on in 10 minutes"); return 0; }
    UINT16 plat = s_platform ? *s_platform : 0;
    if (!SafeLayout(plat)) return 0;
    // the game's material loads, from now on
    BYTE* fm = NULL;
    for (int k = 0; k < s_nArch && !fm; ++k)
        if (!s_arch[k].global) { void** vt = NULL; if (Rd(s_arch[k].ar, &vt, 8) && vt) Rd(vt + 0x50 / 8, &fm, 8); }
    static const BYTE kFindMap[] = { 0x8B, 0x02, 0x4C, 0x8B, 0xD1, 0x44, 0x8B, 0x81 };
    BYTE head[8] = {};
    if (!fm || !Rd(fm, head, 8) || memcmp(head, kFindMap, 8) != 0)
    { s_log("RTWAIT: ahead - the library's shader map lookup isn't the expected code; nothing built"); return 0; }
    if (!s_hook(fm, (void*)FindMap, (void**)&s_findMap))
    { s_log("RTWAIT: ahead - hooking the library's shader map lookup failed; nothing built"); return 0; }
    s_ahT0 = NowMs();
    s_log("RTWAIT: ahead - ray tracing on %.1f s after start; shader platform %u, binding layout %p | shader map lookup exe+0x%llX | %s",
          (tOn - s_startMs) / 1000.0, plat, s_layout, (unsigned long long)(fm - s_base), info);
    s_log("RTWAIT: ahead - every material the game loads from now on gets its ray tracing shaders built at once, %d at a time%s",
          s_ahAtOnce, s_ahAll ? "; the rest of the game's ray tracing shaders in the background (RayTracingAheadAll = 1)" : "");
    std::vector<AhShader> hot; size_t hotNext = 0;
    std::vector<UINT32> maps;
    int bgArch = 0;
    bool paused = false; double tRefresh = NowMs();
    for (;;)
    {
        // materials loaded since the last pass
        AcquireSRWLockExclusive(&s_mapLock);
        maps.swap(s_mapQ);
        ReleaseSRWLockExclusive(&s_mapLock);
        for (UINT32 m : maps)
        {
            AhArch& a = s_arch[m >> 24];
            UINT32 e[2] = {};
            if (!Rd(a.maps + (size_t)(m & 0xFFFFFF) * 2, e, 8) || e[0] + e[1] > (UINT32)a.nIdx) continue;
            for (UINT32 k = 0; k < e[1]; ++k)
            {
                INT32 si = -1; AhShader sh;
                if (Rd(a.indices + e[0] + k, &si, 4) && AhTake((int)(m >> 24), si, sh)) { hot.push_back(sh); ++s_ahHotQueued; }
            }
        }
        maps.clear();
        if (hotNext > 4096 && hotNext == hot.size()) { hot.clear(); hotNext = 0; }
        if (NowMs() - tRefresh > 10000) { char tmp[1024]; RegisterArchives(tmp, sizeof(tmp)); tRefresh = NowMs(); }

        // the engine's own shader preparation comes first: nothing new starts while it has work
        int fl = 0, wt = 0, rd = 0;
        bool busy = EngineBusy(&fl, &wt, &rd);
        if (busy != paused)
        {
            paused = busy;
            s_log(busy ? "RTWAIT: ahead - paused: the engine is preparing its own pipelines (%d batches compiling, %d waiting, %d entries to read)"
                       : "RTWAIT: ahead - going on: the engine's own pipeline preparation is idle (%d/%d/%d)", fl, wt, rd);
        }
        for (int i = 0; i < s_ahAtOnce; ++i)
        {
            AhSlot& sl = s_slots[i];
            if (sl.on)
            {
                int r = SafePoll(sl);
                if (r < 0) return 0;
                if (r) { sl.on = false; InterlockedIncrement(&s_ahDone); InterlockedDecrement(&s_ahActive); AhBuilt(NowMs() - sl.t0); }
                else if (NowMs() - sl.t0 > 180000) { sl.on = false; InterlockedIncrement(&s_ahTimeouts); InterlockedDecrement(&s_ahActive); }
                else continue;
            }
            if (busy) continue;
            for (;;)
            {
                AhShader sh; bool have = false, isHot = false;
                if (hotNext < hot.size()) { sh = hot[hotNext++]; have = isHot = true; }
                else if (s_ahAll)
                    while (bgArch < s_nArch && !have)
                    {
                        AhArch& a = s_arch[bgArch];
                        if (a.global || a.bgNext >= a.nShaders) { ++bgArch; continue; }
                        have = AhTake(bgArch, a.bgNext++, sh);
                    }
                if (!have) break;
                int st = SafeStart(sl, sh);
                if (st < 0) return 0;
                if (!st) continue;
                ++s_ahTotal; if (isHot) ++s_ahHot; else ++s_ahBg;
                int r = SafePoll(sl);
                if (r < 0) return 0;
                if (r) { sl.on = false; InterlockedIncrement(&s_ahDone); InterlockedIncrement(&s_ahHad); continue; }
                InterlockedIncrement(&s_ahActive); break;
            }
        }
        Sleep(20);
    }
}


// ------------------------------------------------------------- part 4: build priority
// Route 3 (2026-12-09), [Shaders] RayTracingBuildPriority. Unreal's D3D12 ray tracing pipeline builder
// (the function that names CreateStateObject and AddToStateObject) hands each shader collection to its
// own task, launched as AnyHiPriThreadHiPriTask (ENamedThreads 0x6FF = the task system's High
// priority). A new area's ~270 collections then take every worker, the foreground ones too, ahead of
// the frame's own render tasks: the frame waits until the builds drain (Phantom Blade Zero: 5.8 s).
// Launched as background tasks instead, they still build at full speed on the background workers, but
// the foreground workers stay free and every worker takes the frame's work first. With
// RayTracingNoWait = 1 the game draws on meanwhile; the new effects show up when their builds finish.
// GLIDEPATH 0.7.10: the same for engines that build them as task-graph tasks (Unreal Engine 5.0: Black Myth: Wukong, cold run 2026-12-14: both foreground workers
// and every background one inside the driver's ray tracing compiler for 30-80 ms, the render thread waiting for a
// worker, 34 and 46 ms frames). That engine has the D3D12 names only inside its error-check texts, and each collection
// build is a task-graph task of a type of its own. The task's setup (TGraphTask<FShaderCompileTask>::Setup, one
// function in the game) notes where the task wants to run in its first instructions: mov dword [rcx+X], 0x6FF
// (AnyHiPriThreadHiPriTask). It is found as the one function that begins with that store and is called from the code
// around the function that calls CreateStateObject; the 0x6FF becomes 0xAFF (level 1) or 0x8FF (levels 2 and 3: that
// task graph has nothing lower). Anything not found exactly once: nothing is changed.
static BYTE* FindAnsi(const char* s)
{
    size_t nb = strlen(s);
    for (int i = 0; i < s_nsec; ++i)
    {
        if (s_sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        BYTE* p = s_base + s_sec[i].VirtualAddress; size_t n = s_sec[i].Misc.VirtualSize;
        for (size_t k = 1; k + nb <= n; ++k)
            if (p[k] == (BYTE)s[0] && !p[k - 1] && memcmp(p + k, s, nb) == 0) return p + k;
    }
    return NULL;
}
static int PatchBuildPriority50(int level, char* info, int cap)
{
    BYTE* txt = FindAnsi("RayTracingDevice->CreateStateObject(");
    if (!txt) { strcpy_s(info, cap, "the D3D12 ray tracing pipeline builder wasn't found (its names aren't in the game)"); return -1; }
    BYTE* cso = NULL; BYTE* secLo = NULL; BYTE* secHi = NULL; int ncso = 0;
    for (int i = 0; i < s_nsec; ++i)
    {
        if (!(s_sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        BYTE* p = s_base + s_sec[i].VirtualAddress; size_t n = s_sec[i].Misc.VirtualSize;
        for (size_t k = 0; k + 7 <= n; ++k)
        {
            if ((p[k] != 0x48 && p[k] != 0x4C) || p[k + 1] != 0x8D || (p[k + 2] & 0xC7) != 0x05) continue;
            if (p + k + 7 + *(const INT32*)(p + k + 3) != txt) continue;
            BYTE* f = FuncStart(p + k, NULL);
            if (f && f != cso) { cso = f; secLo = p; secHi = p + n; ++ncso; }
        }
    }
    if (ncso != 1) { _snprintf_s(info, cap, _TRUNCATE, "the function that calls CreateStateObject was found %d times (need exactly 1)", ncso); return -1; }
    BYTE* lo = cso - secLo > 0x20000 ? cso - 0x20000 : secLo; BYTE* hi = secHi - cso > 0x20000 ? cso + 0x20000 : secHi;
    BYTE* setup = NULL; BYTE* imm = NULL; int nsetup = 0;
    for (int i = 0; i < s_nsec; ++i)
    {
        if (!(s_sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        BYTE* p = s_base + s_sec[i].VirtualAddress; size_t n = s_sec[i].Misc.VirtualSize;
        for (size_t k = 0; k + 7 <= n; ++k)
        {
            if (p[k] != 0xC7 || p[k + 1] != 0x41 || *(const UINT32*)(p + k + 3) != 0x6FF) continue;   // mov dword [rcx+X], 0x6FF
            BYTE* f = FuncStart(p + k, NULL);
            if (!f || f == setup || p + k < f || p + k - f > 0x40) continue;
            bool called = false;
            for (BYTE* q = lo; q + 5 <= hi && !called; ++q) called = *q == 0xE8 && q + 5 + *(const INT32*)(q + 1) == f;
            if (called) { setup = f; imm = p + k + 3; ++nsetup; }
        }
    }
    if (nsetup != 1) { _snprintf_s(info, cap, _TRUNCATE, "the collection build task's setup was found %d times (need exactly 1)", nsetup); return nsetup ? -1 : 0; }
    DWORD old = 0;
    if (!VirtualProtect(imm, 4, PAGE_EXECUTE_READWRITE, &old)) { strcpy_s(info, cap, "the task setup's code couldn't be changed"); return -1; }
    *(UINT32*)imm = level == 1 ? 0xAFF : 0x8FF;   // AnyBackgroundHiPriTask / AnyBackgroundThreadNormalTask
    VirtualProtect(imm, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), imm - 3, 7);
    _snprintf_s(info, cap, _TRUNCATE, "ray tracing shader collections now build as %s tasks (task-graph route: the build task's setup exe+0x%llX, called near exe+0x%llX)",
                level == 1 ? "background high-priority" : "background normal-priority", (unsigned long long)(setup - s_base), (unsigned long long)(cso - s_base));
    return 1;
}

static int PatchBuildPriority(int level, char* info, int cap)
{
    BYTE* add = FindWide(L"AddToStateObject");
    BYTE* cso = FindWide(L"CreateStateObject");
    if (!add || !cso) return PatchBuildPriority50(level, info, cap);
    BYTE* fns[4]; BYTE* ends[4]; int nf = 0;
    for (int i = 0; i < s_nsec; ++i)
    {
        if (!(s_sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        BYTE* p = s_base + s_sec[i].VirtualAddress; size_t n = s_sec[i].Misc.VirtualSize;
        for (size_t k = 0; k + 7 <= n; ++k)
        {
            if ((p[k] != 0x48 && p[k] != 0x4C) || p[k + 1] != 0x8D || (p[k + 2] & 0xC7) != 0x05) continue;
            if (p + k + 7 + *(const INT32*)(p + k + 3) != add) continue;
            BYTE* e = NULL; BYTE* f = FuncStart(p + k, &e);
            bool seen = false;
            for (int j = 0; j < nf; ++j) seen |= fns[j] == f;
            if (f && e && !seen && nf < 4) { fns[nf] = f; ends[nf] = e; ++nf; }
        }
    }
    if (!nf) { strcpy_s(info, cap, "no code uses the AddToStateObject name"); return -1; }
    static const BYTE kConv[] = { 0x0F, 0xB6, 0xC1, 0x41, 0xBA, 0xFF, 0x00, 0x00, 0x00, 0x41, 0x3B, 0xC2 };   // ENamedThreads -> task priority
    UINT32 want = level == 2 ? 0x8FF : 0xAFF;   // AnyBackgroundThreadNormalTask / AnyBackgroundHiPriTask
    // level 3: the lowest task priority there is (BackgroundLow), which no ENamedThreads value gives: the
    // launch's priority load right after the conversion (movzx r8d, byte [rsp+X], X = where the conversion
    // wrote it) becomes mov r8d, 4. Run 10 (PBZ, 2026-12-09): each freeze ended when the last queued build
    // had started - the frame waits for one of the game's own background tasks queued behind the builds.
    BYTE* done[16]; int nd = 0, launchers = 0;
    for (int j = 0; j < nf; ++j)
        for (BYTE* q = fns[j]; q + 5 <= ends[j]; ++q)
        {
            if (*q != 0xE8) continue;
            BYTE* c = q + 5 + *(const INT32*)(q + 1);
            if (c < s_base || c >= s_end) continue;
            BYTE* ce = NULL; BYTE* cf = FuncStart(c, &ce);
            if (cf != c || !ce || ce - cf > 0x4000) continue;
            for (BYTE* r = cf; r + 5 + 0x20 <= ce; ++r)
            {
                if (r[0] != 0xB9 || *(const UINT32*)(r + 1) != 0x6FF) continue;   // mov ecx, 0x6FF
                for (BYTE* t = r + 5; t < r + 0x20; ++t)
                {
                    if (*t != 0xE8) continue;
                    BYTE* conv = t + 5 + *(const INT32*)(t + 1);
                    if (conv < s_base || conv >= s_end || memcmp(conv, kConv, sizeof(kConv)) != 0) continue;
                    bool seen = false;
                    for (int m = 0; m < nd; ++m) seen |= done[m] == r;
                    if (seen || nd >= 16) break;
                    BYTE* ld = NULL;
                    if (level == 3)
                    {
                        BYTE slot = 0; bool haveSlot = false;   // lea rdx, [rsp+X] between the mov and the call
                        for (BYTE* u = r - 0x10; u + 5 <= t; ++u)
                            if (u[0] == 0x48 && u[1] == 0x8D && u[2] == 0x54 && u[3] == 0x24) { slot = u[4]; haveSlot = true; }
                        for (BYTE* u = t + 5; haveSlot && u + 6 <= t + 5 + 0x20; ++u)
                            if (u[0] == 0x44 && u[1] == 0x0F && u[2] == 0xB6 && u[3] == 0x44 && u[4] == 0x24 && u[5] == slot) { ld = u; break; }
                        if (!ld) break;   // not the expected shape: leave this launch alone
                    }
                    DWORD old = 0;
                    if (VirtualProtect(r + 1, 4, PAGE_EXECUTE_READWRITE, &old))
                    {
                        *(UINT32*)(r + 1) = want;
                        VirtualProtect(r + 1, 4, old, &old);
                        FlushInstructionCache(GetCurrentProcess(), r, 5);
                        if (ld && VirtualProtect(ld, 6, PAGE_EXECUTE_READWRITE, &old))
                        {
                            static const BYTE kLow[6] = { 0x41, 0xB8, 0x04, 0x00, 0x00, 0x00 };   // mov r8d, 4 (BackgroundLow)
                            memcpy(ld, kLow, 6);
                            VirtualProtect(ld, 6, old, &old);
                            FlushInstructionCache(GetCurrentProcess(), ld, 6);
                        }
                        done[nd++] = r;
                    }
                    break;
                }
            }
            ++launchers;
        }
    int n = _snprintf_s(info, cap, _TRUNCATE, "ray tracing shader collections now build as %s tasks (%d launch(es) changed:",
                        level == 3 ? "lowest-priority (background low)" : level == 2 ? "background normal-priority" : "background high-priority", nd);
    for (int m = 0; m < nd && n > 0 && n < cap - 24; ++m) n += _snprintf_s(info + n, cap - n, _TRUNCATE, " exe+0x%llX", (unsigned long long)(done[m] - s_base));
    if (n > 0 && n < cap - 2) strcat_s(info, cap, ")");
    return nd;
}

void RtNoWaitInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    int prio = GetPrivateProfileIntA("Shaders", "RayTracingBuildPriority", 0, ini);
    if (prio >= 1 && prio <= 3)
    {
        s_base = (BYTE*)GetModuleHandleA(NULL);
        IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(s_base + ((IMAGE_DOS_HEADER*)s_base)->e_lfanew);
        ReadableSecs(nt);   // 0.7.7: only readable pages (readable.h)
        s_end = s_base + nt->OptionalHeader.SizeOfImage;
        char pinfo[400] = "";
        int np = PatchBuildPriority(prio, pinfo, sizeof(pinfo));
        if (np > 0) log("RTWAIT: RayTracingBuildPriority = %d | %s", prio, pinfo);
        else log("RTWAIT: RayTracingBuildPriority = %d - %s; nothing changed", prio, np < 0 ? pinfo : "no high-priority collection build launch was found");
    }
    s_mode = GetPrivateProfileIntA("Shaders", "RayTracingNoWait", 0, ini);
    int ahead = GetPrivateProfileIntA("Shaders", "RayTracingAhead", 0, ini);
    if (ahead == 1 && s_mode != 1) s_mode = 2;   // build ahead needs the request hook (measure only)
    if (s_mode != 1 && s_mode != 2) return;
    s_log = log;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = (double)f.QuadPart;
    BYTE *get = NULL, *site = NULL;
    char why[200] = "";
    if (!Find(&get, &site, why, sizeof(why))) { log("RTWAIT: RayTracingNoWait - %s; nothing done", why); return; }
    s_matRet = site + 5;
    if (!hook(get, (void*)Get, (void**)&s_get)) { log("RTWAIT: hooking the ray tracing pipeline request failed - nothing done"); return; }
    log("RTWAIT: RayTracingNoWait = %d (%s) | pipeline request exe+0x%llX, material pipeline asks at exe+0x%llX",
        s_mode, s_mode == 1 ? "the material pipeline never waits; a frame it isn't ready for is drawn without ray tracing" : "measure only",
        (unsigned long long)(get - s_base), (unsigned long long)(site - s_base));
    // part 2 is its own setting: in Phantom Blade Zero (run 3, 2026-12-09) the passes it let run went on
    // with pipelines still being built - visible glitches - and the loading freeze stayed (every engine
    // worker busy building ray tracing pipelines, so the frame's own render tasks couldn't start)
    s_passMode = GetPrivateProfileIntA("Shaders", "RayTracingNoWaitPasses", 0, ini);
    if (s_passMode == 2)
    {
        BYTE *pq = NULL, *bd = NULL, *d0 = NULL, *d1 = NULL;
        char why2[200] = "";
        if (!FindPart2(get, &pq, &bd, &d0, &d1, why2, sizeof(why2)))
            log("RTWAIT: RayTracingNoWaitPasses = 2 (measure) - %s; nothing measured", why2);
        else if (!hook(pq, (void*)Prereq, (void**)&s_prereq))
            log("RTWAIT: RayTracingNoWaitPasses = 2 (measure) - hooking the wait step failed");
        else
        {
            CloseHandle(CreateThread(NULL, 0, PassWaitWatcher, NULL, 0, NULL));
            log("RTWAIT: RayTracingNoWaitPasses = 2 (measure only, nothing changed) | wait step exe+0x%llX (%d calls in the request, done flag +0x%X): every wait a pass queues for an unfinished pipeline is timed",
                (unsigned long long)(pq - s_base), s_nPrereqRet, s_doneOff);
        }
    }
    if (s_mode == 1 && s_passMode == 1)
    {
        BYTE *pq = NULL, *bd = NULL, *d0 = NULL, *d1 = NULL;
        char why2[200] = "";
        if (!FindPart2(get, &pq, &bd, &d0, &d1, why2, sizeof(why2)))
            log("RTWAIT: single-effect passes - %s; they still wait for their pipelines", why2);
        else if (!hook(bd, (void*)Bind, (void**)&s_bind) || !hook(d0, (void*)Disp, (void**)&s_disp) || !hook(d1, (void*)DispInd, (void**)&s_dispInd))
            log("RTWAIT: hooking the D3D12 ray tracing binding/dispatch failed - single-effect passes still wait");
        else if (!hook(pq, (void*)Prereq, (void**)&s_prereq))
            log("RTWAIT: hooking the wait step failed - single-effect passes still wait (unbuilt-pipeline guards are on)");
        else
            log("RTWAIT: single-effect passes don't wait either | wait step exe+0x%llX (%d calls in the request, done flag +0x%X) | bindings exe+0x%llX | dispatch exe+0x%llX, exe+0x%llX",
                (unsigned long long)(pq - s_base), s_nPrereqRet, s_doneOff, (unsigned long long)(bd - s_base),
                (unsigned long long)(d0 - s_base), (unsigned long long)(d1 - s_base));
    }
    if (ahead == 1)
    {
        s_ahAtOnce = GetPrivateProfileIntA("Shaders", "RayTracingAheadAtOnce", 4, ini);
        if (s_ahAtOnce < 1) s_ahAtOnce = 1;
        if (s_ahAtOnce > 16) s_ahAtOnce = 16;
        char why3[200] = "";
        s_ahAll = GetPrivateProfileIntA("Shaders", "RayTracingAheadAll", 0, ini) == 1;
        s_hook = hook;
        if (!FindAhead(get, site, why3, sizeof(why3))) log("RTWAIT: RayTracingAhead - %s; nothing built ahead", why3);
        else if (!hook(s_readyFn, (void*)Ready, (void**)&s_ready)) log("RTWAIT: RayTracingAhead - hooking the engine's precompile readiness check failed; nothing built ahead");
        else
        {
            s_startMs = NowMs(); s_ahWant = true;
            log("RTWAIT: RayTracingAhead = 1 | shader from the library exe+0x%llX, shader libraries at exe+0x%llX, command list exe+0x%llX, ray tracing test exe+0x%llX, binding layout exe+0x%llX, precompile readiness exe+0x%llX",
                (unsigned long long)((BYTE*)s_createRT - s_base), (unsigned long long)((BYTE*)s_collGlobal - s_base), (unsigned long long)(s_cmdList - s_base),
                (unsigned long long)((BYTE*)s_rtOn - s_base), (unsigned long long)((BYTE*)s_getLayout - s_base), (unsigned long long)(s_readyFn - s_base));
            HANDLE a = CreateThread(NULL, 0, AheadThread, NULL, 0, NULL);
            if (a) { SetThreadPriority(a, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(a); }
        }
    }
    HANDLE t = CreateThread(NULL, 0, Reporter, NULL, 0, NULL);
    if (t) CloseHandle(t);
}
