// GLIDEPATH 0.7.10: [Advanced] CacheCores = pin - the game stays on the big-cache half of the processor, and its busy
// threads each get a processor of their own there.
//
// CacheCores = 1 / auto gives the process a processor mask and leaves the rest to Windows. On 2026-12-14 that turned out
// not to be enough, twice over (Black Myth: Wukong and CONTROL Resonant ran on the other half after a restart):
//  - One SetThreadGroupAffinity call takes a thread out of the process's mask, and Windows then lifts the mask for the
//    whole process. Unreal Engine 5 places its named threads with that call.
//  - Windows keeps the big-cache half parked unless it has decided the program in front is a game (AMD's driver steers
//    that way). A process that IS held to that half then has its threads packed onto a core or two: in tools/corestest
//    a frame of 2.9 ms takes 4.7-5.0 ms, one in a hundred over 13 ms.
// A thread that may only run on one processor runs there, parked or not. So here:
//  - SetThreadGroupAffinity is kept inside the mask (hooked in KERNELBASE; who asked is logged).
//  - Every 200 ms the process's threads are looked over. A thread that used 15% of a processor or more gets one of its
//    own, physical cores first, and keeps it until it has been quiet for 2 s. All other threads share the processors
//    nobody owns (always at least one whole core). A thread the engine itself tied to fewer processors is left alone.
// tools/corestest, 30 s runs with Windows not in game mode: frames later than their 7 ms - Windows alone 0 (work on the
// other half), CacheCores = 1 with an engine that stays 2-28, this 0 (once 1 in eight runs), all work on the big-cache half.
//  - If something else changes the process's mask (a tool like Process Lasso), everything is put back and this stops.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <intrin.h>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
typedef LONG (NTAPI* PFN_NextThread)(HANDLE proc, HANDLE thread, ACCESS_MASK access, ULONG attrs, ULONG flags, PHANDLE next);
typedef LONG (NTAPI* PFN_QueryThread)(HANDLE thread, int cls, PVOID info, ULONG len, PULONG ret);
typedef BOOL (WINAPI* PFN_SetGroup)(HANDLE, const GROUP_AFFINITY*, PGROUP_AFFINITY);
typedef HRESULT (WINAPI* PFN_GetDesc)(HANDLE, PWSTR*);

static PFN_Log s_log; static PFN_SetGroup o_SetGroup;
static DWORD_PTR s_mask;                    // the big-cache half
static volatile LONG s_on, s_clamped;
static thread_local bool t_own;             // a Glidepath thread that is meant to leave the mask (the preload's spare cores)
static void* volatile s_askers[6]; static volatile LONG s_nAskers;

void CorePinOwnCall(bool on) { t_own = on; }

static BOOL WINAPI h_SetGroup(HANDLE thread, const GROUP_AFFINITY* want, PGROUP_AFFINITY prev)
{
    if (!s_on || t_own || !want || want->Group != 0 || !(want->Mask & ~(KAFFINITY)s_mask)) return o_SetGroup(thread, want, prev);
    GROUP_AFFINITY g = *want;
    KAFFINITY inside = g.Mask & s_mask;
    g.Mask = inside ? inside : s_mask;
    if (InterlockedIncrement(&s_clamped) <= 64)
    {   // who asks: the first few different places, named in the log by the balancer
        void* from = _ReturnAddress(); bool known = false;
        for (LONG i = 0; i < s_nAskers && i < 6; ++i) if (((UINT_PTR)s_askers[i] ^ (UINT_PTR)from) < 0x10000) known = true;
        if (!known) { LONG i = InterlockedIncrement(&s_nAskers) - 1; if (i < 6) s_askers[i] = from; }
    }
    return o_SetGroup(thread, &g, prev);
}

struct Th { DWORD tid; ULONGLONG cpu; float load; int own; int calm; DWORD_PTR set; BYTE kind; BYTE seen; };   // kind: 0 new, 1 managed, 2 left alone
static Th s_th[1024];
static Th* Slot(DWORD tid)
{
    Th* empty = NULL;
    for (unsigned i = 0, k = tid * 2654435761u; i < 64; ++i)
    {
        Th& t = s_th[(k + i) & 1023];
        if (t.tid == tid) return &t;
        if (!t.tid && !empty) empty = &t;
    }
    if (empty) { *empty = {}; empty->tid = tid; empty->own = -1; }
    return empty;
}

static DWORD WINAPI Balancer(LPVOID)
{
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    PFN_NextThread next = (PFN_NextThread)GetProcAddress(nt, "NtGetNextThread");
    PFN_QueryThread query = (PFN_QueryThread)GetProcAddress(nt, "NtQueryInformationThread");
    PFN_GetDesc desc = (PFN_GetDesc)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");
    if (!next) { s_log("CORES: this Windows can't list the game's threads - CacheCores = pin only keeps the mask"); return 0; }
    HMODULE self = NULL; MEMORY_BASIC_INFORMATION mi = {};
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)&Balancer, &self);
    UINT_PTR selfLo = (UINT_PTR)self, selfHi = selfLo;
    if (self) { auto* dos = (IMAGE_DOS_HEADER*)self; selfHi = selfLo + ((IMAGE_NT_HEADERS*)((BYTE*)self + dos->e_lfanew))->OptionalHeader.SizeOfImage; }

    // the processors of the half: one of each core from the top core down, then the second ones; the lowest stay shared
    int order[64], nOrder = 0, nBits = 0;
    for (int b = 0; b < 64; ++b) if (s_mask >> b & 1) ++nBits;
    {
        DWORD len = 0; GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
        BYTE* buf = (BYTE*)malloc(len ? len : 1); DWORD_PTR cores[64]; int nc = 0;
        if (len && GetLogicalProcessorInformationEx(RelationProcessorCore, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf, &len))
            for (DWORD off = 0; off < len && nc < 64; )
            {
                auto* e = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf + off);
                if (e->Relationship == RelationProcessorCore && e->Processor.GroupMask[0].Group == 0 && (e->Processor.GroupMask[0].Mask & s_mask))
                    cores[nc++] = e->Processor.GroupMask[0].Mask & s_mask;
                off += e->Size;
            }
        free(buf);
        // The lowest core is never owned: whatever else happens, the threads that share have one whole core to
        // themselves, not just the second halves of cores busy threads sit on.
        for (int pass = 0; pass < 8; ++pass)        // pass 0: each core's first processor, 1: its second ...
            for (int c = nc - 1; c >= (nc > 1 ? 1 : 0); --c)
            {
                int k = 0;
                for (int b = 0; b < 64; ++b) if (cores[c] >> b & 1) { if (k++ == pass) order[nOrder++] = b; }
            }
    }
    int maxOwn = nOrder;
    s_log("CORES: CacheCores = pin - the game is held to mask 0x%llX; busy threads get one of %d processors each, %d stay shared", (unsigned long long)s_mask, maxOwn, nBits - maxOwn);

    int owner[64]; for (int& o : owner) o = 0;      // tid per processor bit, 0 = free
    // How busy a thread was comes from its cycle count: Windows' thread times only move in 15.6 ms steps, which made
    // threads that do 2% look like 15% now and then.
    LARGE_INTEGER qf, q0, q1; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0);
    ULONG64 c0 = __rdtsc(); Sleep(50); ULONG64 c1 = __rdtsc(); QueryPerformanceCounter(&q1);
    const double cyclesPerSec = (double)(c1 - c0) * qf.QuadPart / (double)(q1.QuadPart - q0.QuadPart);
    LARGE_INTEGER lastQ = q1; int tick = 0, saidAskers = 0; LONG saidClamped = 0;
    for (;;)
    {
        Sleep(200);
        LARGE_INTEGER nowQ; QueryPerformanceCounter(&nowQ); double dt = (double)(nowQ.QuadPart - lastQ.QuadPart) / qf.QuadPart * cyclesPerSec; lastQ = nowQ; if (dt <= 0) continue;
        DWORD_PTR proc = 0, sys = 0;
        HANDLE hs[1024]; int nh = 0;
        for (HANDLE h = NULL, n = NULL; nh < 1024 && next(GetCurrentProcess(), h, THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION, 0, 0, &n) >= 0; h = n) hs[nh++] = n;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) || proc != s_mask)
        {   // not ours to fight: a tool set its own mask for this game
            for (int i = 0; i < nh; ++i) { Th* t = Slot(GetThreadId(hs[i])); if (t && t->kind == 1 && t->set) SetThreadAffinityMask(hs[i], proc); CloseHandle(hs[i]); }
            InterlockedExchange(&s_on, 0);
            s_log("CORES: the process's processor mask is now 0x%llX, not the 0x%llX set here - something else changed it (a tool like Process Lasso?). Pinning stops; threads are back on that mask",
                  (unsigned long long)proc, (unsigned long long)s_mask);
            return 0;
        }
        for (Th& t : s_th) t.seen = 0;
        Th* list[1024]; int nl = 0;
        for (int i = 0; i < nh; ++i)
        {
            Th* t = Slot(GetThreadId(hs[i])); if (!t) { CloseHandle(hs[i]); continue; }   // the table is full: left to Windows
            t->seen = 1; list[nl] = t; hs[nl++] = hs[i];   // (closed below; slots without a table entry were skipped)
            ULONG64 cpu = 0;
            if (QueryThreadCycleTime(hs[nl - 1], &cpu))
            {
                float cur = t->cpu ? (float)((cpu - t->cpu) / dt) : 0; t->cpu = cpu;
                t->load = cur > t->load * 0.75f ? cur : t->load * 0.75f;
            }
            if (t->kind == 0)
            {   // first sight: ours to place if it may use the whole half; Glidepath's own threads only ever share
                GROUP_AFFINITY ga = {}; UINT_PTR start = 0;
                bool whole = GetThreadGroupAffinity(hs[nl - 1], &ga) && ga.Group == 0 && ga.Mask == s_mask;
                if (query) query(hs[nl - 1], 9 /* the start address */, &start, sizeof(start), NULL);
                t->kind = whole ? 1 : 2;
                if (start >= selfLo && start < selfHi) t->own = -2;   // never owns a processor
            }
            else if (t->kind == 1 && t->set)
            {   // the engine tied it down itself after we placed it: its choice
                GROUP_AFFINITY ga = {};
                if (GetThreadGroupAffinity(hs[nl - 1], &ga) && ga.Mask != t->set)
                {
                    if (ga.Mask == s_mask) t->set = 0;   // it asked for everything (Unreal's "no affinity"): placed again below
                    else { if (t->own >= 0) { owner[t->own] = 0; t->own = -1; } t->kind = 2; }
                }
            }
        }
        for (int b = 0; b < 64; ++b)
            if (owner[b]) { Th* t = Slot((DWORD)owner[b]); if (!t || !t->seen || t->own != b) owner[b] = 0; }   // its thread ended
        for (Th& t : s_th) if (t.tid && !t.seen) t = {};
        // who gives a processor back, who gets one
        for (int i = 0; i < nl; ++i)
        {
            Th* t = list[i]; if (t->kind != 1 || t->own < 0) continue;
            if (t->load >= 0.05f) t->calm = 0; else if (++t->calm >= 10) { owner[t->own] = 0; t->own = -1; t->calm = 0; }
        }
        for (;;)
        {
            Th* best = NULL;
            for (int i = 0; i < nl; ++i) { Th* t = list[i]; if (t->kind == 1 && t->own == -1 && t->load >= 0.15f && (!best || t->load > best->load)) best = t; }
            int free_ = -1;
            for (int i = 0; i < maxOwn && free_ < 0; ++i) if (!owner[order[i]]) free_ = order[i];
            if (!best || free_ < 0) break;
            best->own = free_; owner[free_] = (int)best->tid; best->calm = 0;
        }
        DWORD_PTR pool = s_mask; int owned = 0;
        for (int b = 0; b < 64; ++b) if (owner[b]) { pool &= ~((DWORD_PTR)1 << b); ++owned; }
        for (int i = 0; i < nl; ++i)
        {
            Th* t = list[i];
            if (t->kind == 1)
            {
                DWORD_PTR want = t->own >= 0 ? (DWORD_PTR)1 << t->own : pool;
                if (t->set != want && SetThreadAffinityMask(hs[i], want)) t->set = want;
            }
            CloseHandle(hs[i]);
        }
        // the log: who asked to leave, and every 30 s where things stand
        while (saidAskers < s_nAskers && saidAskers < 6)
        {
            void* a = s_askers[saidAskers++]; HMODULE m = NULL; char path[MAX_PATH] = "?";
            if (a && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) && m) GetModuleFileNameA(m, path, MAX_PATH);
            const char* name = strrchr(path, '\\'); name = name ? name + 1 : path;
            s_log("CORES: %s+0x%llX asked for processors outside the game's half (SetThreadGroupAffinity) - kept inside", name, (unsigned long long)((UINT_PTR)a - (UINT_PTR)m));
        }
        if (++tick % 150 == 5 || tick == 30)   // after 1 s and 6 s, then every 30 s
        {
            char who[900]; int w = 0; who[0] = 0; int shown = 0;
            for (int i = 0; i < maxOwn && shown < 14; ++i)
            {
                int b = order[i]; if (!owner[b]) continue;
                Th* t = Slot((DWORD)owner[b]); char nm[48] = "";
                HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)owner[b]);
                if (h && desc) { PWSTR d = NULL; if (SUCCEEDED(desc(h, &d)) && d) { WideCharToMultiByte(CP_UTF8, 0, d, -1, nm, sizeof(nm), NULL, NULL); LocalFree(d); } }
                if (h) CloseHandle(h);
                if (!nm[0])
                {   // no name: where its code starts says whose it is
                    UINT_PTR start = 0; HMODULE m = NULL; char path[MAX_PATH] = "";
                    HANDLE q = OpenThread(THREAD_QUERY_INFORMATION, FALSE, (DWORD)owner[b]);
                    if (q) { if (query) query(q, 9, &start, sizeof(start), NULL); CloseHandle(q); }
                    if (start && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)start, &m) && m) GetModuleFileNameA(m, path, MAX_PATH);
                    const char* fn = strrchr(path, '\\'); fn = fn ? fn + 1 : path;
                    if (fn[0]) _snprintf_s(nm, sizeof(nm), _TRUNCATE, "%s+0x%llX", fn, (unsigned long long)(start - (UINT_PTR)m)); else _snprintf_s(nm, sizeof(nm), _TRUNCATE, "thread %d", owner[b]);
                }
                w += _snprintf_s(who + w, sizeof(who) - w, _TRUNCATE, "%s%s %.0f%% on %d", w ? ", " : "", nm, t ? t->load * 100 : 0.0f, b); ++shown;
            }
            LONG cl = s_clamped;
            s_log("CORES: %d of %d threads have a processor of their own%s%s | the others share %d | %ld calls for processors outside the half kept inside (%ld more)",
                  owned, nl, w ? ": " : "", who, nBits - owned, cl, cl - saidClamped);
            saidClamped = cl;
        }
    }
}

// Called once the process has its mask. false = the hook couldn't be set, nothing is changed.
bool CorePinStart(DWORD_PTR mask, PFN_Log log, PFN_Hook hook)
{
    s_log = log; s_mask = mask;
    void* target = (void*)GetProcAddress(GetModuleHandleA("KERNELBASE.dll"), "SetThreadGroupAffinity");
    if (!target || !hook(target, (void*)h_SetGroup, (void**)&o_SetGroup)) { log("CORES: CacheCores = pin - SetThreadGroupAffinity couldn't be hooked; working as CacheCores = 1"); return false; }
    InterlockedExchange(&s_on, 1);
    HANDLE t = CreateThread(NULL, 0, Balancer, NULL, 0, NULL);
    if (t) CloseHandle(t);
    return true;
}
