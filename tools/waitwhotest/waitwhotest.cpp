// ============================================================================
//  waitwhotest - does [Diagnostics] WaitWho name the job the game thread waits for?
// ----------------------------------------------------------------------------
//  sampler.cpp is compiled in. The main thread plays the game thread: each frame it hands a job to a pool and waits.
//  Twice the job is slow - once working, once asleep holding the frame up - and the reports must name both
//  functions, and must not list the pool's idle threads.
// ============================================================================
#include "../../sampler.cpp"
bool DiagnoseOn(const char*) { return false; }
int GpPsoSpansIn(LONGLONG, LONGLONG, GpPsoSpan*, int) { return 0; }
static DWORD g_main; DWORD GpMainThreadId() { return g_main; }
static void LogLine(const char* f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); printf("\n"); }
static HANDLE g_go, g_done; static volatile int g_kind; static volatile double g_sink;
extern "C" __declspec(dllexport) __declspec(noinline) void JobThatWorks(double ms) { LARGE_INTEGER a, b, f; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a); double x = 1; do { for (int i = 0; i < 1000; ++i) x = x * 1.0000001 + 0.1; QueryPerformanceCounter(&b); } while ((b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart < ms); g_sink = x; }
extern "C" __declspec(dllexport) __declspec(noinline) void JobThatSleeps(int ms) { HANDLE e = CreateEventA(NULL, TRUE, FALSE, NULL); WaitForSingleObject(e, ms); CloseHandle(e); g_sink = 2; }
static DWORD WINAPI Pool(LPVOID a)
{
    wchar_t n[32]; swprintf(n, 32, L"TaskGraphThreadHP %d", (int)(INT_PTR)a); SetThreadDescription(GetCurrentThread(), n);
    for (;;) { WaitForSingleObject(g_go, INFINITE); if (g_kind == 1) JobThatWorks(22); else if (g_kind == 2) JobThatSleeps(25); else JobThatWorks(0.5); SetEvent(g_done); }
}
int main()
{
    g_main = GetCurrentThreadId();
    char dir[MAX_PATH], ini[MAX_PATH]; GetModuleFileNameA(NULL, dir, MAX_PATH); *(strrchr(dir, '\\') + 1) = 0; sprintf_s(ini, "%swaitwhotest.ini", dir);
    FILE* f; fopen_s(&f, ini, "w"); fputs("[Diagnostics]\nHitchRecorder=1\nWaitWho=1\nThreads=RenderThread\n", f); fclose(f);
    g_go = CreateEventA(NULL, FALSE, FALSE, NULL); g_done = CreateEventA(NULL, FALSE, FALSE, NULL);
    for (int i = 0; i < 40; ++i) CloseHandle(CreateThread(NULL, 0, Pool, (LPVOID)(INT_PTR)i, 0, NULL));
    SamplerSetLog(LogLine); SamplerInit(ini, dir); Sleep(300);
    LARGE_INTEGER last; QueryPerformanceCounter(&last); LONGLONG t00 = last.QuadPart;
    double busy = 0; int frames = 0;
    for (int i = 0; i < 1500; ++i)
    {
        g_kind = i == 700 ? 1 : i == 1100 ? 2 : 0;
        SetEvent(g_go); WaitForSingleObject(g_done, INFINITE); JobThatWorks(2);
        LARGE_INTEGER n; QueryPerformanceCounter(&n); LONGLONG d = n.QuadPart - last.QuadPart; last = n; ++frames; busy += d * 1000.0 / s_freq;
        if (d * 1000.0 / s_freq > 15) { printf("long frame %d: %.1f ms\n", i, d * 1000.0 / s_freq); SamplerOnHitch(n.QuadPart, d, (n.QuadPart - t00) * 1000.0 / s_freq); }
    }
    Sleep(300); printf("average frame %.2f ms\n", busy / frames);
    char out[MAX_PATH]; sprintf_s(out, "%sglidepath_hitches.txt", dir); fopen_s(&f, out, "r"); if (!f) { printf("FAILED: no report\n"); return 1; }
    char line[8000]; bool works = false, sleeps = false, idle = false;
    while (fgets(line, sizeof(line), f)) if (strstr(line, "HITCH") || strstr(line, "looks at") || strncmp(line, "    in ", 7) == 0)
    { line[300] = 0; printf("%s\n", line); if (strstr(line, "running: ") && strstr(line, "JobThatWorks")) works = true; if (strstr(line, "waiting: ") && strstr(line, "JobThatSleeps")) sleeps = true; if (strstr(line, "threads) waiting")) idle = true; }
    printf("%s\n", works && sleeps && !idle ? "ALL OK" : "FAILED"); fflush(stdout); TerminateProcess(GetCurrentProcess(), works && sleeps && !idle ? 0 : 1);
}
