// ============================================================================
//  sampler.cpp - Glidepath's hitch recorder (diagnostics; off by default)
// ----------------------------------------------------------------------------
//  Glidepath only sees what a game asks of Direct3D 12. A hitch with no slow
//  GPU memory request and no shader compile in it happened in the game's own
//  CPU work - gameplay, physics, garbage collection, streaming objects in -
//  and this finds out which.
//
//  A sampler thread looks at the game's main threads (GameThread,
//  RenderThread, RHIThread by default) about 1000 times a second: it pauses
//  each one for a few microseconds, reads where it is and walks its call
//  stack, and lets it go. The last few seconds of samples are kept in a ring.
//  When Glidepath logs a HITCH, the samples from that frame are summed up per
//  thread and written to glidepath_hitches.txt as module+offset addresses:
//  the functions the thread spent its time in ("self") and the calls on its
//  stack ("stack"). tools/symbolize.py turns those into function names, with
//  the game's PDB when it ships one.
//
//  Threads = auto (or "auto" in the list) is for games whose threads have no
//  well-known names: it follows the thread that presents frames plus the
//  busiest threads of the last 2 s, and names unnamed ones by the module and
//  offset they started at. Functions exported by Windows' own DLLs (ntdll,
//  kernelbase, ...) are written by name, so waits and file reads show as such.
//
//  Safety: while a thread is paused nothing here takes a lock or allocates.
//  Stacks are walked with a module table built beforehand (each module's
//  .pdata) and RtlVirtualUnwind, which only reads memory; every read is
//  guarded, and a walk that goes wrong just stops early.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <string>
#include <algorithm>
#include <unordered_map>
#include "ownthreads.h"

bool DiagnoseOn(const char* ini);   // GLIDEPATH 0.7.7: diagnose.cpp ([Diagnostics] Diagnose turns this on too)

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log = NULL;
#define SLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

// ----------------------------------------------------------------------------
// Settings ([Diagnostics] in glidepath.ini)
// ----------------------------------------------------------------------------
static int  s_on = 0, s_hz = 1000;
static int  s_testEverySec = 0;   // [Diagnostics] TestReportEverySec: testing only - a report on a timer, no hitch needed
static char s_names[256] = "GameThread,RenderThread,RHIThread";
static char s_outPath[MAX_PATH];
static LONGLONG s_freq;

// ----------------------------------------------------------------------------
// Modules: built by the sampler thread while no game thread is paused
// ----------------------------------------------------------------------------
struct Mod
{
    UINT64 base, end;
    const RUNTIME_FUNCTION* pdata;
    DWORD npdata;
    char name[64];
    char path[MAX_PATH];
    std::unordered_map<DWORD, std::string>* exports;   // function RVA -> exported name (built on first use)
    LONG aliveReport;   // GLIDEPATH 0.7.2: the report that last checked the module is still loaded (+1; 0 = never)
    bool alive;
};
static std::vector<Mod> s_mods;   // sorted by base; only the sampler thread touches it

// The module's unwind table (.pdata), read under a guard (no C++ objects here: __try).
static void ReadPdata(Mod& m)
{
    __try
    {
        IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)m.base;
        IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(m.base + dos->e_lfanew);
        IMAGE_DATA_DIRECTORY& ex = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        if (ex.VirtualAddress && ex.Size)
        {
            m.pdata = (const RUNTIME_FUNCTION*)(m.base + ex.VirtualAddress);
            m.npdata = ex.Size / sizeof(RUNTIME_FUNCTION);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { m.pdata = NULL; m.npdata = 0; }
}

static void BuildModules()
{
    HMODULE list[1024]; DWORD need = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), list, sizeof(list), &need)) return;
    DWORD n = std::min<DWORD>(need / sizeof(HMODULE), 1024);
    // GLIDEPATH 0.7.8: the same DLLs as last time - nothing to rebuild (this runs every 2 s)
    static std::vector<HMODULE> last;
    if (last.size() == n && !memcmp(last.data(), list, n * sizeof(HMODULE))) return;
    last.assign(list, list + n);
    std::vector<Mod> mods;
    mods.reserve(n);
    for (DWORD i = 0; i < n; ++i)
    {
        MODULEINFO mi = {};
        if (!K32GetModuleInformation(GetCurrentProcess(), list[i], &mi, sizeof(mi))) continue;
        Mod m = {};
        m.base = (UINT64)mi.lpBaseOfDll; m.end = m.base + mi.SizeOfImage;
        GetModuleFileNameA(list[i], m.path, MAX_PATH);
        const char* slash = strrchr(m.path, '\\');
        strncpy_s(m.name, sizeof(m.name), slash ? slash + 1 : m.path, _TRUNCATE);
        ReadPdata(m);
        mods.push_back(m);
    }
    std::sort(mods.begin(), mods.end(), [](const Mod& a, const Mod& b) { return a.base < b.base; });
    for (auto& m : mods)
        for (auto& o : s_mods)
            if (o.base == m.base && o.exports) { m.exports = o.exports; o.exports = NULL; break; }
    for (auto& o : s_mods) delete o.exports;   // modules that went away
    s_mods.swap(mods);
}

static int ModOf(UINT64 pc)
{
    int lo = 0, hi = (int)s_mods.size() - 1;
    while (lo <= hi)
    {
        int mid = (lo + hi) / 2;
        if (pc < s_mods[mid].base) hi = mid - 1;
        else if (pc >= s_mods[mid].end) lo = mid + 1;
        else return mid;
    }
    return -1;
}

static const RUNTIME_FUNCTION* FuncOf(const Mod& m, UINT64 pc)
{
    if (!m.pdata) return NULL;
    DWORD rva = (DWORD)(pc - m.base);
    int lo = 0, hi = (int)m.npdata - 1;
    while (lo <= hi)
    {
        int mid = (lo + hi) / 2;
        if (rva < m.pdata[mid].BeginAddress) hi = mid - 1;
        else if (rva >= m.pdata[mid].EndAddress) lo = mid + 1;
        else return &m.pdata[mid];
    }
    return NULL;
}

// ----------------------------------------------------------------------------
// Samples
// ----------------------------------------------------------------------------
static const int MAX_FRAMES = 64;   // 0.6.8: was 28 - Unreal's game thread is often deeper, and a cut-off walk never reaches the thread's root
static const int MAX_THREADS = 48;  // auto mode uses up to 5 of them (0.6.9: was 8; 0.7.0: 48, for worker pools by name)
static const int RING = 12288;   // ~4 s at 1000 Hz x 3 threads (6.6 MB)

struct Sample { LONGLONG qpc; DWORD tid; BYTE n; UINT64 pc[MAX_FRAMES]; };
static Sample* s_ring;
static LONG64  s_written;

struct Tracked { DWORD tid; HANDLE h; char name[64]; bool byName; };
static Tracked s_threads[MAX_THREADS];
static int     s_nThreads;
static int     s_topSelf = 8, s_topStack = 24;   // [Diagnostics] TopSelf / TopStack
static int     s_busyStacks = 0;   // GLIDEPATH 0.7.0: [Diagnostics] BusyStacks - per thread, where its working (not waiting) samples are
static int     s_waitStacks = 0;   // GLIDEPATH 0.6.9: [Diagnostics] WaitStacks - per thread, the N most frequent full stacks of its waiting samples
DWORD GpMainThreadId();            // glidepath.cpp
static int     s_waitWho = 0;      // GLIDEPATH 0.7.8: [Diagnostics] WaitWho - see "who the game thread waits for"
static int     s_waitWhoMs = 8;    // [Diagnostics] WaitWhoMs - how long it has to have waited
static int     s_autoMax = 5;      // [Diagnostics] AutoThreads - how many threads Threads = auto follows
static int     s_timeline = 0;     // GLIDEPATH 0.6.9: [Diagnostics] Timeline - one state character per sample and thread, in time order
static char    s_whileThread[64], s_whileSite[128];   // GLIDEPATH 0.7.2: [Diagnostics] While = Thread:function
static char    s_hot[8][96]; static int s_nHot;       // GLIDEPATH 0.7.2: [Diagnostics] HotSpots = function,...

// Walks the paused thread's stack into `out`. No locks, no allocation.
// GLIDEPATH 0.7.7: only inside the thread's stack [lo, hi): a read of the guard page just below it would be taken
// by THIS thread - Windows then drops the guard, and the game thread crashes the next time its stack has to grow.
static int Walk(CONTEXT* c, UINT64* out, UINT64 lo, UINT64 hi)
{
    int n = 0;
    __try
    {
        while (n < MAX_FRAMES && c->Rip)
        {
            if (lo && (c->Rsp < lo || c->Rsp + 8 > hi)) break;
            out[n++] = c->Rip;
            int mi = ModOf(c->Rip);
            const RUNTIME_FUNCTION* f = mi >= 0 ? FuncOf(s_mods[mi], c->Rip) : NULL;
            if (!f)
            {
                // a leaf function (or code without unwind data): the return address is on top
                c->Rip = *(UINT64*)c->Rsp;
                c->Rsp += 8;
            }
            else
            {
                void* handler = NULL; UINT64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, s_mods[mi].base, c->Rip, (PRUNTIME_FUNCTION)f, c, &handler, &frame, NULL);
            }
            if (c->Rip < 0x10000) break;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return n;
}

static LONG s_dropSuspend, s_dropContext, s_dropEmpty;   // samples lost, by why (in each report)
static DWORD s_lastCtxError;

typedef LONG (NTAPI* PFN_NtQIT2)(HANDLE, int, PVOID, ULONG, PULONG);
struct GpThreadBasic { LONG exitStatus; PVOID teb; PVOID pid, tid; ULONG_PTR affinity; LONG prio, basePrio; };
// 0.7.8: a process that ends kills this thread. If that happens while it has the game's thread paused, nobody lets it go
// on and the process never ends (seen with tools' bigtest, 2026-12-12). So the exit waits out a sample being taken,
// and none is started after it.
static volatile LONG s_quit, s_pausing;
void HitchRecorderExit()   // NtTerminateProcess on ourselves
{
    InterlockedExchange(&s_quit, 1);
    for (ULONGLONG t = GetTickCount64(); s_pausing && GetTickCount64() - t < 500;) SwitchToThread();
}
static void TakeSample(HANDLE h, DWORD tid)
{
    // the thread's TEB (its NT_TIB holds the stack's top and committed bottom), asked before it is paused
    static PFN_NtQIT2 qit = (PFN_NtQIT2)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    GpThreadBasic tb = {};
    const NT_TIB* tib = qit && qit(h, 0 /*ThreadBasicInformation*/, &tb, sizeof(tb), NULL) == 0 ? (const NT_TIB*)tb.teb : NULL;
    if (SuspendThread(h) == (DWORD)-1) { ++s_dropSuspend; return; }
    CONTEXT c = {};
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    Sample* s = &s_ring[s_written % RING];
    s->n = 0;
    UINT64 lo = 0, hi = 0;
    if (tib) __try { lo = (UINT64)tib->StackLimit; hi = (UINT64)tib->StackBase; } __except (EXCEPTION_EXECUTE_HANDLER) { lo = hi = 0; }
    if (!lo || hi <= lo) { ResumeThread(h); ++s_dropContext; return; }   // no known stack: not walked (a guess could break it)
    if (GetThreadContext(h, &c)) { s->n = (BYTE)Walk(&c, s->pc, lo, hi); if (!s->n) ++s_dropEmpty; }
    else { ++s_dropContext; s_lastCtxError = GetLastError(); }
    ResumeThread(h);
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    s->qpc = q.QuadPart; s->tid = tid;
    if (s->n) s_written++;
}
static void SampleHandle(HANDLE h, DWORD tid)
{
    InterlockedExchange(&s_pausing, 1);
    if (!s_quit) TakeSample(h, tid);
    InterlockedExchange(&s_pausing, 0);
}
static void SampleThread(int t) { SampleHandle(s_threads[t].h, s_threads[t].tid); }

// ----------------------------------------------------------------------------
// Finding the game's threads by name
// ----------------------------------------------------------------------------
static bool NameWanted(const char* name)
{
    char list[256]; strncpy_s(list, sizeof(list), s_names, _TRUNCATE);
    char* ctx = NULL;
    for (char* w = strtok_s(list, ",", &ctx); w; w = strtok_s(NULL, ",", &ctx))
    {
        while (*w == ' ') ++w;
        size_t n = strlen(w);
        while (n && w[n - 1] == ' ') w[--n] = 0;
        if (n && _strnicmp(name, w, n) == 0) return true;
    }
    return false;
}

// A thread's name: its description, or where it started (module+offset) when it has none.
typedef LONG (NTAPI* PFN_NtQIT)(HANDLE, int, PVOID, ULONG, PULONG);
static std::unordered_map<DWORD, std::string> s_names2;   // every thread ever sampled (reports name old samples)
static std::string Where(UINT64 pc, bool function);
static void ThreadName(HANDLE h, DWORD tid, char* out, size_t size)
{
    out[0] = 0;
    PWSTR wname = NULL;
    if (SUCCEEDED(GetThreadDescription(h, &wname)) && wname)
    {
        WideCharToMultiByte(CP_UTF8, 0, wname, -1, out, (int)size, NULL, NULL);
        LocalFree(wname);
    }
    if (out[0]) return;
    static PFN_NtQIT qit = (PFN_NtQIT)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    UINT64 start = 0;
    if (qit && qit(h, 9 /*ThreadQuerySetWin32StartAddress*/, &start, sizeof(start), NULL) == 0 && start)
        _snprintf_s(out, size, _TRUNCATE, "thread %lu from %s", tid, Where(start, false).c_str());
    else _snprintf_s(out, size, _TRUNCATE, "thread %lu", tid);
}

static bool s_auto;
static volatile DWORD s_frameTid;   // the thread that presents frames (glidepath.cpp tells us)
static std::unordered_map<DWORD, ULONGLONG> s_cpuLast;
// the thread WaitWho follows: Unreal's game thread is the process's oldest; with Threads = auto (other engines) it is
// the thread that presents frames
static DWORD WaitMain() { return s_auto && s_frameTid ? (DWORD)s_frameTid : GpMainThreadId(); }

static void Track(DWORD tid, HANDLE h, bool byName)
{
    if (s_nThreads >= MAX_THREADS) { CloseHandle(h); return; }
    Tracked& t = s_threads[s_nThreads++];
    t.tid = tid; t.h = h; t.byName = byName;
    ThreadName(h, tid, t.name, sizeof(t.name));
    s_names2[tid] = t.name;
    SLOG("HITCHREC: sampling %s", t.name);
}

// GLIDEPATH 0.6.8: who holds the process heap's lock. The graphics driver's shader compiler, overlays and parts
// of a game all allocate from the process heap, and its lock is one critical section: in Black Myth: Wukong the
// RHI thread waited for it 30-80% of each frame while ray-tracing shaders compiled (2026-12-06). Each tick notes
// the lock's owner; an owner that is not one of the sampled threads is sampled then and there, so its stack list
// is "what it does while it holds the lock". The lock is found by taking it: the heap's header points at a
// critical section that this thread then owns - no fixed offsets.
struct HeapOwn { LONGLONG qpc; DWORD tid; };
static const int HRING = 8192;
static HeapOwn s_hring[HRING];
static LONG64  s_hwritten;
static RTL_CRITICAL_SECTION* s_heapLock;
static std::unordered_map<DWORD, HANDLE> s_ownerHandles;   // sampler thread only

static RTL_CRITICAL_SECTION* FindHeapLock()
{
    HANDLE heap = GetProcessHeap();
    DWORD me = GetCurrentThreadId();
    RTL_CRITICAL_SECTION* found = NULL;
    if (!HeapLock(heap)) return NULL;
    __try
    {
        const UINT64* p = (const UINT64*)heap;
        for (int i = 0; i < 0x100 && !found; ++i)
        {
            UINT64 v = p[i];
            if (v < 0x10000 || (v & 7) || v >= 0x7FFFFFFF0000ull) continue;
            MEMORY_BASIC_INFORMATION mbi;
            if (VirtualQuery((LPCVOID)v, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & 0xFF) != PAGE_READWRITE) continue;
            if ((UINT64)mbi.BaseAddress + mbi.RegionSize < v + sizeof(RTL_CRITICAL_SECTION)) continue;
            RTL_CRITICAL_SECTION* cs = (RTL_CRITICAL_SECTION*)v;
            if ((DWORD)(ULONG_PTR)cs->OwningThread == me && cs->RecursionCount == 1) found = cs;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { found = NULL; }
    HeapUnlock(heap);
    if (found && (DWORD)(ULONG_PTR)found->OwningThread == me) found = NULL;   // not the heap's lock after all
    return found;
}

static void NoteHeapOwner(LONGLONG qpc)
{
    DWORD tid = (DWORD)(ULONG_PTR)s_heapLock->OwningThread;
    HeapOwn& o = s_hring[s_hwritten % HRING];
    o.qpc = qpc; o.tid = tid; ++s_hwritten;
    if (!tid || tid == GetCurrentThreadId()) return;
    for (int t = 0; t < s_nThreads; ++t) if (s_threads[t].tid == tid) return;   // sampled this tick already
    auto it = s_ownerHandles.find(tid);
    if (it == s_ownerHandles.end())
    {
        if (s_ownerHandles.size() >= 48) return;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
        it = s_ownerHandles.emplace(tid, h).first;
        if (h)
        {
            char name[64]; ThreadName(h, tid, name, sizeof(name));
            s_names2[tid] = std::string(name) + " [sampled only while it held the heap lock]";
        }
    }
    if (it->second) SampleHandle(it->second, tid);
}

// Auto: the frame thread plus the busiest threads of the last 2 s (at least 10% of a core each).
static void AutoPick(double seconds)
{
    DWORD self = GetCurrentThreadId();
    std::vector<std::pair<ULONGLONG, DWORD>> busy;
    std::unordered_map<DWORD, ULONGLONG> now;
    EachOwnThread(THREAD_QUERY_LIMITED_INFORMATION, [&](HANDLE h, DWORD tid)
    {
        if (tid == self) return false;
        FILETIME c, e, k, u;
        if (GetThreadTimes(h, &c, &e, &k, &u))
        {
            ULONGLONG cpu = ((ULONGLONG)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((ULONGLONG)u.dwHighDateTime << 32 | u.dwLowDateTime);
            now[tid] = cpu;
            auto it = s_cpuLast.find(tid);
            if (it != s_cpuLast.end() && cpu > it->second) busy.push_back({ cpu - it->second, tid });
        }
        return false;
    });
    s_cpuLast.swap(now);
    std::sort(busy.begin(), busy.end(), [](auto& a, auto& b) { return a.first > b.first; });

    std::vector<DWORD> want;
    if (s_frameTid) want.push_back((DWORD)s_frameTid);
    ULONGLONG floor = (ULONGLONG)(seconds * 0.10 * 1e7);   // 100 ns units
    for (auto& b : busy)
    {
        if ((int)want.size() >= s_autoMax) break;
        if (b.first < floor) break;
        if (std::find(want.begin(), want.end(), b.second) == want.end()) want.push_back(b.second);
    }
    // drop auto threads no longer wanted, then add the new ones
    for (int i = 0; i < s_nThreads; )
    {
        Tracked& t = s_threads[i];
        if (!t.byName && std::find(want.begin(), want.end(), t.tid) == want.end())
        {
            CloseHandle(t.h);
            s_threads[i] = s_threads[--s_nThreads];
        }
        else ++i;
    }
    for (DWORD tid : want)
    {
        bool have = false;
        for (int i = 0; i < s_nThreads && !have; ++i) have = s_threads[i].tid == tid;
        if (have) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
        if (h) Track(tid, h, false);
    }
}

static void FindThreads()
{
    DWORD self = GetCurrentThreadId();
    EachOwnThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, [&](HANDLE h, DWORD tid)
    {
        if (tid == self || s_nThreads >= MAX_THREADS) return false;
        for (int i = 0; i < s_nThreads; ++i) if (s_threads[i].tid == tid) return false;
        PWSTR wname = NULL; char name[64] = "";
        if (SUCCEEDED(GetThreadDescription(h, &wname)) && wname)
        {
            WideCharToMultiByte(CP_UTF8, 0, wname, -1, name, sizeof(name), NULL, NULL);
            LocalFree(wname);
        }
        if (s_waitWho && tid == WaitMain()) { Track(tid, h, true); return true; }   // it must be sampled for WaitWho
        if (!name[0] || _stricmp(name, "auto") == 0 || !NameWanted(name)) return false;
        Track(tid, h, true);
        return true;
    });
}

// ----------------------------------------------------------------------------
// GLIDEPATH 0.7.8: [Diagnostics] WaitWho = 1 - who the game thread waits for
// ----------------------------------------------------------------------------
// The engine hands a frame's animation, cloth and physics to 30-100 worker threads and the game thread then waits for
// them; the few sampled threads don't show which job it was. While the game thread has been in a wait for 8 ms or
// more, every other thread is looked at each 2 ms: one that used processor time since the last look is sampled, one
// that didn't is still where it was. Threads asleep for half a second or more and large groups asleep at the same
// place (a pool without work) are left out. Nothing is looked at while the game thread runs.
static const int WW_FRAMES = 24;
struct WwThread { HANDLE h; DWORD tid; ULONGLONG cycles; LONGLONG moved; bool running, seen; UINT64 sig; BYTE n; UINT64 pc[WW_FRAMES]; };
struct WwRec { LONGLONG qpc; DWORD tid; WORD threads; BYTE running, n; UINT64 pc[WW_FRAMES]; };
static std::unordered_map<DWORD, WwThread> s_ww;
static const int WWRING = 8192;
static WwRec* s_wwRing; static LONG64 s_wwWritten;
struct WwLook { LONGLONG qpc; }; static WwLook s_wwLook[1024]; static LONG64 s_wwLooks;
static UINT64 s_waitLo[6], s_waitHi[6];
static bool WaitPc(UINT64 pc) { for (int i = 0; i < 6; ++i) if (pc >= s_waitLo[i] && pc < s_waitHi[i]) return true; return false; }

static void WwRefresh()   // with the 2-second upkeep: new threads in, ended ones out
{
    for (auto& kv : s_ww) kv.second.seen = false;
    DWORD self = GetCurrentThreadId(), main = WaitMain();
    EachOwnThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, [&](HANDLE h, DWORD tid)
    {
        if (tid == self || tid == main) return false;
        auto it = s_ww.find(tid);
        if (it != s_ww.end()) { it->second.seen = true; return false; }
        WwThread w = {}; w.h = h; w.tid = tid; w.seen = true;
        s_ww[tid] = w;
        if (!s_names2.count(tid)) { char nm[64]; ThreadName(h, tid, nm, sizeof(nm)); s_names2[tid] = nm; }
        return true;
    });
    for (auto it = s_ww.begin(); it != s_ww.end();) { if (!it->second.seen) { CloseHandle(it->second.h); it = s_ww.erase(it); } else ++it; }
}
static void WwLookNow()
{
    static Sample keep;
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    struct G { WwThread* w; int n; };
    static std::unordered_map<UINT64, G> groups; groups.clear();
    for (auto& kv : s_ww)
    {
        WwThread& w = kv.second; ULONGLONG c = 0;
        if (!QueryThreadCycleTime(w.h, &c)) continue;
        if (c != w.cycles || !w.n)
        {
            w.running = w.cycles && c != w.cycles; w.cycles = c;
            if (w.running || !w.moved) w.moved = q.QuadPart;
            // the sample goes through the ring's next place, which is then handed back
            LONG64 at = s_written; keep = s_ring[at % RING];
            SampleHandle(w.h, w.tid);
            if (s_written != at)
            {
                const Sample& x = s_ring[at % RING];
                w.n = x.n < WW_FRAMES ? x.n : (BYTE)WW_FRAMES; memcpy(w.pc, x.pc, w.n * sizeof(UINT64));
                s_written = at;
            }
            s_ring[at % RING] = keep;
            UINT64 k = 1469598103934665603ull; for (int i = 0; i < w.n; ++i) k = (k ^ w.pc[i]) * 1099511628211ull;
            w.sig = k;
            if (w.n && WaitPc(w.pc[0])) w.running = false;
        }
        else w.running = false;
        if (!w.n || (!w.running && q.QuadPart - w.moved > s_freq / 2) || (w.pc[0] >= s_waitLo[5] && w.pc[0] < s_waitHi[5])) continue;
        auto& g = groups[w.sig ^ (w.running ? 1 : 0)]; if (!g.n) g.w = &w; ++g.n;
    }
    for (auto& kv : groups)
    {
        const WwThread& w = *kv.second.w;
        if (!w.running && kv.second.n >= 6) continue;   // a pool waiting for work
        WwRec& r = s_wwRing[s_wwWritten % WWRING];
        r.qpc = q.QuadPart; r.tid = w.tid; r.threads = (WORD)kv.second.n; r.running = w.running; r.n = w.n; memcpy(r.pc, w.pc, w.n * sizeof(UINT64));
        ++s_wwWritten;
    }
    s_wwLook[s_wwLooks++ % 1024].qpc = q.QuadPart;
}
// after each round of samples: is the game thread waiting, and for how long now?
static void WwStep(LONG64 before)
{
    static LONGLONG since = 0, lastLook = 0;
    DWORD main = WaitMain();
    for (LONG64 i = before; i < s_written; ++i)
    {
        const Sample& x = s_ring[i % RING];
        if (x.tid != main) continue;
        if (!x.n || !WaitPc(x.pc[0])) { since = 0; return; }
        if (!since) since = x.qpc;
        if (x.qpc - since < s_freq * s_waitWhoMs / 1000 || x.qpc - since > s_freq || x.qpc - lastLook < s_freq / 500) return;
        WwLookNow();
        LARGE_INTEGER q; QueryPerformanceCounter(&q); lastLook = q.QuadPart;
        return;
    }
}
static void WwInit()
{
    static const char* const fn[6] = { "NtWaitForSingleObject", "NtWaitForMultipleObjects", "NtWaitForAlertByThreadId", "NtDelayExecution", "NtRemoveIoCompletion", "NtWaitForWorkViaWorkerFactory" };
    for (int i = 0; i < 6; ++i) { s_waitLo[i] = (UINT64)GetProcAddress(GetModuleHandleA("ntdll.dll"), fn[i]); s_waitHi[i] = s_waitLo[i] ? s_waitLo[i] + 0x20 : 0; }
    s_wwRing = (WwRec*)VirtualAlloc(NULL, sizeof(WwRec) * WWRING, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!s_wwRing) s_waitWho = 0;
}

// ----------------------------------------------------------------------------
// Hitch reports
// ----------------------------------------------------------------------------
struct Request { LONGLONG end, dur; double atMs; };
static Request       s_req[64];
static volatile LONG s_reqHead, s_reqTail;   // the frame thread writes head, the sampler reads tail
static LONG          s_reports;

void SamplerOnHitch(LONGLONG frameEnd, LONGLONG frameTicks, double atMs)
{
    if (!s_on || !s_ring) return;
    LONG h = s_reqHead;
    if (h - s_reqTail >= 64) return;   // full: drop this one
    s_req[h % 64] = { frameEnd, frameTicks, atMs };
    InterlockedExchange(&s_reqHead, h + 1);
}

// The module's exported functions by RVA (Windows' DLLs export the calls games wait in).
// Raw reads are guarded in a helper without C++ objects (__try can't unwind them).
static bool ExportEntry(UINT64 base, DWORD i, DWORD& count, DWORD& rva, const char*& name)
{
    __try
    {
        IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
        IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
        IMAGE_DATA_DIRECTORY& dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (!dd.VirtualAddress) { count = 0; return false; }
        IMAGE_EXPORT_DIRECTORY* ed = (IMAGE_EXPORT_DIRECTORY*)(base + dd.VirtualAddress);
        count = ed->NumberOfNames;
        if (i >= count) return false;
        WORD ord = ((WORD*)(base + ed->AddressOfNameOrdinals))[i];
        rva = ((DWORD*)(base + ed->AddressOfFunctions))[ord];
        if (rva >= dd.VirtualAddress && rva < dd.VirtualAddress + dd.Size) return false;   // forwarded
        name = (const char*)(base + ((DWORD*)(base + ed->AddressOfNames))[i]);
        volatile char c = name[0]; (void)c;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { count = 0; return false; }
}

// GLIDEPATH 0.7.2: a module's .pdata and export table are read in place, and a DLL the game
// unloaded since the last module scan (every 2 s) leaves them pointing at freed memory. Reports
// name samples up to ~3 s old, so they met such modules. The __try guards are not enough: The
// Witcher 3's crash reporter treats ANY first-chance access violation as a crash (it wrote a dump
// and ended the game twice, 2026-12-08, on reads these guards would have handled). So a report
// first asks Windows whether the module is still mapped (no exception possible) and leaves an
// unloaded module's addresses unnamed.
static bool ModAlive(Mod& m)
{
    if (m.aliveReport == s_reports + 1) return m.alive;
    MEMORY_BASIC_INFORMATION mb;
    m.alive = VirtualQuery((void*)m.base, &mb, sizeof(mb)) == sizeof(mb)
              && mb.State == MEM_COMMIT && mb.Type == MEM_IMAGE && (UINT64)mb.AllocationBase == m.base;
    m.aliveReport = s_reports + 1;
    return m.alive;
}

static bool FuncBeginGuarded(const Mod& m, UINT64 pc, DWORD& begin)
{
    __try
    {
        const RUNTIME_FUNCTION* f = FuncOf(m, pc);
        if (!f) return false;
        begin = f->BeginAddress;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void ReadExports(Mod& m)
{
    m.exports = new std::unordered_map<DWORD, std::string>();
    DWORD count = 1, rva = 0; const char* name = NULL;
    for (DWORD i = 0; i < count && i < 20000; ++i)
        if (ExportEntry(m.base, i, count, rva, name)) (*m.exports)[rva] = name;
}

// GLIDEPATH 0.7.2: HotSpots - "module+0xRVA" (a function as the reports name it) to the address range of that
// function chunk, so each sample is checked with two compares
static bool FuncRangeGuarded(const Mod& m, UINT64 pc, DWORD& begin, DWORD& end)
{
    __try
    {
        const RUNTIME_FUNCTION* f = FuncOf(m, pc);
        if (!f) return false;
        begin = f->BeginAddress; end = f->EndAddress;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool HotRange(const char* site, UINT64& lo, UINT64& hi)
{
    const char* plus = strstr(site, "+0x");
    if (!plus) return false;
    std::string mod(site, plus - site);
    UINT64 rva = _strtoui64(plus + 3, NULL, 16);
    for (auto& m : s_mods)
    {
        if (_stricmp(m.name, mod.c_str()) != 0 || !ModAlive(m)) continue;
        DWORD b, e;
        if (!FuncRangeGuarded(m, m.base + rva, b, e)) return false;
        lo = m.base + b; hi = m.base + e;
        return true;
    }
    return false;
}

static std::string Where(UINT64 pc, bool function)
{
    int mi = ModOf(pc);
    char b[160];
    if (mi < 0) { _snprintf_s(b, sizeof(b), _TRUNCATE, "?+0x%llX", (unsigned long long)pc); return b; }
    Mod& m = s_mods[mi];
    UINT64 at = pc;
    if (function && !ModAlive(m)) function = false;   // unloaded since the last scan: raw address only
    if (function) { DWORD begin; if (FuncBeginGuarded(m, pc, begin)) at = m.base + begin; }
    if (function)
    {
        if (!m.exports) ReadExports(m);
        auto it = m.exports->find((DWORD)(at - m.base));
        if (it != m.exports->end()) { _snprintf_s(b, sizeof(b), _TRUNCATE, "%s!%s", m.name, it->second.c_str()); return b; }
    }
    _snprintf_s(b, sizeof(b), _TRUNCATE, "%s+0x%llX", m.name, (unsigned long long)(at - m.base));
    return b;
}

static void WriteModules(FILE* f)
{
    fprintf(f, "MODULES\n");
    for (auto& m : s_mods) fprintf(f, "  %s | 0x%llX | %s\n", m.name, (unsigned long long)(m.end - m.base), m.path);
}

// GLIDEPATH 0.6.9: a sample's top frame is a wait when it is one of the kernel's wait calls
static bool IsWaitLeaf(const std::string& w)
{
    return w.find("WaitForSingleObject") != std::string::npos || w.find("WaitForMultipleObjects") != std::string::npos
        || w.find("WaitForAlertByThreadId") != std::string::npos || w.find("WaitForSynchronizationObject") != std::string::npos
        || w.find("DelayExecution") != std::string::npos || w.find("WaitForWorkViaWorkerFactory") != std::string::npos
        || w.find("RemoveIoCompletion") != std::string::npos;
}
static char StateChar(UINT64 pc)
{
    int mi = ModOf(pc);
    if (mi < 0) return 'o';
    const char* n = s_mods[mi].name;
    if (_strnicmp(n, "ntdll", 5) == 0 || _strnicmp(n, "win32u", 6) == 0 || _strnicmp(n, "KERNELBASE", 10) == 0)
    {
        std::string w = Where(pc, true);
        if (w.find("WaitForSynchronizationObject") != std::string::npos) return 'g';
        return IsWaitLeaf(w) ? '.' : 'k';
    }
    if (_strnicmp(n, "nv", 2) == 0) return 'd';
    if (_strnicmp(n, "D3D12", 5) == 0) return 'm';
    if (strstr(n, ".exe")) return 'x';
    return 'k';
}

// GLIDEPATH 0.7.2: glidepath.cpp - the pipeline builds (2 ms or more) that overlap a time window; t1 = 0 = still running
struct GpPsoSpan { LONGLONG t0, t1; DWORD tid; char kind; bool background; };
int GpPsoSpansIn(LONGLONG from, LONGLONG to, GpPsoSpan* out, int max);

// GLIDEPATH 0.7.2: which pipeline builds overlapped this frame, and how soon before the frame ended the nearest one
// finished. A frame that ends a moment after a build on another thread ends was waiting for that build.
static void ReportPsoBuilds(FILE* f, const Request& r, LONGLONG from, LONGLONG to)
{
    static GpPsoSpan sp[512];   // the sampler thread only
    int n = GpPsoSpansIn(from, to, sp, 512);
    if (n <= 0) { fprintf(f, "  shader builds: none of 2 ms or more during this frame\n"); return; }
    auto ms = [](LONGLONG t) { return t * 1000.0 / s_freq; };
    auto name = [](DWORD tid) {
        static char b[80];
        auto it = s_names2.find(tid);
        if (it != s_names2.end()) _snprintf_s(b, sizeof(b), _TRUNCATE, "%s", it->second.c_str());
        else _snprintf_s(b, sizeof(b), _TRUNCATE, "thread %lu", tid);
        return std::string(b);
    };
    int bg = 0, running = 0, nearI = -1, longI = 0; double longest = -1, nearGap = 1e30, fg = 0;
    for (int i = 0; i < n; ++i)
    {
        const GpPsoSpan& s = sp[i];
        if (s.background) ++bg;
        LONGLONG e = s.t1 ? s.t1 : to;
        if (!s.t1) ++running;
        if (ms(e - s.t0) > longest) { longest = ms(e - s.t0); longI = i; }
        if (!s.background) fg += ms(std::min(e, to) - std::max(s.t0, from));
        if (s.t1 && s.t1 <= to && ms(to - s.t1) < nearGap) { nearGap = ms(to - s.t1); nearI = i; }
    }
    auto kind = [](char k) { return k == 'R' ? "ray tracing" : k == 'C' ? "compute" : k == 'G' ? "graphics" : "stream"; };
    fprintf(f, "  shader builds: %d during this frame (%d on background threads), %d still running at its end | longest %.1f ms (%s, %s%s)\n",
            n, bg, running, longest, name(sp[longI].tid).c_str(), kind(sp[longI].kind), sp[longI].t1 ? "" : ", still running");
    if (nearI >= 0)
    {
        const GpPsoSpan& s = sp[nearI];
        LONGLONG began = r.end - r.dur;
        fprintf(f, "  nearest build end: %.1f ms before the frame ended | %s, %s, %.1f ms build, started %.1f ms %s the frame began\n",
                nearGap, name(s.tid).c_str(), kind(s.kind), ms(s.t1 - s.t0),
                s.t0 <= began ? ms(began - s.t0) : ms(s.t0 - began), s.t0 <= began ? "before" : "after");
    }
    if (fg > 0) fprintf(f, "  builds on normal-priority threads: %.1f ms inside this frame\n", fg);
}

static void WwReport(FILE* f, LONGLONG from, LONGLONG to)
{
    if (!s_waitWho) return;
    int looks = 0;
    for (LONG64 i = s_wwLooks - 1; i >= 0 && i >= s_wwLooks - 1024; --i) { LONGLONG t = s_wwLook[i % 1024].qpc; if (t < from) break; if (t <= to) ++looks; }
    if (!looks) return;
    std::unordered_map<std::string, int> m;
    for (LONG64 i = s_wwWritten - 1; i >= 0 && i >= s_wwWritten - WWRING; --i)
    {
        const WwRec& r = s_wwRing[i % WWRING];
        if (r.qpc < from) break;
        if (r.qpc > to) continue;
        auto nm = s_names2.find(r.tid);
        std::string k = nm != s_names2.end() ? nm->second : "thread";
        if (k.compare(0, 7, "thread ") != 0) while (!k.empty() && ((k.back() >= '0' && k.back() <= '9') || k.back() == ' ')) k.pop_back();
        if (r.threads > 1) { char t[24]; sprintf_s(t, " (%d threads)", r.threads); k += t; }
        k += r.running ? " running: " : " waiting: ";
        std::string last;
        for (int j = 0, got = 0; j < r.n && got < 14; ++j)
        {
            std::string w = Where(r.pc[j], true);
            if (w == last) continue;
            last = w; if (got++) k += " < "; k += w;
        }
        m[k]++;
    }
    std::vector<std::pair<std::string, int>> v(m.begin(), m.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    fprintf(f, "  the game thread waited: %d looks at the other threads meanwhile\n", looks);
    for (size_t i = 0; i < v.size() && i < 30; ++i) fprintf(f, "    in %d: %s\n", v[i].second, v[i].first.c_str());
}

static void Report(const Request& r)
{
    LONGLONG margin = s_freq / 100;   // 10 ms before the frame: the game thread works a frame ahead
    LONGLONG from = r.end - r.dur - margin, to = r.end;
    FILE* f = NULL;
    bool fresh = GetFileAttributesA(s_outPath) == INVALID_FILE_ATTRIBUTES;
    if (fopen_s(&f, s_outPath, "a") || !f) return;
    if (fresh || s_reports == 0)
    {
        fprintf(f, "=== Glidepath hitch recorder - %d Hz on: %s\n", s_hz, s_names);
        WriteModules(f);
    }
    ++s_reports;
    fprintf(f, "\nHITCH %.1f ms at %.1f ms (frame plus 10 ms before it) | samples lost so far: suspend %ld, context %ld (error %lu), empty %ld\n",
            r.dur * 1000.0 / s_freq, r.atMs, s_dropSuspend, s_dropContext, s_lastCtxError, s_dropEmpty);
    if (s_heapLock)
    {
        std::unordered_map<DWORD, int> own; int checks = 0, held = 0;
        LONG64 hl = s_hwritten, hf = hl > HRING ? hl - HRING : 0;
        for (LONG64 i = hl - 1; i >= hf; --i)
        {
            const HeapOwn& o = s_hring[i % HRING];
            if (o.qpc < from) break;
            if (o.qpc > to) continue;
            ++checks;
            if (o.tid) { ++held; own[o.tid]++; }
        }
        std::vector<std::pair<DWORD, int>> v(own.begin(), own.end());
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
        fprintf(f, "  heap lock: held in %d of %d checks", held, checks);
        for (size_t i = 0; i < v.size() && i < 8; ++i)
        {
            auto nm = s_names2.find(v[i].first);
            if (nm != s_names2.end()) fprintf(f, "%s %s x%d", i ? "," : " | by", nm->second.c_str(), v[i].second);
            else fprintf(f, "%s thread %lu x%d", i ? "," : " | by", v[i].first, v[i].second);
        }
        fprintf(f, "\n");
    }
    ReportPsoBuilds(f, r, from, to);
    WwReport(f, from, to);
    LONG64 last = s_written;
    LONG64 first = last > RING ? last - RING : 0;
    // every thread with samples in the window (auto mode can change threads between reports)
    std::vector<DWORD> tids;
    for (LONG64 i = last - 1; i >= first; --i)
    {
        const Sample& s = s_ring[i % RING];
        if (s.qpc < from) break;
        if (s.qpc <= to && std::find(tids.begin(), tids.end(), s.tid) == tids.end()) tids.push_back(s.tid);
    }
    for (DWORD tid : tids)
    {
        std::unordered_map<std::string, int> self, incl;
        int samples = 0;
        for (LONG64 i = last - 1; i >= first; --i)
        {
            const Sample& s = s_ring[i % RING];
            if (s.qpc < from) break;
            if (s.qpc > to || s.tid != tid) continue;
            ++samples;
            self[Where(s.pc[0], true)]++;
            std::vector<std::string> seen;
            for (int k = 0; k < s.n; ++k)
            {
                std::string w = Where(s.pc[k], true);
                if (std::find(seen.begin(), seen.end(), w) == seen.end()) { seen.push_back(w); incl[w]++; }
            }
        }
        auto nm = s_names2.find(tid);
        fprintf(f, "  %s%s: %d samples\n", nm != s_names2.end() ? nm->second.c_str() : "thread", tid == s_frameTid ? " (presents frames)" : "", samples);
        if (!samples) continue;
        auto top = [&](std::unordered_map<std::string, int>& m, const char* label, size_t k) {
            std::vector<std::pair<std::string, int>> v(m.begin(), m.end());
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
            fprintf(f, "    %s:", label);
            for (size_t i = 0; i < v.size() && i < k; ++i) fprintf(f, " %s x%d%s", v[i].first.c_str(), v[i].second, i + 1 < std::min(k, v.size()) ? " |" : "");
            fprintf(f, "\n");
        };
        top(self, "self", (size_t)s_topSelf);
        top(incl, "stack", (size_t)s_topStack);
        // GLIDEPATH 0.6.9: the flattened lists above cannot show which caller a wait belongs to. WaitStacks = N
        // prints the N most frequent complete stacks (leaf first, "<" = called by) of this thread's samples that
        // sit in a wait call, so "who waits for what" reads straight off the report.
        if (s_waitStacks > 0)
        {
            std::unordered_map<std::string, int> stacks;
            for (LONG64 i = last - 1; i >= first; --i)
            {
                const Sample& s = s_ring[i % RING];
                if (s.qpc < from) break;
                if (s.qpc > to || s.tid != tid || !s.n) continue;
                if (!IsWaitLeaf(Where(s.pc[0], true))) continue;
                std::string chain;
                for (int k = 0; k < s.n && k < 40; ++k) { if (k) chain += " < "; chain += Where(s.pc[k], true); }
                if (s.n > 40) chain += " < ...";
                stacks[chain]++;
            }
            std::vector<std::pair<std::string, int>> v(stacks.begin(), stacks.end());
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
            for (size_t i = 0; i < v.size() && i < (size_t)s_waitStacks; ++i)
                fprintf(f, "    wait x%d: %s\n", v[i].second, v[i].first.c_str());
        }
    }
    // GLIDEPATH 0.7.0: BusyStacks = N - this thread's working samples (not in a wait call), grouped by what is on top
    // (the graphics driver, D3D12Core, another DLL by name, or the game's code) and the first 4 game-code return
    // addresses under it (the leaf's own address left out, so one game function's samples group together). The N
    // biggest groups are printed; the counts add up to the thread's working samples.
    if (s_busyStacks > 0)
    {
        for (DWORD tid : tids)
        {
            std::unordered_map<std::string, int> groups; int busy = 0;
            for (LONG64 i = last - 1; i >= first; --i)
            {
                const Sample& s = s_ring[i % RING];
                if (s.qpc < from) break;
                if (s.qpc > to || s.tid != tid || !s.n) continue;
                std::string leaf = Where(s.pc[0], true);
                if (IsWaitLeaf(leaf)) continue;
                ++busy;
                char c = StateChar(s.pc[0]);
                std::string key;
                int mi = ModOf(s.pc[0]);
                if (c == 'x') key = "[game]";
                else { key = "["; key += c; key += ' '; key += mi >= 0 ? s_mods[mi].name : "?"; key += "]"; }
                int got = 0;
                for (int k = 1; k < s.n && got < 4; ++k)
                {
                    int m = ModOf(s.pc[k]);
                    if (m < 0 || !strstr(s_mods[m].name, ".exe")) continue;
                    key += got ? " < " : " "; key += Where(s.pc[k], true); ++got;
                }
                groups[key]++;
            }
            auto nm = s_names2.find(tid);
            fprintf(f, "  busy %s: %d working samples\n", nm != s_names2.end() ? nm->second.c_str() : "thread", busy);
            std::vector<std::pair<std::string, int>> v(groups.begin(), groups.end());
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
            for (size_t i = 0; i < v.size() && i < (size_t)s_busyStacks; ++i)
                fprintf(f, "    busy x%d: %s\n", v[i].second, v[i].first.c_str());
        }
    }
    // GLIDEPATH 0.7.2: While = Thread:function - what the other sampled threads were doing at the moments the named
    // thread had that function (named as the reports name it, e.g. witcher3.exe+0x1D05CCE) on its stack. First the
    // function's callers on that thread (return addresses), then for each other thread (threads named stem+number,
    // three or more, counted together as stem*) its samples taken within half a sample period of such a moment,
    // grouped: "[wait]" or what is on top, the top function when it is the game's, and up to 6 game frames under it.
    // Names who a waiting thread is really waiting for. Measurement only.
    if (s_whileSite[0])
    {
        std::vector<LONGLONG> at; std::vector<std::pair<LONGLONG, DWORD>> atTid;
        std::unordered_map<std::string, int> callers; int wtotal = 0;
        // GLIDEPATH 0.7.2: the thread may be a group (stem*), and the site an address range of the sample's top frame
        // (module+0xLO-0xHI: e.g. a spin loop inside a big function)
        size_t tlen = strlen(s_whileThread);
        bool tStem = tlen && s_whileThread[tlen - 1] == '*';
        UINT64 rLo = 0, rHi = 0;
        {
            const char* plus = strstr(s_whileSite, "+0x");
            const char* dash = plus ? strchr(plus + 3, '-') : NULL;
            if (dash)
            {
                std::string mod(s_whileSite, plus - s_whileSite);
                for (auto& m : s_mods)
                    if (_stricmp(m.name, mod.c_str()) == 0)
                    {
                        rLo = m.base + _strtoui64(plus + 3, NULL, 16);
                        const char* h = dash + 1; if (h[0] == '0' && (h[1] == 'x' || h[1] == 'X')) h += 2;
                        rHi = m.base + _strtoui64(h, NULL, 16);
                        break;
                    }
            }
        }
        for (LONG64 i = first; i < last; ++i)
        {
            const Sample& s = s_ring[i % RING];
            if (s.qpc < from || s.qpc > to || !s.n) continue;
            auto nm = s_names2.find(s.tid);
            if (nm == s_names2.end()) continue;
            if (tStem ? _strnicmp(nm->second.c_str(), s_whileThread, tlen - 1) != 0 : _stricmp(nm->second.c_str(), s_whileThread) != 0) continue;
            ++wtotal;
            if (rHi)
            {
                if (s.pc[0] >= rLo && s.pc[0] < rHi)
                {
                    atTid.push_back({ s.qpc, s.tid });
                    callers[s.n > 1 ? Where(s.pc[1], false) : std::string("?")]++;
                }
                continue;
            }
            for (int k = 0; k < s.n; ++k)
                if (Where(s.pc[k], true) == s_whileSite)
                {
                    atTid.push_back({ s.qpc, s.tid });
                    callers[k + 1 < s.n ? Where(s.pc[k + 1], false) : std::string("?")]++;
                    break;
                }
        }
        std::sort(atTid.begin(), atTid.end());
        for (auto& x : atTid) at.push_back(x.first);
        fprintf(f, "  while %s in %s: %d of its %d samples\n", s_whileThread, s_whileSite, (int)at.size(), wtotal);
        {
            std::vector<std::pair<std::string, int>> v(callers.begin(), callers.end());
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
            for (size_t i = 0; i < v.size() && i < 4; ++i) fprintf(f, "    called from %s x%d\n", v[i].first.c_str(), v[i].second);
        }
        if (!at.empty())
        {
            LONGLONG half = s_freq / (s_hz > 0 ? s_hz : 1000) / 2;
            auto stem = [](const std::string& n) { size_t e = n.size(); while (e && n[e - 1] >= '0' && n[e - 1] <= '9') --e; return n.substr(0, e); };
            std::unordered_map<std::string, int> stems;
            for (DWORD tid : tids) { auto nm = s_names2.find(tid); if (nm != s_names2.end()) stems[stem(nm->second)]++; }
            std::vector<std::string> order;
            std::unordered_map<std::string, std::unordered_map<std::string, int>> groups;
            std::unordered_map<std::string, int> counts;
            for (LONG64 i = first; i < last; ++i)
            {
                const Sample& s = s_ring[i % RING];
                if (s.qpc < from || s.qpc > to || !s.n) continue;
                auto it = std::lower_bound(at.begin(), at.end(), s.qpc - half);
                bool nearOther = false;   // a moment of a waiting thread other than this one
                for (size_t j = it - at.begin(); j < at.size() && at[j] <= s.qpc + half; ++j)
                    if (atTid[j].second != s.tid) { nearOther = true; break; }
                if (!nearOther) continue;
                auto nm = s_names2.find(s.tid);
                std::string who = nm != s_names2.end() ? nm->second : "thread";
                if (stems[stem(who)] >= 3) who = stem(who) + "*";
                if (!counts.count(who)) order.push_back(who);
                counts[who]++;
                std::string leaf = Where(s.pc[0], true);
                char c = StateChar(s.pc[0]);
                std::string key;
                int mi = ModOf(s.pc[0]);
                if (IsWaitLeaf(leaf)) key = c == 'g' ? "[wait GPU]" : "[wait]";
                else if (c == 'x') key = "[game] " + leaf;
                else { key = "["; key += c; key += ' '; key += mi >= 0 ? s_mods[mi].name : "?"; key += "]"; }
                int got = 0;
                for (int k = 1; k < s.n && got < 6; ++k)
                {
                    int m = ModOf(s.pc[k]);
                    if (m < 0 || !strstr(s_mods[m].name, ".exe")) continue;
                    key += " < "; key += Where(s.pc[k], true); ++got;
                }
                groups[who][key]++;
            }
            for (auto& who : order)
            {
                fprintf(f, "    meanwhile %s: %d samples\n", who.c_str(), counts[who]);
                std::vector<std::pair<std::string, int>> v(groups[who].begin(), groups[who].end());
                std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
                for (size_t i = 0; i < v.size() && i < 10; ++i) fprintf(f, "      x%d: %s\n", v[i].second, v[i].first.c_str());
            }
        }
    }
    // GLIDEPATH 0.7.2: HotSpots = function,function... - where inside each function the time goes: every sample (any
    // sampled thread) with the function on its stack is counted at the exact address it was at in that function -
    // "self" where the function itself was running, "call" at the call instruction's return address when a callee
    // was. Big functions report as one line elsewhere; this splits them into loops and calls. Measurement only.
    for (int h = 0; h < s_nHot; ++h)
    {
        std::unordered_map<std::string, int> selfAt, callAt; int n = 0;
        UINT64 lo = 0, hi = 0;
        if (!HotRange(s_hot[h], lo, hi)) { fprintf(f, "  hotspots in %s: not found\n", s_hot[h]); continue; }
        for (LONG64 i = first; i < last; ++i)
        {
            const Sample& s = s_ring[i % RING];
            if (s.qpc < from || s.qpc > to || !s.n) continue;
            for (int k = 0; k < s.n; ++k)
                if (s.pc[k] >= lo && s.pc[k] < hi)
                {
                    ++n;
                    (k == 0 ? selfAt : callAt)[Where(s.pc[k], false)]++;
                    break;
                }
        }
        int nSelf = 0; for (auto& e : selfAt) nSelf += e.second;
        fprintf(f, "  hotspots in %s: %d samples, %d self\n", s_hot[h], n, nSelf);
        auto list = [&](std::unordered_map<std::string, int>& m, const char* label) {
            std::vector<std::pair<std::string, int>> v(m.begin(), m.end());
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
            fprintf(f, "    %s:", label);
            for (size_t i = 0; i < v.size() && i < 24; ++i) fprintf(f, " %s x%d", v[i].first.c_str(), v[i].second);
            fprintf(f, "\n");
        };
        list(selfAt, "self at");
        list(callAt, "call at");
    }
    // GLIDEPATH 0.6.9: Timeline = 1 - every thread's samples in time order, one character each, so the lines can
    // be read side by side: '.' waiting (a wait call on top), 'g' waiting for the GPU (WaitForSynchronizationObject),
    // 'd' in the graphics driver, 'm' in D3D12Core, 'k' in another system DLL, 'x' in the game's code, 'o' elsewhere.
    if (s_timeline)
    {
        fprintf(f, "  timeline (%d Hz, one character per sample, oldest first):\n", s_hz);
        for (DWORD tid : tids)
        {
            std::string line;
            for (LONG64 i = first; i < last; ++i)   // oldest first
            {
                const Sample& s = s_ring[i % RING];
                if (s.qpc < from || s.qpc > to || s.tid != tid) continue;
                line += s.n ? StateChar(s.pc[0]) : '?';
            }
            auto nm = s_names2.find(tid);
            fprintf(f, "    %-28.28s %s\n", nm != s_names2.end() ? nm->second.c_str() : "thread", line.c_str());
        }
    }
    fclose(f);
}

// GLIDEPATH 0.6.8: once, 90 s in - the largest blocks of committed private read-write memory (one VirtualAlloc
// each), by size. A runtime's big fixed blocks show here: Black Myth: Wukong hands Mono its nursery through Unreal's
// allocator as nursery + alignment + 16 bytes, so its default 16 MB nursery is a 32832 KB block and a 64 MB one
// (console variable USharp.Mono.GCParams) a 131136 KB block.
static void LogBigRegions()
{
    struct Blk { UINT64 base, size; };
    static Blk top[20]; int n = 0;
    MEMORY_BASIC_INFORMATION mbi;
    UINT64 curBase = 0, curSize = 0;
    auto flush = [&]()
    {
        if (curSize < (24ull << 20) || (void*)curBase == (void*)s_ring) return;
        int i = n < 20 ? n++ : 19;
        if (i == 19 && n == 20 && top[19].size >= curSize) return;
        top[i] = { curBase, curSize };
        for (; i > 0 && top[i - 1].size < top[i].size; --i) std::swap(top[i - 1], top[i]);
    };
    for (UINT64 a = 0x10000; a < 0x7FFFFFFE0000ull && VirtualQuery((LPCVOID)a, &mbi, sizeof(mbi)) == sizeof(mbi); a = (UINT64)mbi.BaseAddress + mbi.RegionSize)
    {
        bool want = mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE;
        if (want && (UINT64)mbi.AllocationBase == curBase) { curSize += mbi.RegionSize; continue; }
        flush();
        curBase = want ? (UINT64)mbi.AllocationBase : 0; curSize = want ? mbi.RegionSize : 0;
    }
    flush();
    char line[1200]; size_t w = 0;
    for (int i = 0; i < n; ++i)
    {
        int k = _snprintf_s(line + w, sizeof(line) - w, _TRUNCATE, "%s%llu KB", i ? ", " : "", (unsigned long long)(top[i].size >> 10));
        if (k > 0) w += k;
    }
    SLOG("MEMMAP: the %d largest private read-write blocks of 24 MB or more: %s", n, n ? line : "none");
}

static DWORD WINAPI SamplerThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    SetThreadDescription(GetCurrentThread(), L"Glidepath hitch recorder");
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LONGLONG period = 10000000ll / s_hz;   // 100 ns units
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    LONGLONG lastScan = 0;
    s_heapLock = FindHeapLock();
    SLOG(s_heapLock ? "HITCHREC: the process heap's lock found - each report says who held it" : "HITCHREC: the process heap's lock not found (not a classic heap) - no owner lines");
    for (;;)
    {
        QueryPerformanceCounter(&q);
        if (q.QuadPart - lastScan > s_freq * 2)   // new threads and modules every 2 s
        {
            double secs = lastScan ? (double)(q.QuadPart - lastScan) / s_freq : 0;
            lastScan = q.QuadPart;
            BuildModules();
            if (s_nThreads < MAX_THREADS) FindThreads();   // until every configured thread is found (new ones keep appearing)
            if (s_auto) AutoPick(secs);
            if (s_waitWho) WwRefresh();
            {   // 0.7.8: this thread runs above every other one, so its own upkeep has to stay short
                LARGE_INTEGER e; QueryPerformanceCounter(&e);
                double ms = (e.QuadPart - lastScan) * 1000.0 / s_freq;
                static int told = 0;
                if (ms >= 8.0 && secs > 0 && told < 5) { ++told; SLOG("HITCHREC: looking over the threads and DLLs took %.1f ms", ms); }
            }
            static LONGLONG first = 0; static bool mapped = false;
            if (!first) first = q.QuadPart;
            if (!mapped && q.QuadPart - first > s_freq * 90) { mapped = true; LogBigRegions(); }
        }
        LONG64 before = s_written;
        for (int t = 0; t < s_nThreads; ++t) SampleThread(t);
        if (s_waitWho) WwStep(before);
        if (s_heapLock) NoteHeapOwner(q.QuadPart);
        static LONGLONG lastTest = 0;
        if (s_testEverySec && q.QuadPart - lastTest > s_freq * s_testEverySec)
        {
            // GLIDEPATH 0.7.2: the whole time since the last timer report (was the last 200 ms), so
            // TestReportEverySec works as a CPU profile of ordinary frames; the ring keeps ~3-4 s
            if (lastTest) Report({ q.QuadPart, q.QuadPart - lastTest, 0.0 });
            lastTest = q.QuadPart;
        }
        while (s_reqTail != s_reqHead)
        {
            Request r = s_req[s_reqTail % 64];
            InterlockedIncrement(&s_reqTail);
            // the summing up (up to some 10 ms) must not push a thread of the game aside
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            Report(r);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        }
        if (timer)
        {
            LARGE_INTEGER due; due.QuadPart = -period;
            SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
            WaitForSingleObject(timer, 100);
        }
        else Sleep(1);
    }
}

// ----------------------------------------------------------------------------
// Interface (glidepath.cpp)
// ----------------------------------------------------------------------------
void SamplerSetLog(PFN_Log fn) { s_log = fn; }
void SamplerNoteFrameThread() { DWORD t = GetCurrentThreadId(); if (s_frameTid != t) s_frameTid = t; }

void SamplerInit(const char* ini, const char* dir)
{
    s_on = GetPrivateProfileIntA("Diagnostics", "HitchRecorder", 0, ini) || DiagnoseOn(ini) ? 1 : 0;
    s_hz = GetPrivateProfileIntA("Diagnostics", "SampleHz", 1000, ini);
    // GLIDEPATH 0.6.8: how many functions each thread's lines list (more = a hitch can be added up by library)
    s_topSelf = GetPrivateProfileIntA("Diagnostics", "TopSelf", 8, ini); if (s_topSelf < 1) s_topSelf = 1;
    s_topStack = GetPrivateProfileIntA("Diagnostics", "TopStack", 24, ini); if (s_topStack < 1) s_topStack = 1;
    s_waitStacks = GetPrivateProfileIntA("Diagnostics", "WaitStacks", 0, ini); if (s_waitStacks > 20) s_waitStacks = 20;
    s_busyStacks = GetPrivateProfileIntA("Diagnostics", "BusyStacks", 0, ini); if (s_busyStacks > 40) s_busyStacks = 40;
    s_timeline = GetPrivateProfileIntA("Diagnostics", "Timeline", 0, ini);
    s_waitWho = GetPrivateProfileIntA("Diagnostics", "WaitWho", 0, ini);
    s_waitWhoMs = GetPrivateProfileIntA("Diagnostics", "WaitWhoMs", 8, ini); if (s_waitWhoMs < 2) s_waitWhoMs = 2;
    s_autoMax = GetPrivateProfileIntA("Diagnostics", "AutoThreads", 5, ini); if (s_autoMax < 1) s_autoMax = 1; if (s_autoMax > 16) s_autoMax = 16;
    if (s_hz < 100 || s_hz > 4000) s_hz = 1000;
    s_testEverySec = GetPrivateProfileIntA("Diagnostics", "TestReportEverySec", 0, ini);
    GetPrivateProfileStringA("Diagnostics", "Threads", "GameThread,RenderThread,RHIThread", s_names, sizeof(s_names), ini);
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = f.QuadPart;
    {
        char w[200] = {};
        GetPrivateProfileStringA("Diagnostics", "While", "", w, sizeof(w), ini);
        char* colon = strchr(w, ':');
        if (colon && colon[1])
        {
            *colon = 0;
            strncpy_s(s_whileThread, sizeof(s_whileThread), w, _TRUNCATE);
            strncpy_s(s_whileSite, sizeof(s_whileSite), colon + 1, _TRUNCATE);
            for (char* p = s_whileSite; *p; ++p) if (*p == ' ') { *p = 0; break; }
        }
        char hs[800] = {}; char* ctx = NULL;
        GetPrivateProfileStringA("Diagnostics", "HotSpots", "", hs, sizeof(hs), ini);
        for (char* t = strtok_s(hs, ", ", &ctx); t && s_nHot < 8; t = strtok_s(NULL, ", ", &ctx))
            strncpy_s(s_hot[s_nHot++], sizeof(s_hot[0]), t, _TRUNCATE);
    }
    {
        char list[256]; strncpy_s(list, sizeof(list), s_names, _TRUNCATE);
        char* ctx = NULL;
        for (char* w = strtok_s(list, ", ", &ctx); w; w = strtok_s(NULL, ", ", &ctx)) if (_stricmp(w, "auto") == 0) s_auto = true;
    }
    _snprintf_s(s_outPath, sizeof(s_outPath), _TRUNCATE, "%sglidepath_hitches.txt", dir);
    SLOG("config: [Diagnostics] HitchRecorder = %d | SampleHz = %d | Threads = %s", s_on, s_hz, s_names);
    if (!s_on) return;
    DeleteFileA(s_outPath);   // one launch per file
    s_ring = (Sample*)VirtualAlloc(NULL, sizeof(Sample) * RING, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!s_ring) { s_on = 0; SLOG("HITCHREC: no memory - off"); return; }
    if (s_waitWho) WwInit();
    HANDLE t = CreateThread(NULL, 0, SamplerThread, NULL, 0, NULL);
    if (t) CloseHandle(t); else s_on = 0;
    SLOG("HITCHREC: %s - reports to glidepath_hitches.txt", s_on ? "on" : "FAILED to start");
}
