// ============================================================================
//  stalltest - does the hitch recorder's own housekeeping hold the game up?
// ----------------------------------------------------------------------------
//  sampler.cpp is compiled in. The process is made to look like a game (a few
//  hundred threads and DLLs); threads that each do one kind of everyday work in
//  a tight loop note their longest pause while the recorder's housekeeping runs.
//  A pause much longer than the idle one names what that step blocks.
// ============================================================================
#include "../../sampler.cpp"
#include <tlhelp32.h>
#include <atomic>
bool DiagnoseOn(const char*) { return false; }
int GpPsoSpansIn(LONGLONG, LONGLONG, GpPsoSpan*, int) { return 0; }
DWORD GpMainThreadId() { return GetCurrentThreadId(); }

static std::atomic<bool> g_stop{ false };
struct Probe { const char* what; void (*work)(); std::atomic<double> worst{ 0 }; std::atomic<LONG64> loops{ 0 }; };
static double Ms(LONGLONG t) { return t * 1000.0 / s_freq; }
static LONGLONG Now() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; }

static volatile double g_sink;
static void WCompute() { double x = 1; for (int i = 0; i < 2000; ++i) x = x * 1.0000001 + 0.1; g_sink = x; }
static void WHeap()    { void* p = HeapAlloc(GetProcessHeap(), 0, 4000); HeapFree(GetProcessHeap(), 0, p); }
static void WVirtual() { void* p = VirtualAlloc(NULL, 1 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); if (p) { *(volatile char*)p = 1; VirtualFree(p, 0, MEM_RELEASE); } }
static void WModule()  { GetModuleHandleA("kernel32.dll"); }
static void WProc()    { GetProcAddress(GetModuleHandleA("kernel32.dll"), "Sleep"); }
static void WEvent()   { thread_local HANDLE e = CreateEventA(NULL, FALSE, FALSE, NULL); SetEvent(e); WaitForSingleObject(e, 100); }
static void WYield()   { SwitchToThread(); }
static void WThread()  { HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentThreadId()); if (h) CloseHandle(h); }
// touching fresh memory (a page fault each time), as streaming and the heap do all the time
static void WFault()
{
    thread_local char* p = NULL; thread_local size_t at = 0; const size_t SZ = 64u << 20;
    if (!p || at >= SZ) { if (p) VirtualFree(p, 0, MEM_RELEASE); p = (char*)VirtualAlloc(NULL, SZ, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); at = 0; }
    if (p) { p[at] = 1; at += 4096; }
}
static DWORD WINAPI FaultThread(LPVOID) { while (!g_stop) { for (int i = 0; i < 64; ++i) WFault(); SwitchToThread(); } return 0; }
// two threads handing work to each other, as a render thread and its helpers do
static HANDLE g_a, g_b;
static void WHandoff() { SignalObjectAndWait(g_a, g_b, 100, FALSE); }
static DWORD WINAPI Helper(LPVOID) { while (!g_stop) { if (WaitForSingleObject(g_a, 50) == WAIT_OBJECT_0) SetEvent(g_b); } return 0; }

// a frame: hand a short job to each of the helper threads (below normal priority, as Unreal's are), wait for all
static const int HELPERS = 22;
static HANDLE g_go[HELPERS], g_done; static volatile LONG g_left;
static DWORD_PTR g_helperMask = 0;
static DWORD WINAPI FrameHelper(LPVOID a)
{
    int i = (int)(INT_PTR)a;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    if (g_helperMask) SetThreadAffinityMask(GetCurrentThread(), g_helperMask);
    while (!g_stop)
        if (WaitForSingleObject(g_go[i], 100) == WAIT_OBJECT_0)
        {
            double x = 1; for (int k = 0; k < 400000; ++k) x = x * 1.0000001 + 0.1;   // ~0.5 ms
            g_sink = x;
            if (!InterlockedDecrement(&g_left)) SetEvent(g_done);
        }
    return 0;
}
static void WFrame()
{
    g_left = HELPERS;
    for (auto h : g_go) SetEvent(h);
    WaitForSingleObject(g_done, 1000);
}

static Probe g_probes[] = { { "compute", WCompute }, { "heap", WHeap }, { "virtual memory", WVirtual }, { "module lookup", WModule },
    { "function lookup", WProc }, { "event", WEvent }, { "yield", WYield }, { "open thread", WThread }, { "hand-off", WHandoff }, { "page fault", WFault }, { "FRAME", WFrame } };
static const int N = sizeof(g_probes) / sizeof(g_probes[0]);
static DWORD WINAPI ProbeThread(LPVOID a)
{
    Probe& p = *(Probe*)a;
    LONGLONG last = Now();
    while (!g_stop)
    {
        p.work();
        LONGLONG n = Now(); double ms = Ms(n - last); last = n;
        if (ms > p.worst) p.worst = ms;
        ++p.loops;
    }
    return 0;
}
static DWORD WINAPI Idle(LPVOID) { while (!g_stop) Sleep(200); return 0; }

static void Print(const char* step, double took)
{
    printf("%-34s %7.2f ms |", step, took);
    for (int i = 0; i < N; ++i) printf(" %s %.2f |", g_probes[i].what, g_probes[i].worst.load());
    printf("\n");
}
static void Clear() { for (auto& p : g_probes) p.worst = 0; }
template<class F> static void Step(const char* name, F f)
{
    double worst[16] = {}, took = 0;
    for (int r = 0; r < 20; ++r)
    {
        Sleep(30); Clear();
        LONGLONG t = Now(); f(); double ms = Ms(Now() - t);
        if (ms > took) took = ms;
        for (int i = 0; i < N; ++i) worst[i] = std::max(worst[i], g_probes[i].worst.load());
    }
    for (int i = 0; i < N; ++i) g_probes[i].worst = worst[i];
    Print(name, took);
}

int main(int argc, char** argv)
{
    int threads = argc > 1 ? atoi(argv[1]) : 220;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = f.QuadPart;
    static const char* dlls[] = { "d3d12.dll", "d3d11.dll", "dxgi.dll", "user32.dll", "ole32.dll", "shell32.dll", "ws2_32.dll", "winhttp.dll",
        "mf.dll", "mfplat.dll", "dinput8.dll", "xinput1_4.dll", "dsound.dll", "crypt32.dll", "wininet.dll", "propsys.dll", "urlmon.dll",
        "setupapi.dll", "d3dcompiler_47.dll", "dbghelp.dll", "wmvcore.dll", "msxml6.dll", "dwrite.dll", "d2d1.dll", "uiautomationcore.dll",
        "explorerframe.dll", "mshtml.dll", "comctl32.dll", "gdiplus.dll", "windowscodecs.dll", "iertutil.dll", "quartz.dll", "evr.dll",
        "wmp.dll", "webservices.dll", "wsdapi.dll", "netapi32.dll", "rasapi32.dll", "tapi32.dll", "winspool.drv", "credui.dll", "activeds.dll" };
    for (auto d : dlls) LoadLibraryA(d);
    for (int i = 0; i < threads; ++i) CloseHandle(CreateThread(NULL, 65536, Idle, NULL, 0, NULL));
    g_a = CreateEventA(NULL, FALSE, FALSE, NULL); g_b = CreateEventA(NULL, FALSE, FALSE, NULL);
    CloseHandle(CreateThread(NULL, 0, Helper, NULL, 0, NULL));
    g_helperMask = argc > 2 ? (DWORD_PTR)_strtoui64(argv[2], NULL, 16) : 0;   // where the helpers and the recorder may run
    g_done = CreateEventA(NULL, FALSE, FALSE, NULL);
    for (int i = 0; i < HELPERS; ++i)
    {
        g_go[i] = CreateEventA(NULL, FALSE, FALSE, NULL);
        CloseHandle(CreateThread(NULL, 0, FrameHelper, (LPVOID)(INT_PTR)i, 0, NULL));
    }
    if (g_helperMask) SetThreadAffinityMask(GetCurrentThread(), g_helperMask);
    int gb = argc > 3 ? atoi(argv[3]) : 0, faulters = argc > 4 ? atoi(argv[4]) : 0;   // a game's size: GB in use in 64 KB pieces, threads that fault
    for (int i = 0; i < gb * 16384; ++i) { char* q = (char*)VirtualAlloc(NULL, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); if (q) for (int k = 0; k < 65536; k += 4096) q[k] = 1; }
    for (int i = 0; i < faulters; ++i) CloseHandle(CreateThread(NULL, 0, FaultThread, NULL, 0, NULL));
    for (auto& p : g_probes) CloseHandle(CreateThread(NULL, 0, ProbeThread, &p, 0, NULL));
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    BuildModules();
    printf("%d threads, %zu DLLs; the longest pause (ms) of each kind of work during 20 runs of each step\n", threads, s_mods.size());
    Sleep(1500);   // the threads' own start
    Step("nothing (10 ms)", [] { Sleep(10); });
    Step("BuildModules", [] { BuildModules(); });
    Step("FindThreads", [] { FindThreads(); });
    Step("AutoPick", [] { AutoPick(2.0); });
    Step("the old way (Toolhelp), once", [] {   // what FindThreads and AutoPick each did until 0.7.8
        HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); THREADENTRY32 te = { sizeof(te) };
        for (BOOL ok = Thread32First(s, &te); ok; ok = Thread32Next(s, &te)) {}
        CloseHandle(s); });
    Step("nothing again (100 ms)", [] { Sleep(100); });
    g_stop = true; Sleep(300);
    return 0;
}
