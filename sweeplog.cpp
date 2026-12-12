// GLIDEPATH 0.7.4: area checks (Unreal's UKismetSystemLibrary::SphereTraceMulti)
//
// Cronos, 2026-12-09: the charged shot of the long gun asks, at its impact point, for everything within 6 m - a
// sphere sweep that starts and ends at the same point, against the exact triangles of the level. 21-35 ms of the
// game thread on every shot: ~100-150 meshes, one merged wall mesh alone ~14 ms.
//
// [Diagnostics] SweepLog = 1: every call that takes SweepLogMs or more (default 2) gets a SWEEP line (how long,
// where, radius, channel, exact or simple, hits).
//
// [Fix] AreaSweepFast = 1: an area check (zero length, radius AreaSweepMinRadius cm or more, default 300) asked for
// against exact triangles is answered in two steps: the simple collision shapes first (well under 1 ms), then the
// exact triangles only for the actors the simple shapes didn't find (meshes that have no simple shapes). The game
// gets a hit on every object the exact check finds. Safety check: the first AreaSweepCheck calls (default 2) run
// both ways and the game gets the exact answer; if the exact one found an object the fast one missed, or a
// different answer to "was there a blocking hit", the fix turns itself off for the session. AreaSweepCheck = 0 (a game
// where the check has been passed already, like Cronos' pack): fast from the first call - the hit layout is then
// read from the simple answer, and hits are handed over touching first, blocking after, as the engine does.
//
// [Diagnostics] SweepBench = 1 (test automation): once the world around SweepBenchPoints is loaded, Glidepath runs
// the area check there itself, exact and fast, SweepBenchRounds times each, logs SWEEP BENCH lines and finally
// "SWEEP BENCH done" - no shooting needed. Runs on the game thread, inside a game call of the function.
//
// The function is found by the name it registers for its stat (L"SphereTraceMulti", only referenced inside it);
// [Diagnostics] SweepLogFunction = module+0xRVA overrides that. Actor and component names come from [Preload]'s
// object table (preload.cpp), which the fast path needs too (hit component -> its actor).
#include <windows.h>
#include "readable.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);

// bool SphereTraceMulti(const UObject* WorldContextObject, const FVector Start, const FVector End, float Radius,
//     ETraceTypeQuery TraceChannel, bool bTraceComplex, const TArray<AActor*>& ActorsToIgnore,
//     EDrawDebugTrace::Type DrawDebugType, TArray<FHitResult>& OutHits, bool bIgnoreSelf,
//     FLinearColor TraceColor, FLinearColor TraceHitColor, float DrawTime)
// FVector (3 doubles in UE5) and FLinearColor are larger than 8 bytes, so x64 passes them by address.
typedef bool (*PFN_STM)(const void*, const double*, const double*, float, UINT8, bool, const void*, UINT8, void*, bool,
                        const void*, const void*, float);
struct TArrayLite { void* data; int num, max; };   // TArray with the default allocator

void* PreloadWeakObject(UINT64 weak);                          // preload.cpp
bool PreloadDescribeObject(void* obj, char* out, int cap);

static PFN_STM s_orig;
static PFN_Log s_log;
static double s_minMs = 2.0, s_freq = 1;
static volatile LONG s_calls, s_slow, s_logged;
static volatile LONG64 s_ticks;
static double Ms(const LARGE_INTEGER& a, const LARGE_INTEGER& b) { return (b.QuadPart - a.QuadPart) * 1000.0 / s_freq; }
static double Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart * 1000.0 / s_freq; }

// ---- FHitResult, read without trusting one engine version's layout ----
// In a zero-length sweep Location, TraceStart and TraceEnd all equal the point we passed, so the point's 24 bytes
// repeat at the same offsets in every hit - that gives the stride and TraceEnd (the last repeat). After TraceEnd:
// PenetrationDepth, MyItem, Item, ElementIndex, the flag bits (bBlockingHit = bit 0, 13 bytes after TraceEnd's
// end), the physical material (8, skipped), then up to the two FNames at the end the object references. Every
// 8-byte slot there holding a valid-looking weak object pointer in every hit counts; the first is the component.
// UE 5.1+: stride 0xE8. Cronos (2026-12-09): stride 0x100, the component at 0xB8, 0xD8 and 0xE0.
static size_t s_hitSize, s_flagOff;
static size_t s_slot[16];
static int s_slots;

static bool Plausible(const BYTE* p)
{
    INT32 idx = *(const INT32*)p, serial = *(const INT32*)(p + 4);
    return (idx == 0 && serial == 0) || (idx > 0 && idx < (1 << 26) && serial > 0);
}
static bool DetectLayout(const TArrayLite& a, const double* pt)
{
    if (a.num < 2 || !a.data) return false;
    const BYTE* h = (const BYTE*)a.data;
    size_t first = 0, last = 0; int reps = 0;
    for (size_t o = 0; o + 24 <= 0x100; o += 8)
        if (memcmp(h + o, pt, 24) == 0) { if (!reps) first = o; last = o; ++reps; }
    if (reps < 2) return false;
    for (size_t st = 0x80; st <= 0x200; st += 8)
    {
        bool ok = true;
        for (int i = 0; i < a.num && ok; ++i)
        {
            const BYTE* x = h + (size_t)i * st;
            ok = memcmp(x + first, pt, 24) == 0 && memcmp(x + last, pt, 24) == 0;
        }
        if (!ok) continue;
        int n = 0;
        for (size_t o = last + 24 + 16 + 8; o + 8 <= st - 16 && n < 16; o += 8)
        {
            bool all = true, any = false;
            for (int i = 0; i < a.num && all; ++i)
            {
                const BYTE* x = h + (size_t)i * st + o;
                all = Plausible(x); any |= *(const INT32*)x != 0;
            }
            if (all && any) s_slot[n++] = o;
        }
        if (!n) continue;
        s_hitSize = st; s_slots = n; s_flagOff = last + 24 + 13;
        return true;
    }
    return false;
}
static bool SameLayout(const TArrayLite& a)
{
    for (int i = 0; i < a.num; ++i)
    {
        const BYTE* x = (const BYTE*)a.data + (size_t)i * s_hitSize;
        for (int k = 0; k < s_slots; ++k) if (!Plausible(x + s_slot[k])) return false;
    }
    return true;
}
static int Blocking(const TArrayLite& a)
{
    int n = 0;
    for (int i = 0; i < a.num; ++i) n += ((const BYTE*)a.data)[(size_t)i * s_hitSize + s_flagOff] & 1;
    return n;
}
// 'B' every blocking hit after every touching one (or only one kind), 'M' mixed
static char Order(const TArrayLite& a)
{
    bool seenBlock = false;
    for (int i = 0; i < a.num; ++i)
    {
        bool b = ((const BYTE*)a.data)[(size_t)i * s_hitSize + s_flagOff] & 1;
        if (b) seenBlock = true; else if (seenBlock) return 'M';
    }
    return 'B';
}
// stable: touching hits first, blocking ones after (how the engine hands them over when it sorts them that way)
static BYTE s_tmpHits[4096 * 0x100];
static void TouchesFirst(TArrayLite& a)
{
    size_t sz = s_hitSize;
    if ((size_t)a.num * sz > sizeof(s_tmpHits)) return;
    int k = 0;
    for (int pass = 0; pass < 2; ++pass)
        for (int i = 0; i < a.num; ++i)
        {
            const BYTE* h = (const BYTE*)a.data + i * sz;
            if ((h[s_flagOff] & 1) == pass) memcpy(s_tmpHits + (k++) * sz, h, sz);
        }
    memcpy(a.data, s_tmpHits, a.num * sz);
}
static char s_exactOrder;   // learned from the check runs
// the objects (all slots, non-null, unique) of a hit list
static int Keys(const TArrayLite& a, UINT64* out, int cap)
{
    int n = 0;
    for (int i = 0; i < a.num; ++i)
        for (int s = 0; s < s_slots; ++s)
        {
            UINT64 k = *(const UINT64*)((const BYTE*)a.data + (size_t)i * s_hitSize + s_slot[s]);
            if (!(UINT32)k) continue;
            bool seen = false;
            for (int j = 0; j < n && !seen; ++j) seen = out[j] == k;
            if (!seen && n < cap) out[n++] = k;
        }
    return n;
}
static int Missing(const UINT64* need, int nn, const UINT64* have, int nh, UINT64* list = NULL, int cap = 0)
{
    int m = 0;
    for (int i = 0; i < nn; ++i)
    {
        bool f = false;
        for (int j = 0; j < nh && !f; ++j) f = have[j] == need[i];
        if (!f) { if (m < cap) list[m] = need[i]; ++m; }
    }
    return m;
}
// the actors (outers of the hit components) of a hit list, unique; -1 when one can't be looked up
static int HitActors(const TArrayLite& a, void** out, int cap)
{
    int n = 0;
    for (int i = 0; i < a.num; ++i)
    {
        UINT64 k = *(const UINT64*)((const BYTE*)a.data + (size_t)i * s_hitSize + s_slot[0]);
        if (!(UINT32)k) continue;
        void* comp = PreloadWeakObject(k);
        void* act = comp ? *(void**)((BYTE*)comp + 0x20) : NULL;
        if (!act) return -1;
        bool seen = false;
        for (int j = 0; j < n && !seen; ++j) seen = out[j] == act;
        if (!seen) { if (n == cap) return -1; out[n++] = act; }
    }
    return n;
}

// ---- the fast area check ----
static TArrayLite s_part, s_pool;     // game-allocated buffers we keep (never freed): the second step's hits, spare room
static void* s_ignore[4096];
struct FastInfo { double simpleMs, restMs; int simpleHits, restHits, actors; const char* fail; };

// simple shapes into 'out', then exact triangles for every actor they didn't find into s_part, appended to 'out'.
// false (with info.fail) when it couldn't: the caller then runs the exact check as asked.
static bool Fast(const void* ctx, const double* start, const double* end, float radius, UINT8 channel, const void* ignore,
                 UINT8 debug, TArrayLite* out, bool ignoreSelf, const void* c1, const void* c2, float drawTime, bool& hit, FastInfo& info)
{
    memset(&info, 0, sizeof(info));
    LARGE_INTEGER t0, t1, t2;
    QueryPerformanceCounter(&t0);
    bool h1 = s_orig(ctx, start, end, radius, channel, false, ignore, debug, out, ignoreSelf, c1, c2, drawTime);
    QueryPerformanceCounter(&t1);
    info.simpleMs = Ms(t0, t1); info.simpleHits = out->num;
    // no check runs (AreaSweepCheck = 0): the layout is read from the simple answer itself (same zero-length repeats)
    if (!s_hitSize && !DetectLayout(*out, start)) { info.fail = "hit layout not known yet (too few hits to read it from)"; return false; }
    if (!SameLayout(*out)) { info.fail = "simple hits don't read right"; return false; }
    const TArrayLite* ig = (const TArrayLite*)ignore;
    int base = ig ? ig->num : 0;
    if (base > 2048) { info.fail = "the game's ignore list is too long"; return false; }
    for (int i = 0; i < base; ++i) s_ignore[i] = ((void**)ig->data)[i];
    int na = HitActors(*out, s_ignore + base, 4096 - base);
    if (na < 0) { info.fail = "a hit's actor couldn't be looked up"; return false; }
    info.actors = na;
    TArrayLite arr = { s_ignore, base + na, base + na };
    bool h2 = s_orig(ctx, start, end, radius, channel, true, &arr, 0, &s_part, ignoreSelf, c1, c2, drawTime);
    QueryPerformanceCounter(&t2);
    info.restMs = Ms(t1, t2); info.restHits = s_part.num;
    if (!SameLayout(s_part)) { info.fail = "exact hits don't read right"; return false; }
    int n1 = out->num, n2 = s_part.num, need = n1 + n2;
    size_t sz = s_hitSize;
    if (n2 > 0)
    {
        if (out->max < need && s_pool.max < need)
        {
            // more room: a wide simple check into the spare buffer, so the game's allocator sizes it
            s_orig(ctx, start, end, radius * 4, channel, false, ignore, 0, &s_pool, ignoreSelf, c1, c2, drawTime);
            if (s_pool.max < need) { info.fail = "no room to join the two lists"; return false; }
        }
        if (out->max >= need)
            memcpy((BYTE*)out->data + n1 * sz, s_part.data, n2 * sz), out->num = need;
        else
        {
            memcpy(s_pool.data, out->data, n1 * sz);
            memcpy((BYTE*)s_pool.data + n1 * sz, s_part.data, n2 * sz);
            TArrayLite was = *out;
            *out = { s_pool.data, need, s_pool.max };
            s_pool = { was.data, 0, was.max };   // the game's old buffer becomes the spare
        }
    }
    // the engine's order (seen in every Cronos check: touching hits first, blocking after); a check that saw
    // another order turns this off
    if (s_exactOrder != 'M') TouchesFirst(*out);
    hit = h1 || h2;
    return true;
}

// ---- [Fix] AreaSweepFast ----
static bool s_fix;
static double s_fixMinRadius = 300;
static volatile LONG s_checksLeft = 2, s_fixOff, s_fixed;
static TArrayLite s_scratch;
static UINT64 s_ek[4096], s_fk[4096], s_miss[16];

static void Describe(UINT64 key, char* d, int cap)
{
    void* o = PreloadWeakObject(key);
    if (!o || !PreloadDescribeObject(o, d, cap)) sprintf_s(d, cap, "object #%u", (UINT32)key);
}
// exact (for the caller, into 'out') and fast (into s_scratch), compared. Returns the exact call's result.
struct Compare { double exactMs; int exactHits, exactObjs, fastObjs, missing, blocking, exactBlocking, fastBlocking; char exactOrder, fastOrder; FastInfo fast; bool fastOk; };
static bool ExactAndFast(const void* ctx, const double* start, const double* end, float radius, UINT8 channel, const void* ignore,
                         UINT8 debug, void* out, bool ignoreSelf, const void* c1, const void* c2, float drawTime, Compare& c)
{
    memset(&c, 0, sizeof(c));
    LARGE_INTEGER a, z;
    QueryPerformanceCounter(&a);
    bool hit = s_orig(ctx, start, end, radius, channel, true, ignore, debug, out, ignoreSelf, c1, c2, drawTime);
    QueryPerformanceCounter(&z);
    const TArrayLite& ex = *(const TArrayLite*)out;
    c.exactMs = Ms(a, z); c.exactHits = ex.num;
    if (!s_hitSize && !DetectLayout(ex, start)) { c.missing = -1; return hit; }
    c.exactOrder = Order(ex);
    if (!s_exactOrder) s_exactOrder = c.exactOrder; else if (s_exactOrder != c.exactOrder) s_exactOrder = 'M';
    bool fh = false;
    c.fastOk = Fast(ctx, start, end, radius, channel, ignore, 0, &s_scratch, ignoreSelf, c1, c2, drawTime, fh, c.fast);
    c.exactObjs = Keys(ex, s_ek, 4096);
    c.fastObjs = c.fastOk ? Keys(s_scratch, s_fk, 4096) : 0;
    c.missing = c.fastOk ? Missing(s_ek, c.exactObjs, s_fk, c.fastObjs, s_miss, 16) : -1;
    c.exactBlocking = Blocking(ex); c.fastBlocking = c.fastOk ? Blocking(s_scratch) : 0;
    c.fastOrder = c.fastOk ? Order(s_scratch) : '?';
    c.blocking = (hit != fh) ? 1 : 0;   // the call's answer ("was there a blocking hit") must be the same
    return hit;
}
static void LogCompare(const char* what, float radius, const Compare& c)
{
    if (c.missing < 0 && !c.fastOk && c.fast.fail)
    {
        s_log("%s: %.0f cm | exact %.1f ms, %d hits | fast check failed: %s", what, radius, c.exactMs, c.exactHits, c.fast.fail);
        return;
    }
    if (c.missing < 0) { s_log("%s: %.0f cm | exact %.1f ms, %d hits | hit layout not readable", what, radius, c.exactMs, c.exactHits); return; }
    s_log("%s: %.0f cm | exact %.1f ms, %d hits on %d objects | fast %.1f ms (simple %.1f ms, %d hits; exact for the rest %.1f ms, %d hits; "
          "%d actors) on %d objects | exact objects the fast check missed: %d | blocking hits exact %d, fast %d | order exact %s, fast %s%s",
          what, radius, c.exactMs, c.exactHits, c.exactObjs, c.fast.simpleMs + c.fast.restMs, c.fast.simpleMs, c.fast.simpleHits,
          c.fast.restMs, c.fast.restHits, c.fast.actors, c.fastObjs, c.missing, c.exactBlocking, c.fastBlocking,
          c.exactOrder == 'B' ? "touches first" : "mixed", c.fastOrder == 'B' ? "touches first" : "mixed",
          c.blocking ? " | DIFFERENT return value" : "");
    for (int i = 0; i < c.missing && i < 16; ++i)
    {
        char d[300]; Describe(s_miss[i], d, sizeof(d));
        s_log("%s:   missed %s", what, d);
    }
}

// ---- [Diagnostics] SweepBench ----
static bool s_bench;
static double s_pts[8][3];
static int s_npts, s_benchRounds = 3, s_benchState, s_benchReady, s_benchI;
static float s_benchRadius = 600;
static UINT8 s_benchChannel = 4;
static double s_benchNext, s_benchSettle = 10000;
static TArrayLite s_benchOut;
static double s_bEx[64], s_bFast[64];
static int s_bN, s_bMissing, s_bFailed, s_bBlocking;

static int __declspec(thread) t_gt;   // 0 not asked yet, 1 the game thread, 2 another
static bool IsGameThread()
{
    if (!t_gt)
    {
        t_gt = 2;
        typedef HRESULT (WINAPI* PFN_GTD)(HANDLE, PWSTR*);
        static PFN_GTD gtd = (PFN_GTD)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");
        PWSTR d = NULL;
        if (gtd && SUCCEEDED(gtd(GetCurrentThread(), &d)) && d) { if (!wcscmp(d, L"GameThread")) t_gt = 1; LocalFree(d); }
    }
    return t_gt == 1;
}
static double Median(double* v, int n)
{
    for (int i = 1; i < n; ++i) for (int j = i; j > 0 && v[j] < v[j - 1]; --j) { double t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
    return n ? v[n / 2] : 0;
}
static void BenchStep(const void* ctx)
{
    double now = Now();
    if (now < s_benchNext) return;
    static float col[4] = { 1, 0, 0, 1 };
    TArrayLite none = { NULL, 0, 0 };
    const double* p = s_pts[0];
    if (s_benchState == 0)   // waiting for the world around the first point
    {
        s_benchNext = now + 2000;
        s_orig(ctx, p, p, s_benchRadius, s_benchChannel, false, &none, 0, &s_benchOut, false, col, col, 0);
        if (s_benchOut.num >= 10) { if (++s_benchReady >= 3) { s_benchState = 1; s_benchNext = now + s_benchSettle;
            s_log("SWEEP BENCH: world ready (%d hits at point 1) - starting in %.0f s", s_benchOut.num, s_benchSettle / 1000); } }
        else s_benchReady = 0;
        return;
    }
    int point = s_benchI % s_npts, round = s_benchI / s_npts;
    p = s_pts[point];
    Compare c;
    ExactAndFast(ctx, p, p, s_benchRadius, s_benchChannel, &none, 0, &s_benchOut, false, col, col, 0, c);
    char what[64]; sprintf_s(what, "SWEEP BENCH point %d round %d", point + 1, round + 1);
    LogCompare(what, s_benchRadius, c);
    if (s_bN < 64) { s_bEx[s_bN] = c.exactMs; s_bFast[s_bN] = c.fastOk ? c.fast.simpleMs + c.fast.restMs : -1; ++s_bN; }
    if (!c.fastOk) ++s_bFailed; else if (c.missing > 0) s_bMissing += c.missing;
    s_bBlocking += c.blocking;
    s_benchNext = now + 500;
    if (++s_benchI >= s_npts * s_benchRounds)
    {
        s_benchState = 2;
        double ex[64], fa[64]; int nf = 0;
        for (int i = 0; i < s_bN; ++i) { ex[i] = s_bEx[i]; if (s_bFast[i] >= 0) fa[nf++] = s_bFast[i]; }
        double me = Median(ex, s_bN), mf = Median(fa, nf);
        s_log("SWEEP BENCH done: %d checks | exact median %.1f ms | fast median %.1f ms | fast failed %d | missed objects %d | blocking hits %d",
              s_bN, me, mf, s_bFailed, s_bMissing, s_bBlocking);
    }
}

static bool Det(const void* ctx, const double* start, const double* end, float radius, UINT8 channel, bool complex,
                const void* ignore, UINT8 debug, void* outHits, bool ignoreSelf, const void* c1, const void* c2, float drawTime)
{
    if (s_bench && s_benchState < 2 && IsGameThread()) BenchStep(ctx);
    LARGE_INTEGER a, z;
    bool area = s_fix && !s_fixOff && complex && radius >= s_fixMinRadius && outHits &&
                start[0] == end[0] && start[1] == end[1] && start[2] == end[2];
    if (area && s_checksLeft > 0 && InterlockedDecrement(&s_checksLeft) >= 0)
    {
        Compare c;
        bool hit = ExactAndFast(ctx, start, end, radius, channel, ignore, debug, outHits, ignoreSelf, c1, c2, drawTime, c);
        if (!s_hitSize && c.exactHits < 2) { InterlockedIncrement(&s_checksLeft); return hit; }   // nothing to learn from: next one
        LogCompare("SWEEP FIX check", radius, c);
        if (!c.fastOk || c.missing != 0 || c.blocking)
        {
            InterlockedExchange(&s_fixOff, 1);
            s_log("SWEEP FIX: AreaSweepFast off for this session (%s)", !c.fastOk ? (c.fast.fail ? c.fast.fail : "hit layout not readable")
                  : c.missing ? "the fast check missed objects" : "its answer to \"any blocking hit?\" differed");
        }
        else if (s_checksLeft <= 0) s_log("SWEEP FIX: checks passed - the fast check from now on");
        InterlockedIncrement(&s_calls);
        return hit;
    }
    if (area && s_checksLeft <= 0)
    {
        FastInfo fi; bool hit = false;
        if (Fast(ctx, start, end, radius, channel, ignore, debug, (TArrayLite*)outHits, ignoreSelf, c1, c2, drawTime, hit, fi))
        {
            LONG n = InterlockedIncrement(&s_fixed);
            if (n <= 20 || n % 50 == 0)
                s_log("SWEEP FIX: area check #%ld, %.0f cm: %.1f ms (simple %.1f ms, %d hits; exact for the rest %.1f ms, %d hits) - %d hits in all",
                      n, radius, fi.simpleMs + fi.restMs, fi.simpleMs, fi.simpleHits, fi.restMs, fi.restHits, ((TArrayLite*)outHits)->num);
            InterlockedIncrement(&s_calls);
            return hit;
        }
        static volatile LONG failLogs;
        if (InterlockedIncrement(&failLogs) <= 10) s_log("SWEEP FIX: the fast check couldn't answer (%s) - exact this time", fi.fail ? fi.fail : "?");
    }
    QueryPerformanceCounter(&a);
    bool hit = s_orig(ctx, start, end, radius, channel, complex, ignore, debug, outHits, ignoreSelf, c1, c2, drawTime);
    QueryPerformanceCounter(&z);
    InterlockedIncrement(&s_calls);
    InterlockedAdd64(&s_ticks, z.QuadPart - a.QuadPart);
    double ms = Ms(a, z);
    if (s_minMs > 0 && ms >= s_minMs)
    {
        InterlockedIncrement(&s_slow);
        if (InterlockedIncrement(&s_logged) <= 300)
        {
            double dx = end[0] - start[0], dy = end[1] - start[1], dz = end[2] - start[2];
            int nIgnore = ignore ? ((const TArrayLite*)ignore)->num : 0, nHits = outHits ? ((const TArrayLite*)outHits)->num : 0;
            s_log("SWEEP: SphereTraceMulti %.1f ms on thread %lu | %.1f m long (%.0f, %.0f, %.0f -> %.0f, %.0f, %.0f) | radius %.1f cm | "
                  "channel %u | %s | ignoring %d actor%s%s | %d hit%s",
                  ms, GetCurrentThreadId(), sqrt(dx * dx + dy * dy + dz * dz) / 100.0, start[0], start[1], start[2], end[0], end[1], end[2],
                  radius, channel, complex ? "exact triangles (complex)" : "simple shapes", nIgnore, nIgnore == 1 ? "" : "s",
                  ignoreSelf ? " and itself" : "", nHits, nHits == 1 ? "" : "s");
        }
    }
    return hit;
}

static DWORD WINAPI Reporter(LPVOID)
{
    LONG lastCalls = 0;
    for (;;)
    {
        Sleep(30000);
        LONG c = s_calls;
        if (c == lastCalls) continue;
        lastCalls = c;
        s_log("SWEEP: SphereTraceMulti so far %ld calls, %.0f ms in all, %ld took %.0f ms or more", c, s_ticks * 1000.0 / s_freq, s_slow, s_minMs);
    }
}

// The function that loads L"SphereTraceMulti" (lea reg, [rip+disp]) - its start from the unwind table.
static BYTE* FindByStatName(HMODULE m)
{
    BYTE* base = (BYTE*)m;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER sec[256];   // 0.7.7: the readable runs of each section (readable.h)
    const int nsec = GpReadableSections(base, IMAGE_FIRST_SECTION(nt), nt->FileHeader.NumberOfSections, sec, 256);
    static const wchar_t name[] = L"SphereTraceMulti";
    const size_t nb = sizeof(name);   // with the terminator
    BYTE* str = NULL;
    for (int i = 0; i < nsec && !str; ++i)
    {
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        BYTE* p = base + sec[i].VirtualAddress; size_t n = sec[i].Misc.VirtualSize;
        for (size_t k = 0; k + nb <= n; k += 2)
            if (p[k] == 'S' && memcmp(p + k, name, nb) == 0 && (k < 2 || p[k - 2] == 0)) { str = p + k; break; }
    }
    if (!str) return NULL;
    BYTE* found = NULL; int refs = 0;
    for (int i = 0; i < nsec; ++i)
    {
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        BYTE* p = base + sec[i].VirtualAddress; size_t n = sec[i].Misc.VirtualSize;
        for (size_t k = 0; k + 7 <= n; ++k)
        {
            if ((p[k] != 0x48 && p[k] != 0x4C) || p[k + 1] != 0x8D || (p[k + 2] & 0xC7) != 0x05) continue;   // lea r64, [rip+disp32]
            BYTE* t = p + k + 7 + *(const INT32*)(p + k + 3);
            if (t != str) continue;
            DWORD64 ib = 0;
            PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)(p + k), &ib, NULL);
            if (!rf) continue;
            BYTE* fn = (BYTE*)ib + rf->BeginAddress;
            if (fn != found) { found = fn; ++refs; }
        }
    }
    return refs == 1 ? found : NULL;
}

void SweepLogInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    bool logOn = GetPrivateProfileIntA("Diagnostics", "SweepLog", 0, ini) != 0;
    s_fix = GetPrivateProfileIntA("Fix", "AreaSweepFast", 0, ini) != 0;
    s_bench = GetPrivateProfileIntA("Diagnostics", "SweepBench", 0, ini) != 0;
    if (!logOn && !s_fix && !s_bench) return;
    s_log = log;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = (double)f.QuadPart;
    s_minMs = logOn ? GetPrivateProfileIntA("Diagnostics", "SweepLogMs", 2, ini) : 0;
    s_fixMinRadius = GetPrivateProfileIntA("Fix", "AreaSweepMinRadius", 300, ini);
    s_checksLeft = GetPrivateProfileIntA("Fix", "AreaSweepCheck", 2, ini);
    if (s_bench)
    {
        char pts[512] = {};
        GetPrivateProfileStringA("Diagnostics", "SweepBenchPoints", "", pts, sizeof(pts), ini);
        char* ctx = NULL;
        for (char* t = strtok_s(pts, ";", &ctx); t && s_npts < 8; t = strtok_s(NULL, ";", &ctx))
            if (sscanf_s(t, " %lf , %lf , %lf", &s_pts[s_npts][0], &s_pts[s_npts][1], &s_pts[s_npts][2]) == 3) ++s_npts;
        s_benchRadius = (float)GetPrivateProfileIntA("Diagnostics", "SweepBenchRadius", 600, ini);
        s_benchChannel = (UINT8)GetPrivateProfileIntA("Diagnostics", "SweepBenchChannel", 4, ini);
        s_benchRounds = GetPrivateProfileIntA("Diagnostics", "SweepBenchRounds", 3, ini);
        s_benchSettle = GetPrivateProfileIntA("Diagnostics", "SweepBenchSettleSec", 10, ini) * 1000.0;
        if (s_benchRounds < 1) s_benchRounds = 1;
        if (s_npts * s_benchRounds > 64) s_benchRounds = 64 / s_npts;
        if (!s_npts) { log("SWEEP BENCH: no SweepBenchPoints - off"); s_bench = false; }
    }
    char over[128] = {};
    GetPrivateProfileStringA("Diagnostics", "SweepLogFunction", "", over, sizeof(over), ini);
    BYTE* target = NULL;
    if (over[0])
    {
        const char* plus = strstr(over, "+0x");
        char mod[64] = {};
        if (plus) strncpy_s(mod, sizeof(mod), over, plus - over);
        HMODULE m = plus ? GetModuleHandleA(mod) : NULL;
        if (m) target = (BYTE*)m + (DWORD)_strtoui64(plus + 3, NULL, 16);
    }
    else target = FindByStatName(GetModuleHandleA(NULL));
    if (!target) { log("SWEEP: SphereTraceMulti not found in the game - nothing done"); return; }
    if (!hook(target, (void*)Det, (void**)&s_orig)) { log("SWEEP: hooking SphereTraceMulti failed"); return; }
    unsigned long long rva = (unsigned long long)(target - (BYTE*)GetModuleHandleA(NULL));
    if (logOn) log("SWEEP: logging SphereTraceMulti calls of %.0f ms or more (game exe +0x%llX)", s_minMs, rva);
    if (s_fix) log("SWEEP FIX: AreaSweepFast on - area checks of %.0f cm or more: simple shapes, exact triangles only for the rest, after %ld check run(s) (game exe +0x%llX)",
                   s_fixMinRadius, s_checksLeft, rva);
    if (s_bench) log("SWEEP BENCH: %d point(s), %d round(s), radius %.0f cm, channel %u - waiting for the world", s_npts, s_benchRounds, s_benchRadius, s_benchChannel);
    if (logOn)
    {
        HANDLE t = CreateThread(NULL, 0, Reporter, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
}
