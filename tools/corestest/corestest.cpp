// corestest - where does a game's work run on a processor with two kinds of cores, and how long do its frames take?
//
// A Ryzen X3D with two dies has one half with the big cache; [Advanced] CacheCores keeps a game there. Two things
// were found on 2026-12-14 (Black Myth: Wukong and CONTROL Resonant both ran on the other half after a restart):
//  - one SetThreadGroupAffinity call by any thread - Unreal Engine 5 places its threads with it - takes that thread out
//    of the process's processor mask, and Windows then lifts the mask for the whole process;
//  - while Windows is not in its game mode it keeps the big-cache half parked, and a process restricted to it has its
//    threads packed onto a core or two.
// This plays a small game: every frame the main thread hands a job to each of 10 workers, works itself and waits for
// them. It prints how long the frames took and which processors the work ran on.
//
//   corestest.exe <seconds> <engine: plain | group> [own: none | mask | ideal | one]
//     group = each thread asks for every processor with SetThreadGroupAffinity, as Unreal Engine 5 does
//     own   = what the program does by itself when no winmm.dll (Glidepath) is beside it:
//             mask = restrict the process to the big-cache half, ideal = that plus an ideal processor per thread,
//             one = that plus one processor per thread, pair = that plus one core (two processors) per thread
//   With winmm.dll + glidepath.ini beside it, Glidepath does what its [Advanced] CacheCores says.
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <vector>
#include <algorithm>
#include <atomic>

static const int WORKERS = 10, LIGHT = 40;   // and 40 threads that each do a little now and then, as a game has
static bool g_group; static int g_own;   // 0 none, 1 mask, 2 ideal, 3 one, 4 pair
static DWORD_PTR g_big;                   // the big-cache processors
static HANDLE g_go[WORKERS], g_done[WORKERS];
static std::atomic<long long> g_onBig{0}, g_onOther{0};
static std::atomic<unsigned> g_used{0};
static double g_perMs;                    // spins per millisecond, measured at the start
static LARGE_INTEGER F;
static double Now() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart * 1000.0 / F.QuadPart; }

static void Spin(double ms)
{   // a fixed amount of work (not of time): on a shared or slower core it takes longer
    volatile double s = 1; long long n = (long long)(ms * g_perMs);
    for (long long i = 0; i < n; ++i) s = s * 1.0000001 + 1e-9;
    DWORD p = GetCurrentProcessorNumber();
    if (g_big >> p & 1) g_onBig++; else g_onOther++;
    g_used |= 1u << p;
}
static void Place(int index)
{
    if (g_group) { GROUP_AFFINITY a = {}; a.Mask = ~(KAFFINITY)0 >> (64 - 32); SetThreadGroupAffinity(GetCurrentThread(), &a, NULL); }
    if (g_own >= 2)
    {   // one physical core after the other on the big-cache half
        int k = 0, bit = -1;
        for (int pass = 0; pass < 2 && bit < 0; ++pass)
            for (int b = pass; b < 64 && bit < 0; b += 2) if (g_big >> b & 1) { if (k++ == index) bit = b; }
        if (bit < 0) bit = 0;
        if (g_own == 2) SetThreadIdealProcessor(GetCurrentThread(), bit);
        else if (g_own == 4) SetThreadAffinityMask(GetCurrentThread(), ((DWORD_PTR)3 << (bit & ~1)) & g_big);   // both halves of one core
        else SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << bit);
    }
}
static DWORD WINAPI Light(LPVOID p)
{
    int i = (int)(INT_PTR)p; if (g_group) { GROUP_AFFINITY a = {}; a.Mask = 0xFFFFFFFF; SetThreadGroupAffinity(GetCurrentThread(), &a, NULL); }
    for (;;) { Sleep(3 + i % 5); volatile double s = 1; for (long long k = 0, n = (long long)(0.08 * g_perMs); k < n; ++k) s = s * 1.0000001 + 1e-9; }
}
static DWORD WINAPI Worker(LPVOID p)
{
    int i = (int)(INT_PTR)p; Place(i + 1);
    for (;;) { WaitForSingleObject(g_go[i], INFINITE); Spin(2.0); SetEvent(g_done[i]); }
}
static DWORD_PTR BigCache()
{
    DWORD len = 0; GetLogicalProcessorInformationEx(RelationCache, NULL, &len); std::vector<BYTE> buf(len);
    DWORD_PTR big = 0; DWORD bigSize = 0, smallSize = ~0u;
    if (GetLogicalProcessorInformationEx(RelationCache, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf.data(), &len))
        for (DWORD off = 0; off < len; )
        {
            auto* e = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf.data() + off);
            if (e->Relationship == RelationCache && e->Cache.Level == 3)
            {
                if (e->Cache.CacheSize > bigSize) { bigSize = e->Cache.CacheSize; big = 0; }
                if (e->Cache.CacheSize == bigSize) big |= e->Cache.GroupMask.Mask;
                if (e->Cache.CacheSize < smallSize) smallSize = e->Cache.CacheSize;
            }
            off += e->Size;
        }
    return smallSize < bigSize ? big : 0;
}

int main(int c, char** v)
{
    setvbuf(stdout, 0, _IONBF, 0); QueryPerformanceFrequency(&F);
    if (c < 3) { printf("usage: corestest <seconds> <plain|group> [none|mask|ideal|one]\n"); return 1; }
    int secs = atoi(v[1]); g_group = !strcmp(v[2], "group");
    const char* own = c > 3 ? v[3] : "none"; g_own = !strcmp(own, "mask") ? 1 : !strcmp(own, "ideal") ? 2 : !strcmp(own, "one") ? 3 : !strcmp(own, "pair") ? 4 : 0;
    timeBeginPeriod(1);
    g_big = BigCache(); if (!g_big) { printf("all cores share the same size of cache here - nothing to test\n"); return 2; }
    bool mod = GetFileAttributesA(".\\winmm.dll") != INVALID_FILE_ATTRIBUTES;
    if (mod) { if (!LoadLibraryA(".\\winmm.dll")) { printf("winmm.dll here didn't load\n"); return 1; } Sleep(1500); }
    if (g_own) SetProcessAffinityMask(GetCurrentProcess(), g_big);   // with Glidepath beside it too: for telling its own cost apart (CacheCores = 0)
    {   // how fast one core is, measured once on this thread
        volatile double s = 1; double t0 = Now(); long long n = 0;
        while (Now() - t0 < 200) { for (int i = 0; i < 100000; ++i) s = s * 1.0000001 + 1e-9; n += 100000; }
        g_perMs = n / (Now() - t0);
    }
    for (int i = 0; i < WORKERS; ++i) { g_go[i] = CreateEventA(0, 0, 0, 0); g_done[i] = CreateEventA(0, 0, 0, 0); CloseHandle(CreateThread(0, 0, Worker, (LPVOID)(INT_PTR)i, 0, 0)); }
    for (int i = 0; i < LIGHT; ++i) CloseHandle(CreateThread(0, 0, Light, (LPVOID)(INT_PTR)i, 0, 0));
    Place(0);
    Sleep(300);
    std::vector<double> ft; double t0 = Now();
    while (Now() - t0 < secs * 1000.0)
    {
        double a = Now();
        for (int i = 0; i < WORKERS; ++i) SetEvent(g_go[i]);
        Spin(3.0);
        WaitForMultipleObjects(WORKERS, g_done, TRUE, INFINITE);
        double took = Now() - a; if (Now() - t0 > 2000) ft.push_back(took);   // the first two seconds don't count
        while (Now() - a < 7.0) Sleep(1);   // a game at about 140 frames a second
    }
    std::sort(ft.begin(), ft.end());
    DWORD_PTR pm = 0, sm = 0; GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm);
    long long b = g_onBig, o = g_onOther; unsigned used = g_used; int n = 0; for (unsigned m = used; m; m &= m - 1) ++n;
    size_t late = 0; for (double x : ft) if (x > 7.0) ++late;   // longer than the 7 ms the game has for a frame
    printf("%s, %s%s | frames %zu: median %.2f ms, 1 in 100 over %.2f, worst %.2f, %zu too late | work on the big-cache half %.0f%%, on %d processors | process mask at the end 0x%llX\n",
           g_group ? "threads ask for every processor" : "threads ask for nothing", mod ? "Glidepath + own: " : "own: ", own,
           ft.size(), ft[ft.size() / 2], ft[(size_t)(ft.size() * 0.99)], ft.back(), late, 100.0 * b / (double)(b + o ? b + o : 1), n, (unsigned long long)pm);
    return 0;
}
