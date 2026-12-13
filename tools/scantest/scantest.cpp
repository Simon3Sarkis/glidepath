// scantest.cpp - what does looking through a game's memory cost the game?
// Fills N GB in 64 KB..2 MB blocks, runs "game" threads that allocate, touch and free memory all the time, and
// measures their longest stall while each way of listing / reading the memory runs.
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <vector>
#include <string>
#include <algorithm>
#pragma comment(lib, "psapi.lib")
static LONGLONG F; static LONGLONG Now() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; }
static volatile LONG g_stop, g_phase;
struct Stat { double worst; double sum; LONG n, over1, over5; };
static Stat g_st[8][16];
static DWORD WINAPI Game(LPVOID a)
{
    int me = (int)(INT_PTR)a; SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    while (!g_stop)
    {
        LONG ph = g_phase; LONGLONG t = Now();
        BYTE* p = (BYTE*)VirtualAlloc(NULL, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        for (int i = 0; i < 65536; i += 4096) p[i] = 1;
        VirtualFree(p, 0, MEM_RELEASE);
        double ms = (Now() - t) * 1000.0 / F; Stat& s = g_st[me][ph];
        if (ms > s.worst) s.worst = ms; s.sum += ms; s.n++; if (ms > 1) s.over1++; if (ms > 5) s.over5++;
        if (!(s.n & 15)) Sleep(1);
    }
    return 0;
}
static std::vector<std::pair<BYTE*, SIZE_T>> g_blocks;
static DWORD_PTR g_mask; static volatile LONG g_next; static std::vector<std::pair<BYTE*, SIZE_T>> g_work; static int g_pause, g_prio; static SIZE_T g_slice = 4u << 20;
static DWORD WINAPI Reader(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), g_prio); if (g_mask) SetThreadAffinityMask(GetCurrentThread(), g_mask);
    BYTE* buf = (BYTE*)VirtualAlloc(NULL, g_slice, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    for (;;)
    {
        LONG i = InterlockedIncrement(&g_next) - 1; if (i >= (LONG)g_work.size()) break;
        for (SIZE_T o = 0; o < g_work[i].second; o += g_slice)
        {
            SIZE_T w = min(g_slice, g_work[i].second - o), got = 0; ReadProcessMemory(GetCurrentProcess(), g_work[i].first + o, buf, w, &got);
            static volatile UINT64 sink; UINT64 x = 0; for (SIZE_T k = 0; k + 8 <= got; k += 8) x += *(UINT64*)(buf + k); sink = x;
            if (g_pause) Sleep(g_pause);
        }
    }
    VirtualFree(buf, 0, MEM_RELEASE); return 0;
}

// a "frame" thread: fixed work on 40 MB it keeps in the cache, timed over and over
static double g_frame[16][2]; static LONG g_frames[16];
static DWORD WINAPI Frame(LPVOID a)
{
    SetThreadAffinityMask(GetCurrentThread(), 0xFFFF); SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    const UINT32 N = (a ? 4u : 40u) << 18; UINT32* p = (UINT32*)VirtualAlloc(NULL, N * 4ull, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    for (UINT32 i = 0; i < N; ++i) p[i] = (UINT32)(i * 2654435761u + 12345u) & (N - 1);
    UINT32 x = 1;
    while (!g_stop)
    {
        LONG ph = g_phase; LONGLONG t = Now();
        for (int k = 0; k < 100000; ++k) x = (p[x] + k) & (N - 1);
        double ms = (Now() - t) * 1000.0 / F;
        if (!a && ph == g_phase) { g_frame[ph][0] += ms; if (ms > g_frame[ph][1]) g_frame[ph][1] = ms; g_frames[ph]++; }
    }
    static volatile UINT32 sink; sink = x; return 0;
}
static double Read(int threads, int prio, int pause)
{
    g_next = 0; g_prio = prio; g_pause = pause; LONGLONG t = Now(); HANDLE h[16];
    for (int i = 0; i < threads; ++i) h[i] = CreateThread(NULL, 0, Reader, NULL, 0, NULL);
    WaitForMultipleObjects(threads, h, TRUE, INFINITE); for (int i = 0; i < threads; ++i) CloseHandle(h[i]);
    return (Now() - t) * 1000.0 / F;
}
static const char* g_names[16]; static double g_took[16]; static int g_nGame = 6;
template<class T> static void Phase(int i, const char* name, T f)
{
    g_names[i] = name; Sleep(300); g_phase = i; Sleep(20); g_took[i] = f(); g_phase = 0; 
}
// "scantest <GB> <rounds>": the ways of reading one after the other, round after round (a busy PC then hits all of them
// alike); the frame work's middle and 95% time while each one reads
static int Rounds(int rounds)
{
    struct Way { const char* name; int threads, prio, pause; DWORD_PTR mask; std::vector<double> ms; double took; };
    static Way w[] = {
        { "no search", 0, 0, 0, 0 }, { "4 threads, the game's cores", 4, THREAD_PRIORITY_BELOW_NORMAL, 0, 0xFFFF }, { "2 threads lowest, the game's cores", 2, THREAD_PRIORITY_LOWEST, 0, 0xFFFF },
        { "1 thread lowest, the game's cores", 1, THREAD_PRIORITY_LOWEST, 0, 0xFFFF },
        { "4 threads, the other cores", 4, THREAD_PRIORITY_BELOW_NORMAL, 0, 0xFFFF0000 }, { "8 threads, the other cores", 8, THREAD_PRIORITY_BELOW_NORMAL, 0, 0xFFFF0000 } };
    static volatile LONG on = 0, quit = 0; static std::vector<double>* volatile into;
    auto frame = [](LPVOID a) -> DWORD {
        SetThreadAffinityMask(GetCurrentThread(), 0xFFFF); SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        const UINT32 N = (a ? 4u : 40u) << 18; UINT32* p = (UINT32*)VirtualAlloc(NULL, N * 4ull, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        for (UINT32 i = 0; i < N; ++i) p[i] = (UINT32)(i * 2654435761u + 12345u) & (N - 1);
        UINT32 x = 1; while (!quit) { LONG was = on; LONGLONG t = Now(); for (int k = 0; k < 100000; ++k) x = (p[x] + k) & (N - 1); double ms = (Now() - t) * 1000.0 / F; if (!a && was && was == on) into->push_back(ms); }
        static volatile UINT32 sink; sink = x; return 0; };
    for (int i = 0; i < 4; ++i) CloseHandle(CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)+frame, (LPVOID)(INT_PTR)i, 0, NULL));
    Sleep(1000); g_slice = 1u << 20; LONG id = 0;
    for (int r = 0; r < rounds; ++r) for (auto& k : w)
    {
        Sleep(150); into = &k.ms; g_mask = k.mask; on = ++id; LONGLONG t = Now();
        if (k.threads) Read(k.threads, k.prio, k.pause); else Sleep(400);
        on = 0; k.took += (Now() - t) * 1000.0 / F;
    }
    quit = 1; Sleep(50);
    for (auto& k : w) { std::sort(k.ms.begin(), k.ms.end()); size_t n = k.ms.size(); printf("%-42s took %6.0f ms | frame work middle %.2f ms, 95%% %.2f ms (%zu)\n", k.name, k.took / rounds, n ? k.ms[n / 2] : 0, n ? k.ms[n * 95 / 100] : 0, n); }
    return 0;
}
int main(int argc, char** argv)
{
    LARGE_INTEGER q; QueryPerformanceFrequency(&q); F = q.QuadPart; int gb = argc > 1 ? atoi(argv[1]) : 8;
    SIZE_T left = (SIZE_T)gb << 30; unsigned r = 1;
    while (left > 0) { r = r * 1103515245 + 12345; SIZE_T n = 65536ull << ((r >> 16) % 6); if (n > left) n = left; BYTE* p = (BYTE*)VirtualAlloc(NULL, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); if (!p) break; for (SIZE_T k = 0; k < n; k += 4096) p[k] = (BYTE)k; g_work.push_back({ p, n }); left -= n; }
    printf("%d GB in %zu blocks\n", gb, g_work.size());
    if (argc > 2) return Rounds(atoi(argv[2]));
    HANDLE h[8]; for (int i = 0; i < g_nGame; ++i) h[i] = CreateThread(NULL, 0, Game, (LPVOID)(INT_PTR)i, 0, NULL);
    for (int i = 0; i < 5; ++i) CloseHandle(CreateThread(NULL, 0, Frame, (LPVOID)(INT_PTR)i, 0, NULL));
    Sleep(1500);
    Phase(1, "nothing", [] { Sleep(1500); return 1500.0; });
    SIZE_T cap = 8u << 20; ULONG_PTR* ws = (ULONG_PTR*)VirtualAlloc(NULL, (cap + 1) * 8, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    auto timeit = [](auto f) { LONGLONG t = Now(); f(); return (Now() - t) * 1000.0 / F; };
    Phase(2, "QueryWorkingSet (one call)", [&] { return timeit([&] { K32QueryWorkingSet(GetCurrentProcess(), ws, (DWORD)((cap + 1) * 8)); }); });
    Phase(3, "VirtualQuery walk", [&] { return timeit([&] { MEMORY_BASIC_INFORMATION m; for (BYTE* p = 0; VirtualQuery(p, &m, sizeof(m)); p = (BYTE*)m.BaseAddress + m.RegionSize); }); });
    auto ex = [&](int batch, int every) { return timeit([&] {
        std::vector<PSAPI_WORKING_SET_EX_INFORMATION> v; int k = 0;
        for (auto& b : g_work) for (SIZE_T o = 0; o < b.second; o += 4096) { v.push_back({ b.first + o }); if ((int)v.size() == batch) { K32QueryWorkingSetEx(GetCurrentProcess(), v.data(), (DWORD)(v.size() * sizeof(v[0]))); v.clear(); if (every && ++k % every == 0) Sleep(1); } } }); };
    Phase(4, "QueryWorkingSetEx, 16 at a time", [&] { return ex(16, 0); });
    Phase(5, "QueryWorkingSetEx, 512 at a time", [&] { return ex(512, 0); });
    Phase(6, "read, 8 threads below normal", [&] { return Read(8, THREAD_PRIORITY_BELOW_NORMAL, 0); });
    Phase(7, "read, 2 threads lowest", [&] { return Read(2, THREAD_PRIORITY_LOWEST, 0); });
    Phase(8, "read, 1 thread lowest", [&] { return Read(1, THREAD_PRIORITY_LOWEST, 0); });
    g_slice = 65536;
    Phase(9, "read, 4 threads on the V-Cache die", [&] { g_slice = 5u << 20; g_mask = 0xFFFF; return Read(4, THREAD_PRIORITY_BELOW_NORMAL, 0); });
    g_slice = 5u << 20;
    Phase(10, "read, 8 threads on the V-Cache die", [&] { g_mask = 0xFFFF; return Read(8, THREAD_PRIORITY_BELOW_NORMAL, 0); });
    Phase(11, "read, 8 threads on the other die", [&] { g_mask = 0xFFFF0000; return Read(8, THREAD_PRIORITY_BELOW_NORMAL, 0); });
    Phase(12, "read, 4 threads on the other die", [&] { g_mask = 0xFFFF0000; return Read(4, THREAD_PRIORITY_BELOW_NORMAL, 0); });
    Phase(13, "read, 1 thread on the other die", [&] { g_mask = 0xFFFF0000; return Read(1, THREAD_PRIORITY_LOWEST, 0); });
    Phase(14, "  same, 1 ms rest after each 5 MB", [&] { return Read(1, THREAD_PRIORITY_LOWEST, 1); });
    g_stop = 1; WaitForMultipleObjects(g_nGame, h, TRUE, INFINITE);
    printf("%-38s %9s | game threads: %9s %9s %8s %8s\n", "while this ran", "took ms", "longest", "average", ">1 ms", ">5 ms");
    for (int p = 1; p < 16; ++p) if (g_names[p]) { Stat s = {}; for (int i = 0; i < g_nGame; ++i) { Stat& x = g_st[i][p]; s.worst = max(s.worst, x.worst); s.sum += x.sum; s.n += x.n; s.over1 += x.over1; s.over5 += x.over5; }
        printf("%-38s %9.0f | %22.2f %9.3f %8ld %8ld  of %ld | frame work avg %.2f ms, longest %.2f\n", g_names[p], g_took[p], s.worst, s.n ? s.sum / s.n : 0, s.over1, s.over5, s.n, g_frames[p] ? g_frame[p][0] / g_frames[p] : 0, g_frame[p][1]); }
    return 0;
}
