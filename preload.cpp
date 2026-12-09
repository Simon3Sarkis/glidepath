// ============================================================================
//  preload.cpp - GLIDEPATH 0.7.2: [Preload] Unreal packages the game stops for, loaded ahead
// ----------------------------------------------------------------------------
//  Unreal games load many assets the first time they are used: a weapon's
//  sounds when it is equipped, its upgrade data, an animation. When the code
//  asks for the asset synchronously (LoadObject, LoadSynchronous), the game
//  thread calls FlushAsyncLoading and waits until the package and everything
//  it imports are loaded - 10 to 50 ms in Metal Eden, a hitch each time. The
//  engine also throws such assets away again at the next garbage collection
//  when nothing holds them, so the same wait comes back later in the session.
//
//  This module watches the engine's async package loader (UE 5.x, the Zen
//  loader behind GAsyncPackageLoader):
//    Learn = 1    a wait of 2 ms or more on the game thread outside loading
//                 screens is noted with the package's name, logged
//                 ("PRELOAD: waited ..") and saved to glidepath_preload.txt
//                 next to the DLL, merged with earlier sessions.
//    Keep = 1     after such a wait, the package's main asset is kept loaded
//                 for the rest of the session (it is added to the garbage
//                 collector's root set), so the same wait never comes back.
//    Preload = 1  at startup, once the game has run 5 s outside a loading
//                 screen, the packages in glidepath_preload.txt are requested
//                 as ordinary background loads (LoadPackageAsync, a few per
//                 frame) and their main assets are kept loaded once done.
//                 When the game later asks for them they are already there.
//
//    [Preload]
//    Learn = 1
//    Keep = 1
//    Preload = 1
//    MinWaitMs = 2        ; waits shorter than this are not noted
//    MaxPackages = 400    ; the list keeps the packages with the most waited time
//
//  Nothing in the exe file changes. Once the game is rendering (200 command
//  lists submitted - never while Unreal probes adapters), the engine's functions are found from the messages they log (the loader object, LoadPackageAsync,
//  StaticFindObject) and from the shape of the code that indexes the object
//  table and the name table; each is checked before use, and anything that
//  doesn't fit switches the module off with a log line. Hooks are the
//  loader's own virtual functions (LoadPackage, ProcessLoading, FlushLoading),
//  swapped in its vtable.
//
//  Map packages (UWorld, ULevel) are never kept. Only the main asset of a
//  package is rooted ("/Game/A/B.B", or the class "/Game/A/B.B_C" for a
//  Blueprint); the assets it references stay loaded through it.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log = NULL;
LONGLONG GpQpc0();   // glidepath.cpp: the hitch log's clock
static LONGLONG s_qpf = 1;
static double NowMs() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return (q.QuadPart - GpQpc0()) * 1000.0 / s_qpf; }

static int s_learn = 0, s_keep = 0, s_preload = 0, s_maxPackages = 400;
static double s_minWait = 2.0;
static char s_listPath[MAX_PATH] = "";

// ---- the exe's sections ------------------------------------------------------------------------------------------
struct Sec { BYTE* lo; SIZE_T n; bool code; bool writable; };
static BYTE* s_base = NULL;
static std::vector<Sec>& s_secs = *new std::vector<Sec>;
static bool InSec(const void* p, bool code)
{
    for (auto& s : s_secs) if ((BYTE*)p >= s.lo && (BYTE*)p < s.lo + s.n && s.code == code) return true;
    return false;
}
static bool InData(const void* p) { for (auto& s : s_secs) if ((BYTE*)p >= s.lo && (BYTE*)p < s.lo + s.n && !s.code && s.writable) return true; return false; }
static BYTE* Rip(BYTE* ins, int dispAt, int len) { return ins + len + *(INT32*)(ins + dispAt); }

static BYTE* FindBytes(BYTE* lo, SIZE_T n, const void* pat, SIZE_T len)
{
    const BYTE* p = (const BYTE*)pat;
    for (SIZE_T i = 0; i + len <= n; ++i)
        if (lo[i] == p[0] && memcmp(lo + i, p, len) == 0) return lo + i;
    return NULL;
}
// a UTF-16 message in the read-only data
static BYTE* FindText(const wchar_t* s)
{
    SIZE_T len = wcslen(s) * 2;
    for (auto& sec : s_secs) if (!sec.code && !sec.writable) { BYTE* r = FindBytes(sec.lo, sec.n, s, len); if (r) return r; }
    return NULL;
}
// the static log records that point at a message (UE_LOG keeps the format pointer in a record the code lea's)
static void FindRecords(BYTE* str, std::vector<BYTE*>& out)
{
    UINT64 v = (UINT64)str;
    for (auto& sec : s_secs) if (!sec.code)
        for (SIZE_T i = 0; i + 8 <= sec.n; i += 8)
            if (*(UINT64*)(sec.lo + i) == v) out.push_back(sec.lo + i);
}
// every "lea r64, [rip+x]" whose x is the message itself or a record holding it (up to 0x40 bytes in)
static void FindLeas(BYTE* str, const std::vector<BYTE*>& recs, std::vector<BYTE*>& out)
{
    for (auto& sec : s_secs) if (sec.code)
        for (SIZE_T i = 0; i + 7 <= sec.n; ++i)
        {
            BYTE* p = sec.lo + i;
            if ((p[0] != 0x48 && p[0] != 0x4C) || p[1] != 0x8D || (p[2] & 0xC7) != 0x05) continue;
            BYTE* t = Rip(p, 3, 7);
            if (t == str) { out.push_back(p); continue; }
            for (BYTE* r : recs) if (t <= r && t + 0x40 >= r) { out.push_back(p); break; }
        }
}
// the start of the function holding an address, from the exe's own .pdata (no call into ntdll: its
// function-table lookup takes a lock that a thread suspended mid-load can hold); follows chained unwind info
static BYTE* FuncStart(BYTE* pc)
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(s_base + ((IMAGE_DOS_HEADER*)s_base)->e_lfanew);
    IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    RUNTIME_FUNCTION* rf = (RUNTIME_FUNCTION*)(s_base + dir.VirtualAddress);
    size_t lo = 0, hi = dir.Size / sizeof(RUNTIME_FUNCTION);
    DWORD rva = (DWORD)(pc - s_base);
    RUNTIME_FUNCTION* hit = NULL;
    while (lo < hi)
    {
        size_t mid = (lo + hi) / 2;
        if (rva < rf[mid].BeginAddress) hi = mid;
        else if (rva >= rf[mid].EndAddress) lo = mid + 1;
        else { hit = &rf[mid]; break; }
    }
    if (!hit) return NULL;
    DWORD begin = hit->BeginAddress, unwind = hit->UnwindData;
    for (int k = 0; k < 8; ++k)
    {
        BYTE* u = s_base + unwind;
        if (!((u[0] >> 3) & 4)) break;   // UNW_FLAG_CHAININFO
        int n = (u[2] + 1) & ~1;
        RUNTIME_FUNCTION* c = (RUNTIME_FUNCTION*)(u + 4 + n * 2);
        begin = c->BeginAddress; unwind = c->UnwindData;
    }
    return s_base + begin;
}

// ---- engine pieces -----------------------------------------------------------------------------------------------
struct FString { const wchar_t* data; INT32 num, max; };
struct IdView { const INT32* ids; INT32 n; };
typedef INT32 (*PFN_LoadPackageAsyncStr)(const FString* name, const void* guid);
typedef void* (*PFN_StaticFindObject)(void* cls, void* outer, const wchar_t* name, bool exact);
typedef INT32 (*PFN_LoadPackage)(void* self, const void* path, UINT64 customName, void* delegate, UINT32 pkgFlags,
                                 INT32 pie, INT32 prio, const void* inst, UINT32 loadFlags);
typedef INT32 (*PFN_ProcessLoading)(void* self, bool useTimeLimit, bool useFullTimeLimit, double timeLimit);
typedef void (*PFN_FlushLoading)(void* self, const IdView* ids);

static void** s_loaderGlobal = NULL;          // GAsyncPackageLoader (a pointer to the loader object)
static PFN_LoadPackageAsyncStr s_loadAsync = NULL;
static PFN_StaticFindObject s_find = NULL;
static BYTE* s_objects = NULL;                // GUObjectArray.ObjObjects (Objects chunk table; NumElements at +0x14)
static BYTE* s_namePool = NULL;               // FNamePool (blocks at +0x10)
static PFN_LoadPackage o_LoadPackage = NULL;
static PFN_ProcessLoading o_ProcessLoading = NULL;
static PFN_FlushLoading o_FlushLoading = NULL;
static const int SLOT_LOAD = 5, SLOT_PROCESS = 6, SLOT_FLUSH = 11;   // IAsyncPackageLoader in UE 5.0-5.3

// FName -> text through the name table (5.x: block = index >> 16, entry at block + 2 * (index & 0xFFFF),
// a 2-byte header: bit 0 wide, length = header >> 6)
static bool NameText(UINT64 name, wchar_t* out, int cap)
{
    if (!s_namePool || cap < 8) return false;
    UINT32 idx = (UINT32)name, num = (UINT32)(name >> 32);
    if ((idx >> 16) >= 8192) return false;   // FNameMaxBlocks
    BYTE* block = ((BYTE**)(s_namePool + 0x10))[idx >> 16];
    if (!block) return false;
    BYTE* e = block + 2 * (idx & 0xFFFF);
    UINT16 h = *(UINT16*)e; int len = h >> 6;
    if (len <= 0 || len + 12 > cap) return false;   // room for the text, "_<number>" and the end
    if (h & 1) memcpy(out, e + 2, len * 2);
    else for (int i = 0; i < len; ++i) out[i] = (wchar_t)e[2 + i];
    out[len] = 0;
    if (num) swprintf(out + len, cap - len, L"_%u", num - 1);
    return true;
}
static BYTE* ObjItem(void* obj)
{
    INT32 idx = *(INT32*)((BYTE*)obj + 0xC);
    if (idx < 0 || idx >= *(INT32*)(s_objects + 0x14)) return NULL;
    BYTE* chunk = ((BYTE**)*(BYTE**)s_objects)[idx >> 16];
    if (!chunk) return NULL;
    BYTE* item = chunk + 24 * (idx & 0xFFFF);
    return *(void**)item == obj ? item : NULL;   // the item points back at the object: layout confirmed
}

// ---- the list ----------------------------------------------------------------------------------------------------
struct Entry { std::wstring name; int waits = 0; double ms = 0; bool listed = false, kept = false, missing = false; };
static CRITICAL_SECTION s_cs;
static std::unordered_map<std::wstring, Entry>& s_list = *new std::unordered_map<std::wstring, Entry>;
static volatile LONG s_dirty = 0;

static void LoadList()
{
    FILE* f = NULL; if (!s_listPath[0] || fopen_s(&f, s_listPath, "rt, ccs=UTF-8") || !f) return;
    wchar_t line[1024];
    while (fgetws(line, 1024, f))
    {
        if (line[0] == L'#' || line[0] == L'\n') continue;
        int waits = 0; double ms = 0; wchar_t name[900] = L"";
        if (swscanf_s(line, L"%d %lf %899ls", &waits, &ms, name, (unsigned)_countof(name)) == 3 && name[0] == L'/')
        {
            Entry& e = s_list[name]; e.name = name; e.waits = waits; e.ms = ms; e.listed = true;
        }
    }
    fclose(f);
}
static void SaveList()
{
    std::vector<Entry> v;
    EnterCriticalSection(&s_cs);
    for (auto& kv : s_list) if (!kv.second.missing) v.push_back(kv.second);
    LeaveCriticalSection(&s_cs);
    std::sort(v.begin(), v.end(), [](const Entry& a, const Entry& b) { return a.ms > b.ms; });
    if ((int)v.size() > s_maxPackages) v.resize(s_maxPackages);
    char tmp[MAX_PATH]; sprintf_s(tmp, "%s.tmp", s_listPath);
    FILE* f = NULL; if (fopen_s(&f, tmp, "wt, ccs=UTF-8") || !f) return;
    fwprintf(f, L"# Glidepath [Preload]: Unreal packages the game thread stopped to load during play, most waited time first.\n"
                L"# Loaded in the background at the next launch (Preload = 1). Delete this file to start over.\n"
                L"# waits\ttotal ms\tpackage\n");
    for (auto& e : v) fwprintf(f, L"%d\t%.1f\t%ls\n", e.waits, e.ms, e.name.c_str());
    fclose(f);
    MoveFileExA(tmp, s_listPath, MOVEFILE_REPLACE_EXISTING);
}

// ---- keeping an asset loaded -------------------------------------------------------------------------------------
static volatile LONG s_rooted = 0;
// game thread only: find the package's main asset and add it to the root set. 1 kept, 0 not loaded (yet), -1 never
static int Keep(const std::wstring& pkg)
{
    size_t sl = pkg.rfind(L'/');
    if (sl == std::wstring::npos || sl + 1 >= pkg.size()) return -1;
    std::wstring shortName = pkg.substr(sl + 1);
    void* obj = s_find(NULL, NULL, (pkg + L"." + shortName).c_str(), false);
    if (!obj) obj = s_find(NULL, NULL, (pkg + L"." + shortName + L"_C").c_str(), false);
    if (!obj)
    {
        void* package = s_find(NULL, NULL, pkg.c_str(), false);
        return package ? -1 : 0;   // loaded but without an asset of its own name: nothing to keep
    }
    void* cls = *(void**)((BYTE*)obj + 0x10);
    wchar_t cn[128] = L"";
    if (cls && NameText(*(UINT64*)((BYTE*)cls + 0x18), cn, 128) && (!wcscmp(cn, L"World") || !wcscmp(cn, L"Level"))) return -1;
    BYTE* item = ObjItem(obj);
    if (!item) return -1;
    if (!(*(volatile LONG*)(item + 8) & 0x40000000))
    {
        _InterlockedOr((volatile LONG*)(item + 8), 0x40000000);   // EInternalObjectFlags::RootSet
        InterlockedIncrement(&s_rooted);
    }
    return 1;
}

// ---- hooks -------------------------------------------------------------------------------------------------------
static DWORD s_gameTid = 0;
static double s_loadingUntil = 1e30, s_lastFrame = 0;   // "in a loading screen" until this time (ms)
static const int IDS = 8192;
static volatile LONG s_idKey[IDS];
static volatile LONG64 s_idName[IDS];
static volatile LONG s_waitLogs = 0;

static INT32 h_LoadPackage(void* self, const void* path, UINT64 customName, void* delegate, UINT32 pkgFlags,
                           INT32 pie, INT32 prio, const void* inst, UINT32 loadFlags)
{
    INT32 id = o_LoadPackage(self, path, customName, delegate, pkgFlags, pie, prio, inst, loadFlags);
    if (id > 0 && path)
    {
        int k = id & (IDS - 1);
        InterlockedExchange64(&s_idName[k], *(LONG64*)path);   // FPackagePath starts with the package's FName
        InterlockedExchange(&s_idKey[k], id);
    }
    return id;
}

static void h_FlushLoading(void* self, const IdView* ids)
{
    if (GetCurrentThreadId() != s_gameTid || !ids || ids->n <= 0 || ids->n > 64) { o_FlushLoading(self, ids); return; }
    double t0 = NowMs();
    o_FlushLoading(self, ids);
    double t1 = NowMs(), ms = t1 - t0;
    if (ms < s_minWait) return;
    // a loading screen: recently a long frame, or this frame already ran 100 ms before the wait (a level load)
    bool loading = t0 < s_loadingUntil || t0 - s_lastFrame > 100 || ms > 1000;
    for (int i = 0; i < ids->n; ++i)
    {
        INT32 id = ids->ids[i]; int k = id & (IDS - 1);
        wchar_t name[600] = L"";
        if (s_idKey[k] != id || !NameText((UINT64)s_idName[k], name, 600)) continue;
        int kept = 0;
        if (!loading)
        {
            EnterCriticalSection(&s_cs);
            Entry& e = s_list[name];
            if (e.name.empty()) e.name = name;
            e.waits++; e.ms += ms / ids->n; e.missing = false;
            bool keepIt = s_keep && !e.kept;
            LeaveCriticalSection(&s_cs);
            if (s_learn) InterlockedExchange(&s_dirty, 1);
            if (keepIt && (kept = Keep(name)) != 0)
            {
                EnterCriticalSection(&s_cs);
                if (kept > 0) s_list[name].kept = true; else s_list[name].missing = true;   // -1: nothing to keep, not worth preloading
                LeaveCriticalSection(&s_cs);
            }
        }
        if (InterlockedIncrement(&s_waitLogs) <= 3000)
            s_log("PRELOAD: at %.1f ms waited %.1f ms for %ls%s%s", t1, ms, name, loading ? " (loading screen)" : "",
                  kept > 0 ? " - kept loaded from now on" : "");
    }
}

// the preload queue, worked on the game thread a few packages per frame
static std::vector<std::wstring>& s_queue = *new std::vector<std::wstring>;
static size_t s_next = 0;
struct Pending { std::wstring name; double since; };
static std::vector<Pending>& s_pending = *new std::vector<Pending>;
static double s_preloadAt = 0, s_lastCheck = 0;
static int s_preloadSent = 0, s_preloadKept = 0, s_preloadLost = 0;
static bool s_preloadDone = false;

static void PreloadTick(double now)
{
    if (s_preloadAt == 0 || now < s_preloadAt || now < s_loadingUntil) return;
    for (int n = 0; n < 4 && s_next < s_queue.size(); ++n, ++s_next)
    {
        const std::wstring& name = s_queue[s_next];
        if (Keep(name) == 1) { ++s_preloadKept; continue; }   // already loaded: just keep it
        FString fs = { name.c_str(), (INT32)name.size() + 1, (INT32)name.size() + 1 };
        if (s_loadAsync(&fs, NULL) > 0) { s_pending.push_back({ name, now }); ++s_preloadSent; }
    }
    if (now - s_lastCheck >= 100 && !s_pending.empty())
    {
        s_lastCheck = now;
        for (size_t i = 0; i < s_pending.size() && i < 16;)
        {
            int r = Keep(s_pending[i].name);
            bool timeout = now - s_pending[i].since > 60000;
            if (r != 0 || timeout)
            {
                if (r == 1) ++s_preloadKept; else ++s_preloadLost;
                EnterCriticalSection(&s_cs);
                Entry& e = s_list[s_pending[i].name];
                if (r == 1) e.kept = true; else e.missing = true;   // never arrived, or nothing to keep: dropped from the list
                LeaveCriticalSection(&s_cs);
                s_pending.erase(s_pending.begin() + i);
            }
            else ++i;
        }
    }
    if (!s_preloadDone && s_next >= s_queue.size() && s_pending.empty())
    {
        s_preloadDone = true;
        s_log("PRELOAD: preload done at %.1f ms - %d packages kept loaded (%d were already loaded or loaded now), %d not found",
              now, s_preloadKept, s_preloadKept, s_preloadLost);
    }
}

static INT32 h_ProcessLoading(void* self, bool useTimeLimit, bool useFullTimeLimit, double timeLimit)
{
    static thread_local int depth = 0;
    if (!s_gameTid)   // UE calls ProcessLoading once a frame from the game thread (StaticTick)
    {
        s_gameTid = GetCurrentThreadId();
        s_log("PRELOAD: the loader's per-frame call runs on thread %lu - that is the game thread", s_gameTid);
    }
    if (GetCurrentThreadId() == s_gameTid && depth == 0)
    {
        double now = NowMs();
        if (s_lastFrame > 0 && now - s_lastFrame > 150) s_loadingUntil = now + 2000;   // a long frame: a loading screen
        else if (s_loadingUntil > 1e29) s_loadingUntil = now + 2000;                 // the first frame
        s_lastFrame = now;
        if (s_preload && s_preloadAt == 0 && !s_queue.empty() && now >= s_loadingUntil) s_preloadAt = now + 3000;
        ++depth;
        PreloadTick(now);
        --depth;
    }
    return o_ProcessLoading(self, useTimeLimit, useFullTimeLimit, timeLimit);
}

// ---- setup -------------------------------------------------------------------------------------------------------
static bool SwapSlot(void** vt, int slot, void* fn, void** orig)
{
    DWORD old;
    if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
    *orig = vt[slot];
    InterlockedExchangePointer(&vt[slot], fn);
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
    return true;
}

static bool Locate()
{
    // 1. GAsyncPackageLoader and LoadPackageAsync(const FString&): the two LoadPackageAsync overloads log
    //    "Requesting async load of .. when async loading is not allowed", then load the global and call
    //    vtable slot LoadPackage; the FString one passes PIE instance -1 as a constant.
    BYTE* msg = FindText(L"Requesting async load of \"%s\" when async loading is not allowed");
    if (!msg) { s_log("PRELOAD: the loader's message isn't in this exe (not a UE 5 Zen-loader game?) - [Preload] off"); return false; }
    std::vector<BYTE*> recs, leas; FindRecords(msg, recs); FindLeas(msg, recs, leas);
    for (BYTE* l : leas)
    {
        for (BYTE* p = l + 7; p < l + 0x80; ++p)
        {
            if ((p[0] != 0x48 && p[0] != 0x4C) || p[1] != 0x8B || (p[2] & 0xC7) != 0x05) continue;
            BYTE* g = Rip(p, 3, 7);
            if (!InData(g)) continue;
            // the virtual call: mov r64,[rax] ; mov r64,[rax+disp8]
            BYTE* slot = NULL;
            for (BYTE* q = p + 7; q < p + 0x20; ++q)
                if (q[0] == 0x48 && q[1] == 0x8B && (q[2] & 0xC7) == 0x40) { slot = q; break; }
            if (!slot || slot[3] != SLOT_LOAD * 8) break;
            if (s_loaderGlobal && s_loaderGlobal != (void**)g) { s_log("PRELOAD: two different loader globals - [Preload] off"); return false; }
            s_loaderGlobal = (void**)g;
            static const BYTE pieMinus1[] = { 0xC7, 0x44, 0x24, 0x28, 0xFF, 0xFF, 0xFF, 0xFF };
            if (FindBytes(p, 0x60, pieMinus1, sizeof(pieMinus1))) s_loadAsync = (PFN_LoadPackageAsyncStr)FuncStart(l);
            break;
        }
    }
    // 2. StaticFindObject(Class, Outer, const TCHAR*, bExact): logs the StaticFindObjectFast message and
    //    starts by testing Outer against ANY_PACKAGE (cmp rdx, -1)
    msg = FindText(L"Illegal call to StaticFindObjectFast() while serializing object data or garbage collecting!");
    if (msg)
    {
        recs.clear(); leas.clear(); FindRecords(msg, recs); FindLeas(msg, recs, leas);
        static const BYTE cmpRdxM1[] = { 0x48, 0x83, 0xFA, 0xFF };
        for (BYTE* l : leas)
        {
            BYTE* f = FuncStart(l);
            if (f && FindBytes(f, 0x20, cmpRdxM1, sizeof(cmpRdxM1))) { s_find = (PFN_StaticFindObject)f; break; }
        }
    }
    // 3. the object table: inlined IndexToObject everywhere - mov r64,[rip+Objects] ; mov r64,[r64+r64*8]
    // 4. the name table: inlined FName lookups - cmp byte [rip+init],0 ; je ; lea r64,[rip+FNamePool]
    std::unordered_map<BYTE*, int> objs, pools;
    for (auto& sec : s_secs) if (sec.code)
        for (SIZE_T i = 0; i + 16 <= sec.n; ++i)
        {
            BYTE* p = sec.lo + i;
            if ((p[0] == 0x48 || p[0] == 0x4C) && p[1] == 0x8B && (p[2] & 0xC7) == 0x05 && (p[2] & 0x38) <= 0x18
                && (p[7] & 0xF0) == 0x40 && p[8] == 0x8B && (p[9] & 0xC7) == 0x04 && p[10] >= 0xC0)
                objs[Rip(p, 3, 7)]++;
            else if (p[0] == 0x80 && p[1] == 0x3D && p[6] == 0x00 && p[7] == 0x74
                     && (p[9] == 0x48 || p[9] == 0x4C) && p[10] == 0x8D && (p[11] & 0xC7) == 0x05)
                pools[Rip(p + 9, 3, 7)]++;
        }
    auto top = [](std::unordered_map<BYTE*, int>& m, int* n) { BYTE* b = NULL; *n = 0; for (auto& kv : m) if (kv.second > *n) { *n = kv.second; b = kv.first; } return b; };
    int on = 0, pn = 0;
    BYTE* o = top(objs, &on); BYTE* pl = top(pools, &pn);
    if (o && on >= 100 && InData(o)) s_objects = o;
    if (pl && pn >= 5 && InData(pl)) s_namePool = pl;   // checked below: name 0 must read "None"
    s_log("PRELOAD: loader global exe+0x%llX, LoadPackageAsync exe+0x%llX, StaticFindObject exe+0x%llX, objects exe+0x%llX (%d uses), names exe+0x%llX (%d uses)",
          s_loaderGlobal ? (unsigned long long)((BYTE*)s_loaderGlobal - s_base) : 0ull, s_loadAsync ? (unsigned long long)((BYTE*)s_loadAsync - s_base) : 0ull,
          s_find ? (unsigned long long)((BYTE*)s_find - s_base) : 0ull, s_objects ? (unsigned long long)(s_objects - s_base) : 0ull, on,
          s_namePool ? (unsigned long long)(s_namePool - s_base) : 0ull, pn);
    return s_loaderGlobal && s_find && s_objects && s_namePool && (s_loadAsync || !s_preload);
}

LONG GpSubmits();   // glidepath.cpp: command lists the game has submitted
static DWORD WINAPI SetupThread(void*)
{
    // nothing runs while Unreal is still probing adapters and setting its device up: a launch froze in
    // the driver there (2026-12-09) while this thread scanned the exe. Wait until the game renders.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    int waited = 0;
    while (GpSubmits() < 200 && waited < 300000) { Sleep(100); waited += 100; }
    if (GpSubmits() < 200) { s_log("PRELOAD: the game never started rendering - [Preload] off"); return 0; }
    DWORD t0 = GetTickCount();
    if (!Locate()) { s_log("PRELOAD: an engine function wasn't found - [Preload] off"); return 0; }
    s_log("PRELOAD: engine functions found in %lu ms", GetTickCount() - t0);
    // the loader object exists once the engine has started its async loading
    void* loader = NULL;
    for (int i = 0; i < 2400 && !(loader = *s_loaderGlobal); ++i) Sleep(50);
    if (!loader) { s_log("PRELOAD: the engine's loader never started - [Preload] off"); return 0; }
    // the name table must read back name 0 as "None"
    wchar_t none[32] = L"";
    if (!NameText(0, none, 32) || wcscmp(none, L"None")) { s_log("PRELOAD: the name table doesn't read back \"None\" - [Preload] off"); return 0; }
    void** vt = *(void***)loader;
    if (!InSec(vt, false) || !InSec(vt[SLOT_LOAD], true) || !InSec(vt[SLOT_PROCESS], true) || !InSec(vt[SLOT_FLUSH], true))
    { s_log("PRELOAD: the loader's virtual functions aren't where UE 5.0-5.3 has them - [Preload] off"); return 0; }
    LoadList();
    for (auto& kv : s_list) s_queue.push_back(kv.first);
    std::sort(s_queue.begin(), s_queue.end(), [](const std::wstring& a, const std::wstring& b) { return s_list[a].ms > s_list[b].ms; });
    bool ok = SwapSlot(vt, SLOT_LOAD, (void*)h_LoadPackage, (void**)&o_LoadPackage)
           && SwapSlot(vt, SLOT_FLUSH, (void*)h_FlushLoading, (void**)&o_FlushLoading)
           && SwapSlot(vt, SLOT_PROCESS, (void*)h_ProcessLoading, (void**)&o_ProcessLoading);
    if (!ok) { s_log("PRELOAD: VirtualProtect on the loader's vtable failed - [Preload] off"); return 0; }
    s_log("PRELOAD: on (learn %d, keep %d, preload %d) - %zu packages listed in %s; waits of %.1f ms or more on the game thread are noted",
          s_learn, s_keep, s_preload, s_queue.size(), s_listPath, s_minWait);
    if (!s_preload) s_queue.clear();
    // saves the list every 10 s while it changes
    for (;;)
    {
        Sleep(10000);
        if (s_learn && InterlockedExchange(&s_dirty, 0)) SaveList();
    }
}

void PreloadInit(const char* ini, const char* dir, PFN_Log log)
{
    s_log = log;
    s_learn = GetPrivateProfileIntA("Preload", "Learn", 0, ini);
    s_keep = GetPrivateProfileIntA("Preload", "Keep", 0, ini);
    s_preload = GetPrivateProfileIntA("Preload", "Preload", 0, ini);
    if (!s_learn && !s_keep && !s_preload) return;
    s_minWait = GetPrivateProfileIntA("Preload", "MinWaitMs", 2, ini);
    s_maxPackages = std::max(10, (int)GetPrivateProfileIntA("Preload", "MaxPackages", 400, ini));
    sprintf_s(s_listPath, "%s\\glidepath_preload.txt", dir);
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpf = f.QuadPart;
    InitializeCriticalSection(&s_cs);
    s_base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(s_base + ((IMAGE_DOS_HEADER*)s_base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s)
        s_secs.push_back({ s_base + sec[s].VirtualAddress, sec[s].Misc.VirtualSize, (sec[s].Characteristics & IMAGE_SCN_CNT_CODE) != 0,
                           (sec[s].Characteristics & IMAGE_SCN_MEM_WRITE) != 0 });
    HANDLE h = CreateThread(NULL, 0, SetupThread, NULL, 0, NULL);
    if (h) CloseHandle(h); else log("PRELOAD: couldn't start its setup thread - [Preload] off");
}
