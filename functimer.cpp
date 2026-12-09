// GLIDEPATH 0.7.2: [Diagnostics] TimeFunctions = module+0xRVA, module+0xRVA, ... (up to 8)
//
// Exact time spent in chosen game functions, from hooks at their first instruction: every call is timed with the
// CPU's time-stamp counter (calls a timed function makes to itself, or nested calls on the same thread, are not
// counted twice). Every TimeFunctionsEverySec seconds (default 5) glidepath.log gets one FUNC line per function:
// calls, total ms per second, average and longest call, and the threads that spent the most time in it.
//
// The sampling recorder (sampler.cpp) shows shares of samples; this gives milliseconds, so it is the yardstick
// for "before / after" a fix. Measurement only: the detour calls the original with the same arguments.
//
// Limits (diagnostic use only): each function must start exactly at the RVA (checked against the module's unwind
// table, otherwise it is not hooked) and take at most 8 integer or pointer arguments, none of them floating
// point, and return nothing, an integer or a pointer. Functions read in a disassembler first.
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

typedef UINT64 (*Fn8)(UINT64, UINT64, UINT64, UINT64, UINT64, UINT64, UINT64, UINT64);
typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);

static const int MAXF = 8, MAXT = 12;
struct ThreadUse { volatile LONG tid; volatile LONG64 ticks; };
struct Slot
{
    char name[96];
    Fn8 orig;
    volatile LONG64 calls, ticks, maxTicks;
    ThreadUse threads[MAXT];
    LONG64 lastCalls, lastTicks;
};
static Slot s_slot[MAXF];
static int s_n;
static PFN_Log s_log;
static int s_everySec = 5;
static __declspec(thread) int t_depth[MAXF];

// integer work only: the timed function's return value may still be in RAX
static __declspec(noinline) void Note(int i, UINT64 dt)
{
    Slot& s = s_slot[i];
    InterlockedIncrement64(&s.calls);
    InterlockedAdd64(&s.ticks, (LONG64)dt);
    LONG64 m = s.maxTicks;
    while ((LONG64)dt > m) { LONG64 was = InterlockedCompareExchange64(&s.maxTicks, (LONG64)dt, m); if (was == m) break; m = was; }
    LONG tid = (LONG)GetCurrentThreadId();
    for (int k = 0; k < MAXT; ++k)
    {
        LONG t = s.threads[k].tid;
        if (t == 0) { t = InterlockedCompareExchange(&s.threads[k].tid, tid, 0); if (t == 0) t = tid; }
        if (t == tid) { InterlockedAdd64(&s.threads[k].ticks, (LONG64)dt); return; }
    }
}

template <int I>
static UINT64 Det(UINT64 a, UINT64 b, UINT64 c, UINT64 d, UINT64 e, UINT64 f, UINT64 g, UINT64 h)
{
    if (t_depth[I]++)
    {
        UINT64 r = s_slot[I].orig(a, b, c, d, e, f, g, h);
        --t_depth[I];
        return r;
    }
    UINT64 t0 = __rdtsc();
    UINT64 r = s_slot[I].orig(a, b, c, d, e, f, g, h);
    UINT64 dt = __rdtsc() - t0;
    --t_depth[I];
    Note(I, dt);
    return r;
}
static void* const s_det[MAXF] = { (void*)Det<0>, (void*)Det<1>, (void*)Det<2>, (void*)Det<3>,
                                   (void*)Det<4>, (void*)Det<5>, (void*)Det<6>, (void*)Det<7> };

static void ThreadName(DWORD tid, char* out, size_t n)
{
    _snprintf_s(out, n, _TRUNCATE, "thread %lu", tid);
    typedef HRESULT (WINAPI *PFN_GTD)(HANDLE, PWSTR*);
    static PFN_GTD gtd = (PFN_GTD)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");
    if (!gtd) return;
    HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    if (!h) return;
    PWSTR w = NULL;
    if (SUCCEEDED(gtd(h, &w)) && w && w[0]) WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n, NULL, NULL);
    if (w) LocalFree(w);
    CloseHandle(h);
}

static DWORD WINAPI Reporter(void*)
{
    LARGE_INTEGER qf, q0; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0);
    UINT64 c0 = __rdtsc();
    for (;;)
    {
        Sleep(s_everySec * 1000);
        LARGE_INTEGER q1; QueryPerformanceCounter(&q1); UINT64 c1 = __rdtsc();
        double tscPerMs = (double)(c1 - c0) / ((double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart);
        double secs = (double)(q1.QuadPart - q0.QuadPart) / (double)qf.QuadPart;
        if (tscPerMs <= 0) continue;
        for (int i = 0; i < s_n; ++i)
        {
            Slot& s = s_slot[i];
            LONG64 calls = s.calls, ticks = s.ticks, mx = InterlockedExchange64(&s.maxTicks, 0);
            LONG64 dc = calls - s.lastCalls, dt = ticks - s.lastTicks;
            s.lastCalls = calls; s.lastTicks = ticks;
            char who[400] = {}; size_t at = 0;
            // the three threads with the most time this period (their counters are cumulative: take and clear)
            LONG64 per[MAXT];
            for (int k = 0; k < MAXT; ++k) per[k] = InterlockedExchange64(&s.threads[k].ticks, 0);
            for (int r = 0; r < 3; ++r)
            {
                int best = -1;
                for (int k = 0; k < MAXT; ++k) if (s.threads[k].tid && per[k] > 0 && (best < 0 || per[k] > per[best])) best = k;
                if (best < 0) break;
                char nm[64]; ThreadName((DWORD)s.threads[best].tid, nm, sizeof(nm));
                at += _snprintf_s(who + at, sizeof(who) - at, _TRUNCATE, "%s%s %.0f%%", r ? ", " : "", nm, dt > 0 ? 100.0 * per[best] / dt : 0.0);
                per[best] = 0;
            }
            s_log("FUNC %s: %lld calls in %.1f s | %.1f ms per second | avg %.3f ms, longest %.2f ms | %s",
                  s.name, dc, secs, dt / tscPerMs / secs, dc ? dt / tscPerMs / dc : 0.0, mx / tscPerMs, who[0] ? who : "-");
        }
        q0 = q1; c0 = c1;
    }
}

void FuncTimerInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    s_log = log;
    char list[800] = {};
    GetPrivateProfileStringA("Diagnostics", "TimeFunctions", "", list, sizeof(list), ini);
    if (!list[0]) return;
    s_everySec = GetPrivateProfileIntA("Diagnostics", "TimeFunctionsEverySec", 5, ini);
    if (s_everySec < 1) s_everySec = 1;
    char* ctx = NULL;
    for (char* t = strtok_s(list, ", ", &ctx); t && s_n < MAXF; t = strtok_s(NULL, ", ", &ctx))
    {
        const char* plus = strstr(t, "+0x");
        if (!plus) { log("FUNC: '%s' is not module+0xRVA - skipped", t); continue; }
        char mod[64] = {}; strncpy_s(mod, sizeof(mod), t, plus - t);
        HMODULE m = GetModuleHandleA(mod);
        if (!m) { log("FUNC: %s is not loaded - %s skipped", mod, t); continue; }
        DWORD rva = (DWORD)_strtoui64(plus + 3, NULL, 16);
        BYTE* target = (BYTE*)m + rva;
        DWORD64 base = 0;
        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)target, &base, NULL);
        if (!rf || (BYTE*)base + rf->BeginAddress != target)
        {
            log("FUNC: %s is not the start of a function in the unwind table - not hooked", t);
            continue;
        }
        Slot& s = s_slot[s_n];
        strncpy_s(s.name, sizeof(s.name), t, _TRUNCATE);
        if (!hook(target, s_det[s_n], (void**)&s.orig)) { log("FUNC: hooking %s failed", t); continue; }
        ++s_n;
    }
    if (!s_n) return;
    log("FUNC: timing %d function(s), a FUNC line each every %d s", s_n, s_everySec);
    HANDLE th = CreateThread(NULL, 0, Reporter, NULL, 0, NULL);
    if (th) CloseHandle(th);
}
