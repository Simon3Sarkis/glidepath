// ============================================================================
//  gcpurge.cpp - GLIDEPATH 0.7.5: [Fix] GcIncrementalPurge
// ----------------------------------------------------------------------------
//  Stellar Blade (Unreal Engine 4) asks for a FULL garbage collection when its
//  menu closes and when you quit (GEngine->ForceGarbageCollection(true)): the
//  next world tick runs TryCollectGarbage(KeepFlags, bPerformFullPurge = true),
//  which marks what is unused AND destroys all of it in the same frame
//  (an 85 ms hitch on every menu close, measured 2026-12-09). Unreal's normal
//  periodic collection only marks, then destroys a little each frame
//  (IncrementalPurgeGarbage, about 2 ms a frame).
//
//  GcIncrementalPurge = 1 turns a full purge asked during play into that
//  incremental one: only TryCollectGarbage is changed, which is what the world
//  tick uses. Map loads call CollectGarbage directly and keep their full purge.
//  2 = measure only (each collection is timed and logged, nothing changed).
//
//  The functions are found by their code: CollectGarbageInternal and
//  IncrementalPurgeGarbage load the "GarbageCollection" stat name, the first
//  calls the second, and TryCollectGarbage is the one caller of
//  CollectGarbageInternal that takes a lock with lock cmpxchg and passes the
//  purge flag on. If any of that isn't found exactly once, nothing is hooked.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "readable.h"
#include <stdio.h>
#include <string.h>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
typedef bool (__fastcall* PFN_Try)(UINT32 keepFlags, bool fullPurge);
// 0.7.7: UE5 takes the time limit as a double, UE4 as a float - both arrive in xmm1. Declared double, the whole
// 8 bytes go back to the engine unchanged either way (as a float, the hook dropped a UE5 double's upper half)
typedef void (__fastcall* PFN_Ipg)(bool useTimeLimit, double timeLimit);
typedef void (__fastcall* PFN_Cgi)(UINT32 keepFlags, bool fullPurge);
bool WidgetsWantGc();       // widgetlog.cpp ([Fix] PrebuildWidgetsEach): 0.7.8
void WidgetsGcHooked();
void WidgetsBeforeMapGc();
bool WidgetsHoldGc();
void WidgetsBeforeGc();

static PFN_Log s_log;
static PFN_Try s_try;
static PFN_Ipg s_ipg;
static PFN_Cgi s_cgi;
static int s_mode;            // 1 fix, 2 measure only
static double s_freq = 1;
static int __declspec(thread) t_inTry;
static double __declspec(thread) t_ipgMs;

static volatile LONG s_collections, s_changed, s_steps, s_slowSteps;
static volatile LONG s_logged;
static double s_maxCollectMs, s_maxStepMs;   // since the last report (game thread only writes them)

static double NowMs() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart * 1000.0 / s_freq; }

static double LimitSecs(double raw)   // for the log: a UE5 double, or a UE4 float in the low 4 bytes
{
    if (raw > 0 && raw < 10.0) return raw;
    float f; memcpy(&f, &raw, 4);
    return f > 0 && f < 10.0f ? f : 0;
}
static void __fastcall Ipg(bool useTimeLimit, double timeLimit)
{
    double t0 = NowMs();
    s_ipg(useTimeLimit, timeLimit);
    double ms = NowMs() - t0;
    if (t_inTry) { t_ipgMs += ms; return; }
    InterlockedIncrement(&s_steps);
    if (ms > s_maxStepMs) s_maxStepMs = ms;
    if (ms >= 4.0)
    {
        InterlockedIncrement(&s_slowSteps);
        if (InterlockedIncrement(&s_logged) <= 200)
            s_log("GC: purge step %.1f ms (time limit %s %.1f ms)", ms, useTimeLimit ? "on," : "off,", LimitSecs(timeLimit) * 1000.0);
    }
}

// 0.7.8: a full collection that doesn't come from the world tick's TryCollectGarbage: a map load's
static void __fastcall Cgi(UINT32 keepFlags, bool fullPurge)
{
    if (fullPurge && !t_inTry) WidgetsBeforeMapGc();
    WidgetsBeforeGc();   // a screen being built in steps: finished first
    s_cgi(keepFlags, fullPurge);
}

static bool __fastcall Try(UINT32 keepFlags, bool fullPurge)
{
    if (WidgetsHoldGc()) return false;   // 0.7.8: as if the lock was busy - the engine tries again next tick
    if (!s_mode) { t_inTry = 1; bool r = s_try(keepFlags, fullPurge); t_inTry = 0; return r; }   // only there for Cgi
    bool asked = fullPurge;
    if (fullPurge && s_mode == 1) fullPurge = false;
    t_inTry = 1; t_ipgMs = 0;
    double t0 = NowMs();
    bool r = s_try(keepFlags, fullPurge);
    double ms = NowMs() - t0;
    t_inTry = 0;
    if (!r) return r;   // the GC lock was busy - the engine tries again next tick
    InterlockedIncrement(&s_collections);
    if (asked && !fullPurge) InterlockedIncrement(&s_changed);
    if (ms > s_maxCollectMs) s_maxCollectMs = ms;
    if ((asked || ms >= 10.0) && InterlockedIncrement(&s_logged) <= 200)
        s_log("GC: %s | %.1f ms in the frame (of that, destroying objects %.1f ms)",
              asked ? (fullPurge ? "full purge asked by the game - kept (measure only)" : "full purge asked by the game - made incremental")
                    : "collection (incremental)",
              ms, t_ipgMs);
    return r;
}

static DWORD WINAPI Reporter(LPVOID)
{
    LONG lastC = 0, lastS = 0;
    for (;;)
    {
        Sleep(30000);
        LONG c = s_collections, st = s_steps;
        if (c == lastC && st == lastS) continue;
        s_log("GC 30 s: %ld collections so far (%ld full purges made incremental) | longest collection %.1f ms | purge steps %ld (%ld took 4 ms or more), longest %.1f ms",
              c, s_changed, s_maxCollectMs, st, s_slowSteps, s_maxStepMs);
        s_maxCollectMs = 0; s_maxStepMs = 0;
        lastC = c; lastS = st;
    }
}

// ---------------------------------------------------------------- finding them
static BYTE* s_base;
static IMAGE_SECTION_HEADER* s_sec;
static int s_nsec;
static void ReadableSecs(IMAGE_NT_HEADERS* nt)
{
    static IMAGE_SECTION_HEADER rs[256];
    s_nsec = GpReadableSections(s_base, IMAGE_FIRST_SECTION(nt), nt->FileHeader.NumberOfSections, rs, 256);
    s_sec = rs;
}

// Start of the function holding addr, following chained unwind entries to the primary one.
static BYTE* FuncStart(BYTE* addr, BYTE** end = NULL)
{
    DWORD64 ib = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)addr, &ib, NULL);
    for (int guard = 0; rf && guard < 32; ++guard)
    {
        BYTE* ui = (BYTE*)ib + rf->UnwindData;
        if (rf->UnwindData & 1) { rf = (PRUNTIME_FUNCTION)((BYTE*)ib + (rf->UnwindData & ~1u)); continue; }   // indirect entry
        if (!((ui[0] >> 3) & 0x4)) break;                                   // UNW_FLAG_CHAININFO not set: primary
        int codes = ui[2]; int slots = (codes + 1) & ~1;
        rf = (PRUNTIME_FUNCTION)(ui + 4 + slots * 2);
    }
    if (!rf) return NULL;
    if (end) *end = (BYTE*)ib + rf->EndAddress;
    return (BYTE*)ib + rf->BeginAddress;
}

template <class F> static void ForCode(F f)
{
    for (int i = 0; i < s_nsec; ++i)
        if (s_sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)
            f(s_base + s_sec[i].VirtualAddress, (size_t)s_sec[i].Misc.VirtualSize);
}

static BYTE* FindString(const char* s)
{
    size_t nb = strlen(s) + 1;
    for (int i = 0; i < s_nsec; ++i)
    {
        if (s_sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        BYTE* p = s_base + s_sec[i].VirtualAddress; size_t n = s_sec[i].Misc.VirtualSize;
        for (size_t k = 1; k + nb <= n; ++k)
            if (p[k] == (BYTE)s[0] && p[k - 1] == 0 && memcmp(p + k, s, nb) == 0) return p + k;
    }
    return NULL;
}

static bool Find(BYTE** cgiOut, BYTE** ipgOut, BYTE** tryOut, char* why, int cap)
{
    s_base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(s_base + ((IMAGE_DOS_HEADER*)s_base)->e_lfanew);
    ReadableSecs(nt);   // 0.7.7: only readable pages (readable.h)
    BYTE* str = FindString("GarbageCollection");
    if (!str) { strcpy_s(why, cap, "the GarbageCollection stat name isn't in the game"); return false; }
    BYTE* fns[8]; int nf = 0;
    ForCode([&](BYTE* p, size_t n) {
        for (size_t k = 0; k + 7 <= n; ++k)
        {
            if ((p[k] != 0x48 && p[k] != 0x4C) || p[k + 1] != 0x8D || (p[k + 2] & 0xC7) != 0x05) continue;
            if (p + k + 7 + *(const INT32*)(p + k + 3) != str) continue;
            BYTE* f = FuncStart(p + k);
            if (!f) continue;
            bool known = false;
            for (int i = 0; i < nf; ++i) known |= fns[i] == f;
            if (!known && nf < 8) fns[nf++] = f;
        }
    });
    // CollectGarbageInternal calls IncrementalPurgeGarbage; both load the stat name
    BYTE* cgi = NULL; BYTE* ipg = NULL; int pairs = 0;
    BYTE* callers[64]; int nc = 0;
    ForCode([&](BYTE* p, size_t n) {
        for (size_t k = 0; k + 5 <= n; ++k)
        {
            if (p[k] != 0xE8) continue;
            BYTE* t = p + k + 5 + *(const INT32*)(p + k + 1);
            for (int i = 0; i < nf; ++i)
            {
                if (t != fns[i]) continue;
                BYTE* from = FuncStart(p + k);
                for (int j = 0; j < nf; ++j)
                    if (j != i && from == fns[j] && (cgi != from || ipg != t)) { cgi = from; ipg = t; ++pairs; }
            }
        }
    });
    if (pairs != 1) { _snprintf_s(why, cap, _TRUNCATE, "%d function(s) load the stat name, %d caller pair(s) - expected 1", nf, pairs); return false; }
    // TryCollectGarbage: calls CollectGarbageInternal with the flag it was given (not mov dl,1), takes a lock
    ForCode([&](BYTE* p, size_t n) {
        for (size_t k = 8; k + 5 <= n; ++k)
        {
            if (p[k] != 0xE8 || p + k + 5 + *(const INT32*)(p + k + 1) != cgi) continue;
            bool always = false;                                                // mov dl, 1 just before: always a full purge
            for (int j = 2; j <= 8; ++j) always |= p[k - j] == 0xB2 && p[k - j + 1] == 0x01;
            if (always) continue;
            BYTE* end = NULL; BYTE* f = FuncStart(p + k, &end);
            if (!f || !end || end - f > 0x400) continue;
            bool lock = false;
            for (BYTE* q = f; q + 4 <= end && !lock; ++q)                        // lock cmpxchg, with or without a REX prefix
                lock = q[0] == 0xF0 && ((q[1] == 0x0F && q[2] == 0xB1) || ((q[1] & 0xF0) == 0x40 && q[2] == 0x0F && q[3] == 0xB1));
            if (!lock) continue;
            bool known = false;
            for (int i = 0; i < nc; ++i) known |= callers[i] == f;
            if (!known && nc < 64) callers[nc++] = f;
        }
    });
    if (nc != 1) { _snprintf_s(why, cap, _TRUNCATE, "%d TryCollectGarbage candidate(s) - expected 1", nc); return false; }
    *cgiOut = cgi; *ipgOut = ipg; *tryOut = callers[0];
    return true;
}

void GcPurgeInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    s_mode = GetPrivateProfileIntA("Fix", "GcIncrementalPurge", 0, ini);
    if (s_mode != 1 && s_mode != 2) s_mode = 0;
    bool want = WidgetsWantGc();
    if (!s_mode && !want) return;
    s_log = log;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = (double)f.QuadPart;
    BYTE *cgi = NULL, *ipg = NULL, *tr = NULL;
    char why[160] = "";
    if (!Find(&cgi, &ipg, &tr, why, sizeof(why))) { log("GC: GcIncrementalPurge - %s; nothing done", why); return; }
    if (!hook(tr, (void*)Try, (void**)&s_try)) { log("GC: hooking TryCollectGarbage failed - nothing done"); return; }
    if (want && hook(cgi, (void*)Cgi, (void**)&s_cgi)) WidgetsGcHooked();
    if (!s_mode) return;
    if (!hook(ipg, (void*)Ipg, (void**)&s_ipg)) log("GC: hooking IncrementalPurgeGarbage failed - purge steps aren't timed");
    log("GC: GcIncrementalPurge = %d (%s) | TryCollectGarbage +0x%llX, CollectGarbageInternal +0x%llX, IncrementalPurgeGarbage +0x%llX",
        s_mode, s_mode == 1 ? "full purges during play made incremental" : "measure only",
        (unsigned long long)(tr - s_base), (unsigned long long)(cgi - s_base), (unsigned long long)(ipg - s_base));
    HANDLE t = CreateThread(NULL, 0, Reporter, NULL, 0, NULL);
    if (t) CloseHandle(t);
}
