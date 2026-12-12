// GLIDEPATH 0.7.2: The Witcher 3 (REDengine 3, DX12 build 5.0.1145604) - parallel ray-tracing proximity culling.
//
// [Witcher3] ParallelProximity = 1 (ProximityThreads = 6): with path tracing, the engine's ray-tracing scene object
// runs a "state step 2" (witcher3.exe+0x1CFE590) once a frame on ONE worker thread: it walks every registered render
// proxy (about 60,000 entries in a town), keeps the ones near the camera, and adds their render elements to the
// proximity lists. The ray-tracing data job waits for those lists (the in-order wait measured at ~2.7 ms a frame),
// and the render thread waits for the ray-tracing data job - so this one serial loop sits on the frame's critical path
// while 15 game worker threads are idle.
//
// What this does instead, every frame, inside the same call (so nothing else in the frame moves):
//   1. Worker slots: the engine picks each thread's per-worker instance vectors by TLS +0x1CC and hands out slot
//      numbers from a per-frame counter (frame +0x2B0F0). One slot per thread is reserved on that counter (fewer
//      threads if the engine's own static collection would not fit behind them; none = the game's own step).
//   2. Sort: the calling thread and ProximityThreads helpers each take an index range of the entry array and copy its
//      enabled mesh entries (CRenderProxy_Mesh / MorphedMesh / DestructionMesh) and its other entries into their own
//      compact arrays.
//   3. Run: after all have sorted, every thread takes chunks of 768 mesh entries off one shared counter and runs the
//      game's own step function on each chunk, with its own slot number and its own engine-built element collector
//      (TLS +0x1D8, which the add code already honours). Chunks, not ranges: the mesh entries are far from evenly
//      spread over the array (0.3k to 10k per range). The step's ring-queue registration and publishing
//      (0x387020 / 0x1CE0BF0) are skipped on these runs.
//   4. Merge: each private collector goes into the real one through the engine's own merge (0x1BFADD0), which is
//      hooked to clear its source afterwards (the engine's merge doesn't, so a reused slot would merge stale
//      elements twice).
//   5. Every other proxy kind (fur, apex, terrain, water...) then runs on the calling thread through the game's step
//      function with the real collector - this is the one normal run: it registers with the ring queue and, at its
//      end, publishes the proximity items exactly as before.
// Mesh proxies keep their per-frame updates race-free the engine's own way: each claims its update with an atomic
// exchange of the frame number (0x1D52400, 0x1CDB550). Every address and vtable is checked against this exe build
// before anything is hooked; a mismatch leaves the game untouched.
// Measured (4090, path tracing, Novigrad): step 5.6 -> 1.7 ms; 60.5 -> 69.8 fps standing, 52.3 -> 58.2 walking.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <intrin.h>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
typedef void (*PFN_Step)(BYTE* p1, BYTE* p2);
typedef UINT64* (*PFN_RingBegin)(UINT64* d);
typedef void (*PFN_RingPublish)(UINT64* d);
typedef int (*PFN_Grow)(BYTE* vec, int n, WORD pool);

static const DWORD RVA_STEP = 0x1CFE590, RVA_RINGBEGIN = 0x387020, RVA_RINGPUBLISH = 0x1CE0BF0, RVA_GROW = 0x32FF10;
static const DWORD RVA_VT_MESH[3] = { 0x3824888, 0x3825D98, 0x3825FB8 };   // CRenderProxy_Mesh, _MorphedMesh, _DestructionMesh
static const DWORD RVA_MESH_ADD = 0x1D36630;                                  // their vtable +0xC0
static const DWORD OFF_ENTRIES = 0x5000D8, OFF_COUNT = 0x5028F0;             // the step reads nothing else of its object
static const int   ENTRY = 0x40;
static const DWORD COLL_SIZE = 0x25C0;                                        // one engine worker collector (frame +0x54F0 + n * 0x25C0)

static PFN_Log s_log;
static BYTE* s_exe;
static DWORD s_gameTls;          // the exe's TLS index (its per-thread block holds the collector at +0x1D8)
static DWORD s_myTls;            // ours: set on threads running a slice (ring begin/publish are skipped there)
static PFN_Step s_step;
static PFN_RingBegin s_ringBegin;
static PFN_RingPublish s_ringPublish;
static PFN_Grow s_grow;
static UINT64 s_vt[3];
static int s_threads = 6;
static int s_mode;
// A worker slot's collector keeps its elements after the engine merges it (they are only zeroed when the slot is next
// registered). Slots this file reserves are never registered, so: once merged, a slot is cleared right away (0x1BFB190,
// the engine's own clear - counts only, buffers kept). No merge ever finds old elements in a reserved slot.
typedef void (*PFN_Merge)(BYTE* dst, BYTE* src);
typedef void (*PFN_Clear)(BYTE* coll);
static PFN_Merge s_merge;
static PFN_Clear s_clear;
static SRWLOCK s_mergeLock = SRWLOCK_INIT;   // the engine's merges and ours go one at a time into the shared collector
static void MergeDetour(BYTE* dst, BYTE* src)
{
    AcquireSRWLockExclusive(&s_mergeLock);
    s_merge(dst, src);
    s_clear(src);
    ReleaseSRWLockExclusive(&s_mergeLock);
}
static PFN_Clear s_ctor;
static bool s_built;   // 1 = parallel, 2 = measure the engine's worker-slot use only
// measure mode: worker registrations (0x386580) - highest slot counter seen, and registrations while step 2 runs
typedef void (*PFN_Reg)(BYTE*);
static PFN_Reg s_reg;
static volatile LONG s_inStep, s_regDuringStep, s_regTotal, s_regMax;
static BYTE* volatile s_lastFrame;
static void RegDetour(BYTE* ctx)
{
    s_reg(ctx);
    BYTE* fr = *(BYTE**)(ctx + 0x10);
    LONG c = *(volatile LONG*)(fr + 0x2B0F0);
    InterlockedIncrement(&s_regTotal);
    if (s_inStep) InterlockedIncrement(&s_regDuringStep);
    LONG m = s_regMax; while (c > m && InterlockedCompareExchange(&s_regMax, c, m) != m) m = s_regMax;
}


struct Slice
{
    BYTE* fake;                  // fake step object: fake + OFF_ENTRIES / + OFF_COUNT are inside 'blk'
    BYTE* blk;
    BYTE* mesh; DWORD meshCap;   // compact copies (index 0 unused, as in the game's array)
    BYTE* other; DWORD otherCap;
    BYTE* coll;                  // private collector
    DWORD from, to, nMesh, nOther;
    HANDLE go;
    volatile LONGLONG start;     // QPC while running a slice, else 0 (the watchdog reads it)
    volatile DWORD tid;
    volatile LONG reported;
    DWORD worker;                // engine worker index (TLS +0x1CC) for this frame's run
};
static Slice* s_sl;
static int s_nsl;
static volatile LONG s_left;
static BYTE* volatile s_p2;
static BYTE* volatile s_entries;
static BYTE* s_others; static DWORD s_othersCap;
static volatile LONG s_failed;

// stats
static LONGLONG s_qf, s_statT0, s_sumTicks, s_maxTicks; static long s_calls, s_sumEntries, s_sumMesh, s_sumOther, s_sumEl;

static BYTE** CollSlot()
{
    BYTE** arr = (BYTE**)__readgsqword(0x58);
    return (BYTE**)(arr[s_gameTls] + 0x1D8);
}

static bool Grow(BYTE*& buf, DWORD& cap, DWORD need)
{
    if (need <= cap) return true;
    DWORD n = cap ? cap : 4096;
    while (n < need) n *= 2;
    BYTE* b = (BYTE*)VirtualAlloc(NULL, (SIZE_T)n * ENTRY, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!b) return false;
    if (buf) VirtualFree(buf, 0, MEM_RELEASE);
    buf = b; cap = n;
    return true;
}

static volatile LONGLONG s_tDispatch;
static LONGLONG s_sWake[16], s_sClass[16], s_sStep[16], s_sMesh[16];
// Two phases. 1: each slice sorts its index range into mesh / other entries (index order). 2: once every slice has
// sorted (a spin barrier), all threads take chunks of CHUNK mesh entries off one counter until none are left, so a
// slice whose range holds more or costlier meshes no longer holds the frame (index ranges were 0.3k to 10k meshes).
static const DWORD CHUNK = 768;
static volatile LONG s_sortLeft, s_nextChunk;
static int s_curNsl;
static void RunSlice(Slice& s)
{
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    int si = (int)(&s - s_sl);
    if (si >= 0 && si < 16) s_sWake[si] += q.QuadPart - s_tDispatch;
    s.tid = GetCurrentThreadId(); s.reported = 0; s.start = q.QuadPart;
    struct End { Slice& s; ~End() { s.start = 0; } } end_ = { s };
    BYTE* e = s_entries;
    DWORD nm = 0, no = 0;
    if (Grow(s.mesh, s.meshCap, s.to - s.from + 2) && Grow(s.other, s.otherCap, s.to - s.from + 2))
    {
        for (DWORD i = s.from; i <= s.to; ++i)
        {
            BYTE* en = e + (SIZE_T)i * ENTRY;
            WORD fl = *(WORD*)(en + 0x3C);
            if (!(fl & 1) || !(fl & 0x1000)) continue;                 // the step skips these too
            UINT64* proxy = *(UINT64**)(en + 0x10);
            UINT64 vt = proxy ? *proxy : 0;
            if (vt == s_vt[0] || vt == s_vt[1] || vt == s_vt[2]) memcpy(s.mesh + (SIZE_T)(++nm) * ENTRY, en, ENTRY);
            else memcpy(s.other + (SIZE_T)(++no) * ENTRY, en, ENTRY);
        }
    }
    else InterlockedExchange(&s_failed, 1);                          // nothing of this range runs here (the frame still completes)
    s.nMesh = nm; s.nOther = no;
    LARGE_INTEGER qc; QueryPerformanceCounter(&qc);
    if (si >= 0 && si < 16) { s_sClass[si] += qc.QuadPart - q.QuadPart; s_sMesh[si] += nm; }
    InterlockedDecrement(&s_sortLeft);
    for (int spin = 0; s_sortLeft > 0; ++spin) { if (spin < 4000) _mm_pause(); else SwitchToThread(); }
    const int nsl = s_curNsl;
    DWORD base[16], total = 0;
    for (int i = 0; i < nsl; ++i) { base[i] = total; total += s_sl[i].nMesh; }
    if (!total) return;
    BYTE** slot = CollSlot();
    DWORD* widx = (DWORD*)((BYTE*)slot - 0x1D8 + 0x1CC);
    BYTE* was = *slot; DWORD wasIdx = *widx;
    *slot = s.coll; *widx = s.worker;
    TlsSetValue(s_myTls, (void*)1);
    for (;;)
    {
        DWORD g0 = (DWORD)(InterlockedIncrement(&s_nextChunk) - 1) * CHUNK;
        if (g0 >= total) break;
        DWORD g1 = g0 + CHUNK < total ? g0 + CHUNK : total;
        for (int i = 0; i < nsl; ++i)                                // the chunk may span the end of one slice's list
        {
            DWORD a = g0 > base[i] ? g0 : base[i], b = g1 < base[i] + s_sl[i].nMesh ? g1 : base[i] + s_sl[i].nMesh;
            if (a >= b) continue;
            // a view of the list whose entry 1 is local entry a - base[i] (entry 0 is not read, as in the game's array)
            *(BYTE**)(s.fake + OFF_ENTRIES) = s_sl[i].mesh + (SIZE_T)(a - base[i]) * ENTRY;
            *(DWORD*)(s.fake + OFF_COUNT) = b - a;
            s_step(s.fake, s_p2);
        }
    }
    TlsSetValue(s_myTls, NULL);
    *slot = was; *widx = wasIdx;
    LARGE_INTEGER qs; QueryPerformanceCounter(&qs);
    if (si >= 0 && si < 16) s_sStep[si] += qs.QuadPart - qc.QuadPart;
}

static DWORD WINAPI Helper(void* p)
{
    Slice& s = s_sl[(int)(INT_PTR)p];
    for (;;)
    {
        WaitForSingleObject(s.go, INFINITE);
        RunSlice(s);
        InterlockedDecrement(&s_left);
    }
}

// The collector's element lists: {pointer, u32 count} vectors, 6 per slot, 8 slots (variant x list x pass).
// Adds each slot's element count into out[v * 4 + l * 2 + p].
static long CountLists(const BYTE* c, long out[8])
{
    long n = 0;
    static const DWORD var[2] = { 0xE1C, 0xF58 };
    for (int v = 0; v < 2; ++v)
        for (int l = 0; l < 2; ++l)
            for (int pp = 0; pp < 2; ++pp)
                for (int k = 0; k < 6; ++k)
                {
                    DWORD cnt; memcpy(&cnt, c + var[v] + l * 0x9C + pp * 0x4C + k * 0xC + 8, 4);
                    if (out) out[v * 4 + l * 2 + pp] += cnt;
                    n += cnt;
                }
    return n;
}
static long s_listSum[8], s_listFrames;
static void ListReport(const char* what)
{
    if (!s_listFrames) return;
    s_log("W3PROX %s elements a frame by list (variant/list/pass): 000 %ld, 001 %ld, 010 %ld, 011 %ld, 100 %ld, 101 %ld, 110 %ld, 111 %ld", what,
          s_listSum[0] / s_listFrames, s_listSum[1] / s_listFrames, s_listSum[2] / s_listFrames, s_listSum[3] / s_listFrames,
          s_listSum[4] / s_listFrames, s_listSum[5] / s_listFrames, s_listSum[6] / s_listFrames, s_listSum[7] / s_listFrames);
    memset(s_listSum, 0, sizeof(s_listSum)); s_listFrames = 0;
}

static volatile LONGLONG s_waitStart;   // QPC while the coordinator waits for helpers
static long s_fallbacks, s_fewer;
static LONGLONG s_tSlices, s_tMerge, s_tOther;
static void StepDetour(BYTE* p1, BYTE* p2)
{
    DWORD n = *(DWORD*)(p1 + OFF_COUNT);
    if (s_mode == 2)
    {
        LONG c0 = *(volatile LONG*)(p2 + 0x2B0F0);
        BYTE** slot2 = CollSlot();
        BYTE* real2 = *slot2 ? *slot2 : *(BYTE**)(p2 + 0xB8);
        long before[8] = {}, after[8] = {};
        CountLists(real2, before);
        LARGE_INTEGER a; QueryPerformanceCounter(&a);
        InterlockedIncrement(&s_inStep); s_step(p1, p2); InterlockedDecrement(&s_inStep);
        CountLists(real2, after);
        for (int i = 0; i < 8; ++i) s_listSum[i] += after[i] - before[i];
        ++s_listFrames;
        LARGE_INTEGER b; QueryPerformanceCounter(&b);
        static LONGLONG t0, sum; static long calls, c0max, c1max;
        LONG c1 = *(volatile LONG*)(p2 + 0x2B0F0);
        sum += b.QuadPart - a.QuadPart; ++calls; if (c0 > c0max) c0max = c0; if (c1 > c1max) c1max = c1;
        if (!t0) t0 = b.QuadPart;
        if (b.QuadPart - t0 > s_qf * 10)
        {
            s_log("W3PROX measure: %ld frames | step %.2f ms | slot counter at step start max %ld, at end max %ld | registrations %ld (%ld during step 2), highest counter %ld",
                  calls, 1000.0 * sum / s_qf / calls, c0max, c1max, s_regTotal, s_regDuringStep, s_regMax);
            ListReport("game's own step 2:");
            t0 = b.QuadPart; sum = 0; calls = 0; c0max = c1max = 0; s_regTotal = s_regDuringStep = s_regMax = 0;
        }
        return;
    }
    if (s_failed || n < 4096 || TlsGetValue(s_myTls)) { s_step(p1, p2); return; }
    // Worker indices: the per-worker instance lists (17 per bucket) are picked by TLS +0x1CC. Reserve one index per
    // slice on the engine's own per-frame counter, so workers the engine registers meanwhile get later ones. Only
    // when the engine's static collection (up to 2 x its worker count, one per collect site) still fits behind ours.
    volatile LONG* ctr = (volatile LONG*)(p2 + 0x2B0F0);
    DWORD stat = *(DWORD*)(p1 + 0x50293C) >> 10;
    LONG statW = stat < 1 ? 1 : stat > 16 ? 16 : (LONG)stat;
    LONG c; int nsl;
    for (;;)
    {
        c = *ctr;
        nsl = c < 0 ? 0 : (int)(16 - c - 2 * statW);              // as many slices as there are free worker slots
        if (nsl > s_nsl) nsl = s_nsl;
        if (nsl < 2) { ++s_fallbacks; s_step(p1, p2); return; }
        if (InterlockedCompareExchange(ctr, c + nsl, c) == c) break;
    }
    if (nsl < s_nsl) ++s_fewer;
    for (int i = 0; i < nsl; ++i) s_sl[i].worker = (DWORD)(c + 1 + i);
    if (!s_built) { for (int i = 0; i < s_nsl; ++i) s_ctor(s_sl[i].coll); s_built = true; }   // the engine's collector constructor
    LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
    BYTE** slot = CollSlot();
    BYTE* real = *slot ? *slot : *(BYTE**)(p2 + 0xB8);
    s_entries = *(BYTE**)(p1 + OFF_ENTRIES);
    s_p2 = p2;
    DWORD per = n / nsl;
    for (int i = 0; i < nsl; ++i) { s_sl[i].from = 1 + i * per; s_sl[i].to = i == nsl - 1 ? n : (i + 1) * per; }
    s_left = nsl - 1;
    s_curNsl = nsl; s_sortLeft = nsl; s_nextChunk = 0;
    { LARGE_INTEGER qd; QueryPerformanceCounter(&qd); s_tDispatch = qd.QuadPart; }
    for (int i = 1; i < nsl; ++i) SetEvent(s_sl[i].go);
    RunSlice(s_sl[0]);
    { LARGE_INTEGER w; QueryPerformanceCounter(&w); s_waitStart = w.QuadPart; }
    for (int spin = 0; s_left > 0; ++spin) { if (spin < 4000) _mm_pause(); else SwitchToThread(); }
    s_waitStart = 0;
    LARGE_INTEGER tA; QueryPerformanceCounter(&tA);
    long el = 0; DWORD nm = 0, no = 0;
    for (int i = 0; i < nsl; ++i) { el += CountLists(s_sl[i].coll, s_listSum); MergeDetour(real, s_sl[i].coll); nm += s_sl[i].nMesh; no += s_sl[i].nOther; }
    long oth0[8] = {}, oth1[8] = {};
    CountLists(real, oth0);
    LARGE_INTEGER tB; QueryPerformanceCounter(&tB);
    // the one normal run: every other proxy kind, ring registration and, at its end, publishing
    if (!Grow(s_others, s_othersCap, no + 2)) { InterlockedExchange(&s_failed, 1); no = 0; }
    DWORD k = 0;
    for (int i = 0; i < nsl && no; ++i)
    {
        memcpy(s_others + (SIZE_T)(k + 1) * ENTRY, s_sl[i].other + ENTRY, (SIZE_T)s_sl[i].nOther * ENTRY);
        k += s_sl[i].nOther;
    }
    Slice& s0 = s_sl[0];
    *(BYTE**)(s0.fake + OFF_ENTRIES) = s_others;
    *(DWORD*)(s0.fake + OFF_COUNT) = k;
    s_step(s0.fake, p2);
    CountLists(real, oth1);
    for (int i = 0; i < 8; ++i) s_listSum[i] += oth1[i] - oth0[i];
    ++s_listFrames;
    LARGE_INTEGER t1; QueryPerformanceCounter(&t1);
    LONGLONG d = t1.QuadPart - t0.QuadPart;
    s_sumTicks += d; if (d > s_maxTicks) s_maxTicks = d;
    s_tSlices += tA.QuadPart - t0.QuadPart; s_tMerge += tB.QuadPart - tA.QuadPart; s_tOther += t1.QuadPart - tB.QuadPart;
    ++s_calls; s_sumEntries += n; s_sumMesh += nm; s_sumOther += no; s_sumEl += el;
    if (!s_statT0) s_statT0 = t1.QuadPart;
    if (t1.QuadPart - s_statT0 > s_qf * 10 && s_calls)
    {
        s_log("W3PROX: %ld frames | step %.2f ms avg, %.2f max | %ld entries, %ld mesh in %d slices, %ld other kinds, %ld elements merged a frame, %ld on fewer slices, %ld left to the game (no free worker slots)",
              s_calls, 1000.0 * s_sumTicks / s_qf / s_calls, 1000.0 * s_maxTicks / s_qf, s_sumEntries / s_calls,
              s_sumMesh / s_calls, s_nsl, s_sumOther / s_calls, s_sumEl / s_calls, s_fewer, s_fallbacks); s_fallbacks = s_fewer = 0;
        s_log("W3PROX: parts a frame - slices %.2f ms, merge %.2f ms, normal run of other kinds %.2f ms",
              1000.0 * s_tSlices / s_qf / s_calls, 1000.0 * s_tMerge / s_qf / s_calls, 1000.0 * s_tOther / s_qf / s_calls);
        s_tSlices = s_tMerge = s_tOther = 0;
        for (int i = 0; i < 16; ++i) s_sWake[i] = s_sClass[i] = s_sStep[i] = s_sMesh[i] = 0;
        memset(s_listSum, 0, sizeof(s_listSum)); s_listFrames = 0;
        s_statT0 = t1.QuadPart; s_calls = 0; s_sumTicks = s_maxTicks = 0; s_sumEntries = s_sumMesh = s_sumOther = s_sumEl = 0;
    }
}

static UINT64* RingBeginDetour(UINT64* d)
{
    if (TlsGetValue(s_myTls)) { memset(d, 0, 0x28); return d; }   // a slice run: no registration (destructor is null-safe)
    return s_ringBegin(d);
}
static void RingPublishDetour(UINT64* d)
{
    if (TlsGetValue(s_myTls)) return;                              // a slice run: nothing to publish
    s_ringPublish(d);
}

// Watchdog: a slice that runs over half a second, or a wait for helpers over half a second, is logged once (thread ids
// only - no stack walk from here: suspending a thread that holds the loader or heap lock would hang this thread too).
static DWORD WINAPI Watchdog(void*)
{
    LONG waitReported = 0;
    for (;;)
    {
        Sleep(100);
        LARGE_INTEGER q; QueryPerformanceCounter(&q);
        for (int i = 0; i < s_nsl; ++i)
        {
            Slice& s = s_sl[i];
            LONGLONG st = s.start;
            if (!st || s.reported) continue;
            double ms = 1000.0 * (q.QuadPart - st) / s_qf;
            if (ms < 500) continue;
            s.reported = 1;
            s_log("W3PROX: slice %d of %d stuck on thread %lu for %.0f ms (helpers left %ld)", i, s_nsl, s.tid, ms, s_left);
        }
        LONGLONG ws = s_waitStart;
        if (!ws) { waitReported = 0; continue; }
        if (waitReported || 1000.0 * (q.QuadPart - ws) / s_qf < 500) continue;
        waitReported = 1;
        char b[256]; int len = 0;
        for (int i = 1; i < s_nsl; ++i) len += _snprintf_s(b + len, sizeof(b) - len, _TRUNCATE, " %d:%s", i, s_sl[i].start ? "running" : "idle");
        s_log("W3PROX: coordinator thread %lu waiting over 500 ms for %ld helpers |%s", GetCurrentThreadId(), s_left, b);
    }
}

void W3ProxInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    s_log = log;
    s_mode = GetPrivateProfileIntA("Witcher3", "ParallelProximity", 0, ini);
    if (s_mode <= 0) return;
    if (s_mode != 1 && s_mode != 2) { log("W3PROX: ParallelProximity = %d is not a mode (1 = parallel, 2 = measure) - off", s_mode); s_mode = 0; return; }
    s_threads = GetPrivateProfileIntA("Witcher3", "ProximityThreads", 6, ini);
    if (s_threads < 1) s_threads = 1;
    if (s_threads > 15) s_threads = 15;
    s_exe = (BYTE*)GetModuleHandleA("witcher3.exe");
    if (!s_exe) return;
    static const BYTE sig[] = { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x70, 0x10, 0x48, 0x89, 0x78, 0x18, 0x4C, 0x89, 0x70, 0x20 };
    if (memcmp(s_exe + RVA_STEP, sig, sizeof(sig)) != 0) { log("W3PROX: witcher3.exe is not build 5.0.1145604 - ParallelProximity off"); return; }
    for (int i = 0; i < 3; ++i)
    {
        UINT64 vt = (UINT64)(s_exe + RVA_VT_MESH[i]);
        if (*(UINT64*)(vt + 0xC0) != (UINT64)(s_exe + RVA_MESH_ADD)) { log("W3PROX: mesh proxy vtable %d does not match - ParallelProximity off", i); return; }
        s_vt[i] = vt;
    }
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(s_exe + ((IMAGE_DOS_HEADER*)s_exe)->e_lfanew);
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (!dd.VirtualAddress) { log("W3PROX: no TLS directory - off"); return; }
    s_gameTls = *(DWORD*)((IMAGE_TLS_DIRECTORY64*)(s_exe + dd.VirtualAddress))->AddressOfIndex;
    s_myTls = TlsAlloc();
    if (s_myTls == TLS_OUT_OF_INDEXES) return;
    s_grow = (PFN_Grow)(s_exe + RVA_GROW);
    LARGE_INTEGER qf; QueryPerformanceFrequency(&qf); s_qf = qf.QuadPart;
    s_nsl = s_threads + 1;
    s_sl = (Slice*)calloc(s_nsl, sizeof(Slice));
    for (int i = 0; i < s_nsl; ++i)
    {
        Slice& s = s_sl[i];
        s.blk = (BYTE*)VirtualAlloc(NULL, 0x3000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        s.coll = (BYTE*)VirtualAlloc(NULL, COLL_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!s.blk || !s.coll) { log("W3PROX: out of memory - off"); return; }
        s.fake = s.blk - OFF_ENTRIES;                     // fake + OFF_ENTRIES = blk, fake + OFF_COUNT = blk + 0x2818
        s.go = CreateEventA(NULL, FALSE, FALSE, NULL);
    }
    if (!hook(s_exe + RVA_RINGBEGIN, (void*)RingBeginDetour, (void**)&s_ringBegin) ||
        !hook(s_exe + RVA_RINGPUBLISH, (void*)RingPublishDetour, (void**)&s_ringPublish))
    { log("W3PROX: ring hooks failed - off"); return; }
    typedef HRESULT (WINAPI *PFN_STD)(HANDLE, PCWSTR);
    PFN_STD std_ = (PFN_STD)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetThreadDescription");
    for (int i = 1; i < s_nsl; ++i)
    {
        HANDLE t = CreateThread(NULL, 0, Helper, (void*)(INT_PTR)i, 0, NULL);
        if (t) { SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL); if (std_) std_(t, L"GlidepathProximity"); CloseHandle(t); }
    }
    { HANDLE w = CreateThread(NULL, 0, Watchdog, NULL, 0, NULL); if (w) CloseHandle(w); }
    s_clear = (PFN_Clear)(s_exe + 0x1BFB190);
    s_ctor = (PFN_Clear)(s_exe + 0x1BFB730);
    if (s_mode == 1 && !hook(s_exe + 0x1BFADD0, (void*)MergeDetour, (void**)&s_merge)) { log("W3PROX: merge hook failed - off"); return; }
    if (s_mode == 2 && !hook(s_exe + 0x386580, (void*)RegDetour, (void**)&s_reg)) { log("W3PROX: registration hook failed - off"); return; }
    if (!hook(s_exe + RVA_STEP, (void*)StepDetour, (void**)&s_step)) { log("W3PROX: step hook failed - off"); return; }
    log("W3PROX: ray-tracing proximity culling runs on %d threads ([Witcher3] ParallelProximity, ProximityThreads = %d)", s_nsl, s_threads);
}
