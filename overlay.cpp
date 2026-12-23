// ============================================================================
//  overlay.cpp - Glidepath's in-game stats overlay ([Overlay], 0.6.1)
// ----------------------------------------------------------------------------
//  A translucent panel in a corner of the game's picture: GPU load, temperature,
//  power and clock; video memory; CPU and memory, the game's share of each;
//  frame rate, frame time, the slowest frame and the 1% / 0.1% lows; a frame-
//  time graph with hitches in red; and what Glidepath sees: the memory pool,
//  shaders built while playing, and the last hitch with its likely cause.
//
//  It is drawn on the game's own graphics queue, into the back buffer, just
//  before the game's Present reaches Windows: one small command list, its own
//  pipeline, root signature, font texture and vertex buffer. Its objects are
//  made through the unhooked Create calls, so they never land in the memory
//  pools or in glidepath_pipelines.bin. The numbers are gathered on a thread
//  of its own twice a second (NVIDIA cards through the driver's nvml.dll, any
//  card's load through Windows' GPU counters).
//
//  In Direct3D 11 games (0.6.2) it is drawn on the game's immediate context,
//  inside a device context state of its own (SwapDeviceContextState), so none
//  of the game's state is touched; the same shaders, font and panel.
//
//  Off by default. [Overlay] Overlay = 1 shows it from the start, 2 waits for
//  the key (F10 by default) which shows and hides it at any time.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3d11_1.h>   // GLIDEPATH 0.6.2: Direct3D 11 games
#include <psapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <vector>
#include <algorithm>
#include "overlay_vs.h"   // g_overlayVS (build.bat: fxc overlay.hlsl)
#include "overlay_ps.h"   // g_overlayPS
#pragma comment(lib, "gdi32.lib")   // the font atlas

typedef void (*PFN_Log)(const char*, ...);

// ---- from glidepath.cpp / pso.cpp
struct OverlayGp { double poolMB; int fixOn; int capFps; const char* version; };
void    GpOverlayStats(OverlayGp* out);
WORD    GpKeyVk(const char* k);
bool    GpGameHasFocus();
HRESULT GpOwnCommitted(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC* rd,
                       D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp);
HRESULT GpOwnGraphicsPso(ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp);
void    PsoCounts(long* compiledInGame, long* held);
void    PacingBenchState(int* on, double* sec, int* limit, int* justSaved);
extern volatile LONG g_gpApi;   // glidepath.cpp: 11 or 12 once the game's renderer is known

static PFN_Log s_log;
#define OLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

// ---- settings (read at launch)
static int  s_mode = 0;            // 0 off, 1 shown at start, 2 hidden until the key
static char s_key[32] = "F10";
static char s_font[64] = "Arial";   // [Overlay] Font: any font installed in Windows
static int  s_corner = 0;          // 0 bottom left, 1 top left, 2 top right, 3 bottom right
static int  s_sizePct = 100;
static volatile LONG s_visible = 0;

// ---- frames (written by OverlayOnFrame on the presenting thread)
static const int RING = 4096;
static float s_ft[RING];
static BYTE  s_hitch[RING];        // 0 = normal frame, 1 + cause for a hitch
static volatile LONG s_frames = 0;
static volatile LONG s_hitchCount = 0;
static volatile LONG s_lastHitchFrame = -1;
static float s_lastHitchMs = 0;
static int   s_lastHitchCause = 0;
static const char* const CAUSES[] = { "game's own work", "shaders", "graphics memory", "driver or Windows", "loading" };

// ---- the text the stats thread prepares for the panel
struct Row { char c[4][40]; };
static const int ROWS = 9, INFO = 4;
static SRWLOCK s_textLock = SRWLOCK_INIT;
static Row  s_rows[ROWS];
static char s_info[INFO][96];
static float s_graphTop = 33.3f;

// ---- what the render side tells the stats thread
static LUID s_luid = {};
static volatile LONG s_luidSet = 0;
static UINT s_bbW = 0, s_bbH = 0;
static DXGI_FORMAT s_bbFmt = DXGI_FORMAT_UNKNOWN;
static int  s_fullscreen = 0;
static bool s_pqScreen = false;   // the game's screen is in HDR10 (PQ) mode
// overlay brightness for the back buffer's format: scRGB 1.0 is 80 nits; a 10-bit buffer on an HDR10 screen holds PQ
// values, where the SDR 0.92 white would be thousands of nits - 0.62 x gives ~200 nits there
static float OverlayBright(DXGI_FORMAT f)
{
    if (f == DXGI_FORMAT_R16G16B16A16_FLOAT) return 2.5f;
    if (f == DXGI_FORMAT_R10G10B10A2_UNORM && s_pqScreen) return 0.62f;
    return 1.0f;
}
static void CheckScreen(IDXGISwapChain* sc)
{
    BOOL fs = FALSE; sc->GetFullscreenState(&fs, NULL); s_fullscreen = fs ? 1 : 0;
    IDXGIOutput* o = NULL; IDXGIOutput6* o6 = NULL; DXGI_OUTPUT_DESC1 od = {};
    bool pq = false;
    if (SUCCEEDED(sc->GetContainingOutput(&o)) && o && SUCCEEDED(o->QueryInterface(IID_PPV_ARGS(&o6))) && SUCCEEDED(o6->GetDesc1(&od)))
        pq = od.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    if (o6) o6->Release(); if (o) o->Release();
    s_pqScreen = pq;
}

void OverlaySetLog(PFN_Log fn) { s_log = fn; }
bool OverlayWanted() { return s_mode != 0; }

// ============================================================================
// Numbers
// ============================================================================

// NVIDIA: nvml.dll comes with the driver
typedef int (*PFN_nvmlInit)();
typedef int (*PFN_nvmlCount)(unsigned*);
typedef int (*PFN_nvmlHandle)(unsigned, void**);
typedef int (*PFN_nvmlName)(void*, char*, unsigned);
struct NvUtil { unsigned gpu, memory; };
typedef int (*PFN_nvmlUtil)(void*, NvUtil*);
typedef int (*PFN_nvmlTemp)(void*, int, unsigned*);
typedef int (*PFN_nvmlPower)(void*, unsigned*);
typedef int (*PFN_nvmlClock)(void*, int, unsigned*);
static struct { void* dev; PFN_nvmlUtil util; PFN_nvmlTemp temp; PFN_nvmlPower power; PFN_nvmlClock clock; bool tried; } s_nv;

static void NvOpen(const char* gpuName)
{
    s_nv.tried = true;
    HMODULE m = LoadLibraryExA("nvml.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) m = LoadLibraryA("C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
    if (!m) return;
    auto init = (PFN_nvmlInit)GetProcAddress(m, "nvmlInit_v2");
    auto count = (PFN_nvmlCount)GetProcAddress(m, "nvmlDeviceGetCount_v2");
    auto handle = (PFN_nvmlHandle)GetProcAddress(m, "nvmlDeviceGetHandleByIndex_v2");
    auto name = (PFN_nvmlName)GetProcAddress(m, "nvmlDeviceGetName");
    s_nv.util = (PFN_nvmlUtil)GetProcAddress(m, "nvmlDeviceGetUtilizationRates");
    s_nv.temp = (PFN_nvmlTemp)GetProcAddress(m, "nvmlDeviceGetTemperature");
    s_nv.power = (PFN_nvmlPower)GetProcAddress(m, "nvmlDeviceGetPowerUsage");
    s_nv.clock = (PFN_nvmlClock)GetProcAddress(m, "nvmlDeviceGetClockInfo");
    if (!init || !count || !handle || init() != 0) return;
    unsigned n = 0;
    if (count(&n) != 0 || !n) return;
    void* pick = NULL;
    for (unsigned i = 0; i < n; ++i)   // the card the game draws on, by name; else the first
    {
        void* h = NULL; char nm[96] = "";
        if (handle(i, &h) != 0) continue;
        if (!pick) pick = h;
        if (name && name(h, nm, sizeof(nm)) == 0 && gpuName[0] && strstr(gpuName, nm)) { pick = h; break; }
    }
    s_nv.dev = pick;
}

// Any card: the game's share of the 3D engine, from Windows' "GPU Engine" counters
// (pdh.dll is loaded only when the overlay is on, so the DLL doesn't import it)
static PDH_HQUERY s_pdhQ;
static PDH_HCOUNTER s_pdhC;
static bool s_pdhTried;
typedef PDH_STATUS (WINAPI* PFN_PdhOpen)(LPCWSTR, DWORD_PTR, PDH_HQUERY*);
typedef PDH_STATUS (WINAPI* PFN_PdhAdd)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER*);
typedef PDH_STATUS (WINAPI* PFN_PdhCollect)(PDH_HQUERY);
typedef PDH_STATUS (WINAPI* PFN_PdhArray)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_W);
static PFN_PdhCollect s_pdhCollect;
static PFN_PdhArray s_pdhArray;
static double PdhGameGpu()
{
    if (!s_pdhTried)
    {
        s_pdhTried = true;
        HMODULE m = LoadLibraryExA("pdh.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto open = m ? (PFN_PdhOpen)GetProcAddress(m, "PdhOpenQueryW") : NULL;
        auto add = m ? (PFN_PdhAdd)GetProcAddress(m, "PdhAddEnglishCounterW") : NULL;
        s_pdhCollect = m ? (PFN_PdhCollect)GetProcAddress(m, "PdhCollectQueryData") : NULL;
        s_pdhArray = m ? (PFN_PdhArray)GetProcAddress(m, "PdhGetFormattedCounterArrayW") : NULL;
        if (!open || !add || !s_pdhCollect || !s_pdhArray) return -1;
        if (open(NULL, 0, &s_pdhQ) != ERROR_SUCCESS) { s_pdhQ = NULL; return -1; }
        if (add(s_pdhQ, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &s_pdhC) != ERROR_SUCCESS) { s_pdhQ = NULL; return -1; }
        s_pdhCollect(s_pdhQ);
        return -1;
    }
    if (!s_pdhQ || s_pdhCollect(s_pdhQ) != ERROR_SUCCESS) return -1;
    DWORD size = 0, count = 0;
    if (s_pdhArray(s_pdhC, PDH_FMT_DOUBLE, &size, &count, NULL) != PDH_MORE_DATA) return -1;
    std::vector<BYTE> buf(size);
    auto items = (PDH_FMT_COUNTERVALUE_ITEM_W*)buf.data();
    if (s_pdhArray(s_pdhC, PDH_FMT_DOUBLE, &size, &count, items) != ERROR_SUCCESS) return -1;
    wchar_t me[32]; swprintf_s(me, L"pid_%lu_", GetCurrentProcessId());
    double sum = 0;
    for (DWORD i = 0; i < count; ++i)
        if (items[i].FmtValue.CStatus == ERROR_SUCCESS && wcsstr(items[i].szName, me)) sum += items[i].FmtValue.doubleValue;
    return sum > 100 ? 100 : sum;
}

static void CpuName(char* out, size_t n)
{
    out[0] = 0;
    HKEY k;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &k) != ERROR_SUCCESS) return;
    DWORD sz = (DWORD)n;
    if (RegQueryValueExA(k, "ProcessorNameString", NULL, NULL, (BYTE*)out, &sz) != ERROR_SUCCESS) out[0] = 0;
    RegCloseKey(k);
    out[n - 1] = 0;
    char* p = out; while (*p == ' ') ++p;   // some CPUs pad the name
    if (p != out) memmove(out, p, strlen(p) + 1);
    for (size_t l = strlen(out); l && out[l - 1] == ' '; --l) out[l - 1] = 0;
}

static ULONGLONG Ft(const FILETIME& f) { return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime; }
static void Gb(char* o, size_t n, double mb) { _snprintf_s(o, n, _TRUNCATE, mb >= 1024 ? "%.2f GB" : "%.0f MB", mb >= 1024 ? mb / 1024 : mb); }

static DWORD WINAPI StatsThread(LPVOID)
{
    char cpu[96]; CpuName(cpu, sizeof(cpu));
    char gpu[128] = "";
    IDXGIAdapter3* adapter = NULL;
    double vramTotalMB = 0;
    SYSTEM_INFO si; GetSystemInfo(&si);
    FILETIME pIdle = {}, pKern = {}, pUser = {}, c, e, gk = {}, gu = {};
    GetSystemTimes(&pIdle, &pKern, &pUser);
    GetProcessTimes(GetCurrentProcess(), &c, &e, &gk, &gu);
    ULONGLONG pGame = Ft(gk) + Ft(gu);
    LARGE_INTEGER fq, t0; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
    std::vector<float> sorted;
    for (;;)
    {
        Sleep(500);
        if (!s_visible) continue;

        // the card, once the game's device is known
        if (!adapter && s_luidSet)
        {
            typedef HRESULT (WINAPI* PFN_CF)(REFIID, void**);
            auto cf = (PFN_CF)GetProcAddress(GetModuleHandleA("dxgi.dll"), "CreateDXGIFactory1");
            IDXGIFactory4* f = NULL;
            if (cf && SUCCEEDED(cf(IID_PPV_ARGS(&f))))
            {
                if (SUCCEEDED(f->EnumAdapterByLuid(s_luid, IID_PPV_ARGS(&adapter))))
                {
                    DXGI_ADAPTER_DESC1 d = {};
                    adapter->GetDesc1(&d);
                    WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, gpu, sizeof(gpu), NULL, NULL);
                    vramTotalMB = d.DedicatedVideoMemory / 1048576.0;
                }
                f->Release();
            }
            if (!s_nv.tried && strstr(gpu, "NVIDIA")) NvOpen(gpu);
        }

        // CPU: the whole PC, and the game's share of all its processors
        FILETIME idle, kern, user;
        GetSystemTimes(&idle, &kern, &user);
        ULONGLONG di = Ft(idle) - Ft(pIdle), dk = Ft(kern) - Ft(pKern), du = Ft(user) - Ft(pUser);
        pIdle = idle; pKern = kern; pUser = user;
        double cpuAll = dk + du ? 100.0 * (double)(dk + du - di) / (double)(dk + du) : 0;
        GetProcessTimes(GetCurrentProcess(), &c, &e, &gk, &gu);
        ULONGLONG game = Ft(gk) + Ft(gu);
        LARGE_INTEGER t1; QueryPerformanceCounter(&t1);
        double wall100ns = (double)(t1.QuadPart - t0.QuadPart) * 1e7 / (double)fq.QuadPart;
        double cpuGame = wall100ns > 0 ? 100.0 * (double)(game - pGame) / (wall100ns * si.dwNumberOfProcessors) : 0;
        pGame = game; t0 = t1;

        // memory
        MEMORYSTATUSEX ms = { sizeof(ms) }; GlobalMemoryStatusEx(&ms);
        PROCESS_MEMORY_COUNTERS_EX pm = {}; pm.cb = sizeof(pm);
        GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm));
        double ramUsed = (ms.ullTotalPhys - ms.ullAvailPhys) / 1048576.0, ramTotal = ms.ullTotalPhys / 1048576.0;
        double ramGame = pm.PrivateUsage / 1048576.0;

        // video memory: what the game uses against what Windows lets it use
        double vramGame = 0, vramBudget = 0;
        if (adapter)
        {
            DXGI_QUERY_VIDEO_MEMORY_INFO vi = {};
            if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vi)))
            { vramGame = vi.CurrentUsage / 1048576.0; vramBudget = vi.Budget / 1048576.0; }
        }

        // GPU: NVIDIA's own numbers, else Windows' counter for the game
        unsigned load = 0, temp = 0, mw = 0, mhz = 0;
        bool nv = s_nv.dev && s_nv.util;
        if (nv)
        {
            NvUtil u = {};
            if (s_nv.util(s_nv.dev, &u) == 0) load = u.gpu; else nv = false;
            if (s_nv.temp) s_nv.temp(s_nv.dev, 0, &temp);
            if (s_nv.power) s_nv.power(s_nv.dev, &mw);
            if (s_nv.clock) s_nv.clock(s_nv.dev, 0, &mhz);
        }
        double pdh = nv ? -1 : PdhGameGpu();

        // frames: the last second for the rate, the last ~3000 for the lows
        LONG n = s_frames;
        double sum = 0, worst = 0; int cnt = 0;
        for (LONG i = n - 1; i >= 0 && i > n - RING && sum < 1000.0; --i)
        { float f = s_ft[i & (RING - 1)]; sum += f; ++cnt; if (f > worst) worst = f; }
        double fps = sum > 0 ? cnt * 1000.0 / sum : 0, avg = cnt ? sum / cnt : 0;
        int take = n < 3000 ? (int)n : 3000;
        sorted.assign(take, 0);
        for (int i = 0; i < take; ++i) sorted[i] = s_ft[(n - 1 - i) & (RING - 1)];
        std::sort(sorted.begin(), sorted.end(), [](float a, float b) { return a > b; });
        auto low = [&](double share) { int k = (int)(take * share); if (k < 1) k = 1; if (k > take) return 0.0;
                                       double s = 0; for (int i = 0; i < k; ++i) s += sorted[i]; return s > 0 ? k * 1000.0 / s : 0.0; };
        double low1 = take >= 100 ? low(0.01) : 0, low01 = take >= 1000 ? low(0.001) : 0;
        float median = take ? sorted[take / 2] : 16.7f;

        OverlayGp gp = {}; GpOverlayStats(&gp);
        long compiled = 0, held = 0; PsoCounts(&compiled, &held);

        Row r[ROWS] = {};
        char a[40], b[40];
        _snprintf_s(r[0].c[0], 40, _TRUNCATE, "GPU");
        if (nv)
        {
            _snprintf_s(r[0].c[1], 40, _TRUNCATE, "%u%%", load);
            _snprintf_s(r[0].c[2], 40, _TRUNCATE, temp ? "%u C" : "-", temp);
            _snprintf_s(r[0].c[3], 40, _TRUNCATE, mw ? "%u W" : "-", mw / 1000);
        }
        else
        {
            _snprintf_s(r[0].c[1], 40, _TRUNCATE, pdh >= 0 ? "%.0f%%" : "-", pdh);
            _snprintf_s(r[0].c[2], 40, _TRUNCATE, "-");
            _snprintf_s(r[0].c[3], 40, _TRUNCATE, "game's 3D load");
        }
        Gb(a, sizeof(a), vramGame); Gb(b, sizeof(b), vramBudget ? vramBudget : vramTotalMB);
        _snprintf_s(r[1].c[0], 40, _TRUNCATE, "VRAM");
        _snprintf_s(r[1].c[1], 40, _TRUNCATE, "%s", a);
        _snprintf_s(r[1].c[2], 40, _TRUNCATE, "/ %s", b);
        _snprintf_s(r[1].c[3], 40, _TRUNCATE, mhz ? "%u MHz" : "", mhz);
        _snprintf_s(r[2].c[0], 40, _TRUNCATE, "CPU");
        _snprintf_s(r[2].c[1], 40, _TRUNCATE, "%.0f%%", cpuAll);
        _snprintf_s(r[2].c[2], 40, _TRUNCATE, "%lu threads", si.dwNumberOfProcessors);
        _snprintf_s(r[2].c[3], 40, _TRUNCATE, "game %.0f%%", cpuGame);
        Gb(a, sizeof(a), ramUsed); Gb(b, sizeof(b), ramTotal);
        _snprintf_s(r[3].c[0], 40, _TRUNCATE, "RAM");
        _snprintf_s(r[3].c[1], 40, _TRUNCATE, "%s", a);
        _snprintf_s(r[3].c[2], 40, _TRUNCATE, "/ %s", b);
        Gb(a, sizeof(a), ramGame);
        _snprintf_s(r[3].c[3], 40, _TRUNCATE, "game %s", a);
        _snprintf_s(r[4].c[0], 40, _TRUNCATE, "FPS");
        _snprintf_s(r[4].c[1], 40, _TRUNCATE, "%.0f", fps);
        _snprintf_s(r[4].c[2], 40, _TRUNCATE, "%.1f ms", avg);
        _snprintf_s(r[4].c[3], 40, _TRUNCATE, "max %.1f ms", worst);
        _snprintf_s(r[5].c[0], 40, _TRUNCATE, "LOWS");
        _snprintf_s(r[5].c[1], 40, _TRUNCATE, low1 > 0 ? "1%% %.0f" : "1%% -", low1);
        _snprintf_s(r[5].c[2], 40, _TRUNCATE, low01 > 0 ? "0.1%% %.0f" : "0.1%% -", low01);
        _snprintf_s(r[5].c[3], 40, _TRUNCATE, gp.capFps > 0 ? "cap %d fps" : "no cap", gp.capFps);
        _snprintf_s(r[6].c[0], 40, _TRUNCATE, "POOL");
        Gb(a, sizeof(a), gp.poolMB);
        _snprintf_s(r[6].c[1], 40, _TRUNCATE, "%s", a);
        _snprintf_s(r[6].c[2], 40, _TRUNCATE, "fix %s", gp.fixOn ? "on" : "off");
        _snprintf_s(r[6].c[3], 40, _TRUNCATE, "hitches %ld", (long)s_hitchCount);
        _snprintf_s(r[7].c[0], 40, _TRUNCATE, "SHADERS");
        _snprintf_s(r[7].c[1], 40, _TRUNCATE, "%ld new", compiled);
        _snprintf_s(r[7].c[2], 40, _TRUNCATE, "%ld ready", held);
        r[7].c[3][0] = 0;
        if (g_gpApi == 11)
        {   // GLIDEPATH 0.6.2: in DirectX 11 the driver keeps memory and shaders; Glidepath's fixes don't apply
            _snprintf_s(r[6].c[1], 40, _TRUNCATE, "-");
            _snprintf_s(r[6].c[2], 40, _TRUNCATE, "DX11: driver");
            _snprintf_s(r[7].c[1], 40, _TRUNCATE, "by the driver");
            r[7].c[2][0] = 0;
        }
        _snprintf_s(r[8].c[0], 40, _TRUNCATE, "LAST");
        LONG lf = s_lastHitchFrame;
        if (lf < 0) { _snprintf_s(r[8].c[1], 40, _TRUNCATE, "no hitch yet"); }
        else
        {
            double ago = 0;   // seconds since: the frames after it
            for (LONG i = n - 1; i > lf && i > n - RING; --i) ago += s_ft[i & (RING - 1)];
            _snprintf_s(r[8].c[1], 40, _TRUNCATE, "%.0f ms", s_lastHitchMs);
            _snprintf_s(r[8].c[2], 40, _TRUNCATE, n - lf >= RING ? "a while ago" : "%.0f s ago", ago / 1000.0);
            _snprintf_s(r[8].c[3], 40, _TRUNCATE, "%s", CAUSES[s_lastHitchCause % 5]);
        }

        char info[INFO][96] = {};
        _snprintf_s(info[0], 96, _TRUNCATE, "%s", gpu[0] ? gpu : "Graphics card: waiting for the game");
        _snprintf_s(info[1], 96, _TRUNCATE, "%s", cpu);
        const char* hdr = s_bbFmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? " | HDR (scRGB)" : s_bbFmt == DXGI_FORMAT_R10G10B10A2_UNORM ? (s_pqScreen ? " | HDR10" : " | 10-bit") : "";
        _snprintf_s(info[2], 96, _TRUNCATE, "%u x %u | %s | DirectX %d%s", s_bbW, s_bbH, s_fullscreen ? "fullscreen" : "windowed / borderless",
                    g_gpApi == 11 ? 11 : 12, hdr);
        int bOn = 0, bLim = 0, bSaved = 0; double bSec = 0;
        PacingBenchState(&bOn, &bSec, &bLim, &bSaved);
        if (bOn && bLim) _snprintf_s(info[3], 96, _TRUNCATE, "Benchmark running: %.0f of %d s", bSec, bLim);
        else if (bOn) _snprintf_s(info[3], 96, _TRUNCATE, "Benchmark running: %.0f s (the key again ends it)", bSec);
        else if (bSaved) _snprintf_s(info[3], 96, _TRUNCATE, "Benchmark run saved - compare it in Glidepath Manager");
        else _snprintf_s(info[3], 96, _TRUNCATE, "Glidepath %s | %s hides this", gp.version ? gp.version : "", s_key);

        AcquireSRWLockExclusive(&s_textLock);
        memcpy(s_rows, r, sizeof(r));
        memcpy(s_info, info, sizeof(info));
        float top = median * 2.0f;
        // a fixed scale like MSI Afterburner's: 0-50 ms, or 0-100 ms below 40 fps; small swings stay small
        (void)top;
        s_graphTop = median > 25.0f ? 100.0f : 50.0f;
        ReleaseSRWLockExclusive(&s_textLock);
    }
}

// ============================================================================
// Font atlas (drawn once with GDI: the PC's own Segoe UI, greyscale smoothing)
// ============================================================================

struct Glyph { float u0, v0, u1, v1, w, h, adv; };
static Glyph s_glyph[96];          // ' ' .. '~', [95] = the white block for solid shapes
static int s_fontPx = 0, s_lineH = 0, s_atlasW = 0, s_atlasH = 0;
static std::vector<BYTE> s_atlasPixels;

// the font, sized for the picture: 15 px at 1080p, scaled with the height and Size, kept to 10-64 px
// (one place: the per-frame "picture size changed" check must use the same clamp, or it rebuilds every frame)
static int FontPxFor(UINT bbHeight)
{
    int px = (int)(15.0 * (bbHeight ? bbHeight : 1080) / 1080.0 * s_sizePct / 100.0 + 0.5);
    if (px < 10) px = 10; if (px > 64) px = 64;
    return px;
}
static bool BuildAtlas(int px)
{
    HDC dc = CreateCompatibleDC(NULL);
    if (!dc) return false;
    HFONT font = CreateFontA(-px, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, DEFAULT_PITCH, s_font);
    HGDIOBJ oldF = SelectObject(dc, font);
    TEXTMETRICA tm = {}; GetTextMetricsA(dc, &tm);
    int cellW = 0;
    int adv[95];
    for (int i = 0; i < 95; ++i)
    {
        char ch = (char)(32 + i); SIZE s = {};
        GetTextExtentPoint32A(dc, &ch, 1, &s);
        adv[i] = s.cx; if (s.cx > cellW) cellW = s.cx;
    }
    cellW += 6; int cellH = tm.tmHeight + 2;
    const int cols = 16, rows = 6;
    int W = cols * cellW, H = rows * cellH;
    BITMAPINFO bi = {}; bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits = NULL;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp) { SelectObject(dc, oldF); DeleteObject(font); DeleteDC(dc); return false; }
    HGDIOBJ oldB = SelectObject(dc, bmp);
    memset(bits, 0, (size_t)W * H * 4);
    SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255));
    for (int i = 0; i < 95; ++i)
    {
        char ch = (char)(32 + i);
        TextOutA(dc, (i % cols) * cellW + 3, (i / cols) * cellH + 1, &ch, 1);
    }
    GdiFlush();
    s_atlasPixels.assign((size_t)W * H, 0);
    const DWORD* p = (const DWORD*)bits;
    for (int i = 0; i < W * H; ++i) s_atlasPixels[i] = (BYTE)((p[i] >> 8) & 0xFF);   // green channel = coverage
    // the white block: the middle of cell 95, clear of its edges - filtering at the edge of the
    // glyph above it ('o') would otherwise draw a line under every o
    int wx = (95 % cols) * cellW, wy = (95 / cols) * cellH;
    for (int y = wy + 3; y < wy + cellH - 3; ++y) memset(&s_atlasPixels[(size_t)y * W + wx + 3], 255, cellW - 6);
    for (int i = 0; i < 96; ++i)
    {
        Glyph& g = s_glyph[i];
        float x0 = (float)((i % cols) * cellW), y0 = (float)((i / cols) * cellH);
        g.u0 = x0 / W; g.v0 = y0 / H; g.u1 = (x0 + cellW) / W; g.v1 = (y0 + cellH) / H;
        g.w = (float)cellW; g.h = (float)cellH; g.adv = i < 95 ? (float)adv[i] : 0;
    }
    // sample the middle of the white block so filtering never reaches its edge
    s_glyph[95].u0 = s_glyph[95].u1 = (wx + cellW * 0.5f) / W;
    s_glyph[95].v0 = s_glyph[95].v1 = (wy + cellH * 0.5f) / H;
    s_fontPx = px; s_lineH = tm.tmHeight; s_atlasW = W; s_atlasH = H;
    SelectObject(dc, oldB); SelectObject(dc, oldF);
    DeleteObject(bmp); DeleteObject(font); DeleteDC(dc);
    return true;
}

// ============================================================================
// Drawing
// ============================================================================

struct Vtx { float x, y, u, v; UINT32 c; };
static const UINT MAXV = 24000, SLOTS = 4;

static SRWLOCK s_gfxLock = SRWLOCK_INIT;
static ID3D12Device* s_dev;
static ID3D12RootSignature* s_rs;
static struct { DXGI_FORMAT fmt; ID3D12PipelineState* pso; } s_pso[4];
static ID3D12DescriptorHeap *s_rtvHeap, *s_srvHeap;
static UINT s_rtvStep;
static ID3D12CommandAllocator* s_alloc[SLOTS];
static UINT64 s_slotFence[SLOTS];
static ID3D12GraphicsCommandList* s_list;
static ID3D12Fence* s_fence;
static UINT64 s_fenceVal;
static HANDLE s_fenceEvent;
static ID3D12Resource *s_vb, *s_atlas, *s_atlasUpload;
static Vtx* s_vbMap;
static bool s_atlasReady, s_failed;
static UINT s_slot;
static std::vector<Vtx> s_v;

template <class T> static void Rel(T*& p) { if (p) { p->Release(); p = NULL; } }

static void ReleaseAll()
{
    if (s_fence && s_fenceEvent && s_fence->GetCompletedValue() < s_fenceVal)
    {   // nothing of ours may still be in flight
        if (SUCCEEDED(s_fence->SetEventOnCompletion(s_fenceVal, s_fenceEvent))) WaitForSingleObject(s_fenceEvent, 500);
    }
    for (auto& p : s_pso) { Rel(p.pso); p.fmt = DXGI_FORMAT_UNKNOWN; }
    Rel(s_rs); Rel(s_rtvHeap); Rel(s_srvHeap); Rel(s_list); Rel(s_fence);
    for (auto& a : s_alloc) Rel(a);
    if (s_vb && s_vbMap) s_vb->Unmap(0, NULL);
    s_vbMap = NULL;
    Rel(s_vb); Rel(s_atlas); Rel(s_atlasUpload);
    Rel(s_dev);
    s_atlasReady = false; s_fenceVal = 0;
    memset(s_slotFence, 0, sizeof(s_slotFence));
}

// The game lost its device (or is resetting it): let go of everything, so the old device can go.
void OverlayDeviceLost()
{
    AcquireSRWLockExclusive(&s_gfxLock);
    ReleaseAll();
    ReleaseSRWLockExclusive(&s_gfxLock);
    // (Direct3D 11 objects are made again when the game's device changes; Draw11 compares it every frame)
}

static bool Fail(const char* what, HRESULT hr)
{
    OLOG("OVERLAY: %s failed (0x%08lX) - the overlay is off for this session", what, (unsigned long)hr);
    s_failed = true;
    ReleaseAll();
    return false;
}

static bool CreateObjects(ID3D12Device* dev, UINT bbHeight)
{
    s_dev = dev; dev->AddRef();
    HRESULT hr;
    // root signature: 4 constants (b0) and the font texture (t0)
    D3D12_DESCRIPTOR_RANGE range = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 4;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC samp = {};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.MaxLOD = D3D12_FLOAT32_MAX;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd = { 2, params, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
    typedef HRESULT (WINAPI* PFN_SRS)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    auto srs = (PFN_SRS)GetProcAddress(GetModuleHandleA("d3d12.dll"), "D3D12SerializeRootSignature");
    ID3DBlob *blob = NULL, *err = NULL;
    if (!srs) return Fail("finding D3D12SerializeRootSignature", E_NOINTERFACE);
    if (FAILED(hr = srs(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) { Rel(err); return Fail("root signature", hr); }
    hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&s_rs));
    Rel(blob); Rel(err);
    if (FAILED(hr)) return Fail("root signature", hr);

    D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, SLOTS, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
    if (FAILED(hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_rtvHeap)))) return Fail("RTV heap", hr);
    s_rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    if (FAILED(hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_srvHeap)))) return Fail("SRV heap", hr);

    for (UINT i = 0; i < SLOTS; ++i)
        if (FAILED(hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_alloc[i])))) return Fail("command allocator", hr);
    if (FAILED(hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_alloc[0], NULL, IID_PPV_ARGS(&s_list)))) return Fail("command list", hr);
    s_list->Close();
    if (FAILED(hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s_fence)))) return Fail("fence", hr);
    if (!s_fenceEvent) s_fenceEvent = CreateEventA(NULL, FALSE, FALSE, NULL);

    // vertex buffer: CPU-visible, mapped for good, one part per frame in flight
    D3D12_HEAP_PROPERTIES up = { D3D12_HEAP_TYPE_UPLOAD };
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = (UINT64)SLOTS * MAXV * sizeof(Vtx);
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(hr = GpOwnCommitted(dev, &up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, IID_PPV_ARGS(&s_vb))))
        return Fail("vertex buffer", hr);
    D3D12_RANGE none = { 0, 0 };
    if (FAILED(hr = s_vb->Map(0, &none, (void**)&s_vbMap))) return Fail("vertex buffer map", hr);

    // the font, sized for the picture: 15 px at 1080p, scaled with the height and Size
    int px = FontPxFor(bbHeight);
    if (!BuildAtlas(px)) return Fail("font", E_FAIL);
    D3D12_HEAP_PROPERTIES def = { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = s_atlasW; td.Height = s_atlasH;
    td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1;
    if (FAILED(hr = GpOwnCommitted(dev, &def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&s_atlas))))
        return Fail("font texture", hr);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {}; UINT64 total = 0;
    dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, NULL, NULL, &total);
    bd.Width = total;
    if (FAILED(hr = GpOwnCommitted(dev, &up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, IID_PPV_ARGS(&s_atlasUpload))))
        return Fail("font upload", hr);
    BYTE* m = NULL;
    if (FAILED(hr = s_atlasUpload->Map(0, &none, (void**)&m))) return Fail("font upload map", hr);
    for (int y = 0; y < s_atlasH; ++y) memcpy(m + fp.Offset + (size_t)y * fp.Footprint.RowPitch, &s_atlasPixels[(size_t)y * s_atlasW], s_atlasW);
    s_atlasUpload->Unmap(0, NULL);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = DXGI_FORMAT_R8_UNORM; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(s_atlas, &sv, s_srvHeap->GetCPUDescriptorHandleForHeapStart());
    s_atlasReady = false;   // copied on the first frame
    OLOG("OVERLAY: ready (font %d px, atlas %dx%d)", px, s_atlasW, s_atlasH);
    return true;
}

static ID3D12PipelineState* PsoFor(DXGI_FORMAT fmt)
{
    for (auto& p : s_pso) if (p.pso && p.fmt == fmt) return p.pso;
    D3D12_INPUT_ELEMENT_DESC il[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,   0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,   0, 8,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = s_rs;
    d.VS = { g_overlayVS, sizeof(g_overlayVS) };
    d.PS = { g_overlayPS, sizeof(g_overlayPS) };
    D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[0];
    b.BlendEnable = TRUE;
    b.SrcBlend = D3D12_BLEND_SRC_ALPHA; b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA; b.BlendOp = D3D12_BLEND_OP_ADD;
    b.SrcBlendAlpha = D3D12_BLEND_ONE; b.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA; b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b.LogicOp = D3D12_LOGIC_OP_NOOP; b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthEnable = FALSE; d.DepthStencilState.StencilEnable = FALSE;
    d.InputLayout = { il, 3 };
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1; d.RTVFormats[0] = fmt; d.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = GpOwnGraphicsPso(s_dev, &d, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) { OLOG("OVERLAY: no pipeline for back buffer format %d (0x%08lX)", (int)fmt, (unsigned long)hr); return NULL; }
    for (auto& p : s_pso)
        if (!p.pso) { p.pso = pso; p.fmt = fmt; return pso; }
    // all slots taken (a fifth back-buffer format): the last panel may still be drawing with the one we replace
    if (s_fence && s_fenceEvent && s_fence->GetCompletedValue() < s_fenceVal &&
        SUCCEEDED(s_fence->SetEventOnCompletion(s_fenceVal, s_fenceEvent)) && WaitForSingleObject(s_fenceEvent, 500) != WAIT_OBJECT_0)
    { pso->Release(); return NULL; }   // GPU still busy: skip the overlay this frame rather than free a pipeline in use
    Rel(s_pso[3].pso); s_pso[3] = { fmt, pso };
    return pso;
}

// ---- building the panel
static inline UINT32 Rgba(int r, int g, int b, int a) { return (UINT32)r | ((UINT32)g << 8) | ((UINT32)b << 16) | ((UINT32)a << 24); }

static void Quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, UINT32 c)
{
    if (s_v.size() + 6 > MAXV) return;
    Vtx a = { x0, y0, u0, v0, c }, b = { x1, y0, u1, v0, c }, d = { x0, y1, u0, v1, c }, e = { x1, y1, u1, v1, c };
    s_v.push_back(a); s_v.push_back(b); s_v.push_back(d);
    s_v.push_back(b); s_v.push_back(e); s_v.push_back(d);
}
static void Rect(float x0, float y0, float x1, float y1, UINT32 c)
{
    const Glyph& w = s_glyph[95];
    Quad(x0, y0, x1, y1, w.u0, w.v0, w.u0, w.v0, c);
}
static float TextW(const char* s)
{
    float w = 0;
    for (; *s; ++s) { int i = (unsigned char)*s - 32; if (i >= 0 && i < 95) w += s_glyph[i].adv; }
    return w;
}
static void Text(float x, float y, const char* s, UINT32 c)
{
    for (; *s; ++s)
    {
        int i = (unsigned char)*s - 32;
        if (i < 0 || i >= 95) continue;
        const Glyph& g = s_glyph[i];
        float px = floorf(x + 0.5f) - 3, py = floorf(y + 0.5f) - 1;   // whole pixels: the atlas is drawn 1:1
        if (i) Quad(px, py, px + g.w, py + g.h, g.u0, g.v0, g.u1, g.v1, c);
        x += g.adv;
    }
}

// text with a soft shadow one pixel down-right: readable on bright scenes without a heavy font
static void TextS(float x, float y, const char* s, UINT32 c)
{
    float k = s_fontPx / 15.0f, o = k < 1.2f ? 1.0f : floorf(k + 0.5f);
    Text(x + o, y + o, s, Rgba(0, 0, 0, 150));
    Text(x, y, s, c);
}

static void BuildPanel(float W, float H)
{
    s_v.clear();
    float k = s_fontPx / 15.0f;            // 1 at 1080p and Size 100
    float line = s_lineH * 1.12f, pad = 10 * k;
    float colX[4] = { 0, 90 * k, 180 * k, 274 * k };
    float panelW = 392 * k, graphH = 54 * k;
    Row rows[ROWS]; char info[INFO][96]; float top;
    AcquireSRWLockShared(&s_textLock);
    memcpy(rows, s_rows, sizeof(rows)); memcpy(info, s_info, sizeof(info)); top = s_graphTop;
    ReleaseSRWLockShared(&s_textLock);
    for (int i = 0; i < INFO; ++i) { float w = TextW(info[i]) + 2 * pad; if (w > panelW) panelW = w; }
    for (int r = 0; r < ROWS; ++r)
        for (int c = 0; c < 4; ++c) { float w = colX[c] + TextW(rows[r].c[c]) + 2 * pad; if (w > panelW) panelW = w; }
    static float widest = 0; static int widestFor = 0;   // only grows, so the panel doesn't jitter as numbers change
    if (widestFor != s_fontPx) { widestFor = s_fontPx; widest = 0; }
    if (panelW < widest) panelW = widest; else widest = panelW;
    float panelH = pad + ROWS * line + pad * 0.6f + graphH + pad * 0.6f + INFO * line + pad;
    float margin = 16 * k;
    float x = (s_corner == 2 || s_corner == 3) ? W - margin - panelW : margin;
    float y = (s_corner == 1 || s_corner == 2) ? margin : H - margin - panelH;

    Rect(x, y, x + panelW, y + panelH, Rgba(10, 11, 13, 150));
    const UINT32 LABEL = Rgba(150, 156, 166, 255), VALUE = Rgba(236, 238, 241, 255), DIM = Rgba(125, 130, 140, 255);
    float cy = y + pad;
    for (int r = 0; r < ROWS; ++r)
    {
        TextS(x + pad + colX[0], cy, rows[r].c[0], LABEL);
        for (int c = 1; c < 4; ++c) TextS(x + pad + colX[c], cy, rows[r].c[c], VALUE);
        cy += line;
    }
    // the graph: the last frames, newest on the right; hitches in red
    cy += pad * 0.6f;
    float gx0 = x + pad, gx1 = x + panelW - pad, gy0 = cy, gy1 = cy + graphH;
    Rect(gx0, gy0, gx1, gy1, Rgba(255, 255, 255, 14));
    Rect(gx0, gy0, gx1, gy0 + 1, Rgba(255, 255, 255, 30));   // top and bottom edges of the scale
    Rect(gx0, gy1 - 1, gx1, gy1, Rgba(255, 255, 255, 30));
    char scale[16]; _snprintf_s(scale, sizeof(scale), _TRUNCATE, "%.0f ms", top);
    TextS(gx1 - TextW(scale) - 4 * k, gy0 + 2 * k, scale, DIM);
    LONG n = s_frames;
    int count = (int)((gx1 - gx0) / (2 * k)); if (count > 400) count = 400;
    float step = (gx1 - gx0) / (count > 1 ? count - 1 : 1), th = 1.0f;   // one pixel at every resolution, like Afterburner
    float prevY = -1;
    for (int i = 0; i < count; ++i)
    {
        LONG f = n - count + i;
        if (f < 1) continue;
        float ms = s_ft[f & (RING - 1)];
        float yy = gy1 - (ms / top) * (graphH - 2);
        if (yy < gy0 + 1) yy = gy0 + 1;
        float xx = gx0 + i * step;
        if (prevY < 0) { prevY = yy; continue; }
        float a = prevY < yy ? prevY : yy, b = prevY < yy ? yy : prevY;
        bool hitch = s_hitch[f & (RING - 1)] != 0 || s_hitch[(f - 1) & (RING - 1)] != 0;
        (void)hitch;
        // a 1-pixel polyline: across at the previous height, then up or down at this frame
        float px0 = floorf(xx - step), px1 = floorf(xx), ya = floorf(prevY), yb = floorf(yy);
        const UINT32 LINE = Rgba(255, 255, 255, 215);
        Rect(px0, ya, px1 + 1, ya + th, LINE);
        if (yb != ya) Rect(px1, a < b ? floorf(a) : floorf(b), px1 + 1, (a < b ? floorf(b) : floorf(a)) + th, LINE);
        prevY = yy;
    }
    cy = gy1 + pad * 0.6f;
    for (int i = 0; i < INFO; ++i)
    {
        TextS(x + pad, cy, info[i], i == INFO - 1 ? DIM : Rgba(205, 209, 216, 255));
        cy += line;
    }
}

// ============================================================================
// Hooks' side
// ============================================================================

static thread_local ID3D12CommandQueue* t_lastDirect;
void OverlayNoteQueue(ID3D12CommandQueue* q)
{
    if (!s_mode || !q) return;
    if (q == t_lastDirect) return;
    if (q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) t_lastDirect = q;
}

void OverlayOnFrame(double ms, int hitchCause)
{
    if (!s_mode) return;
    LONG i = s_frames;
    s_ft[i & (RING - 1)] = (float)ms;
    s_hitch[i & (RING - 1)] = (BYTE)(hitchCause >= 0 ? 1 + hitchCause : 0);
    if (hitchCause >= 0)
    {
        s_lastHitchMs = (float)ms; s_lastHitchCause = hitchCause;
        s_lastHitchFrame = i;
        InterlockedIncrement(&s_hitchCount);
    }
    InterlockedExchange(&s_frames, i + 1);
}

static const char* Draw11(IDXGISwapChain* sc, ID3D11Device* dev);   // below

void OverlayOnPresent(IDXGISwapChain* sc)
{
    if (!s_mode || s_failed || !sc) return;
    // the key shows and hides it (only while the game's window has focus)
    static bool wasDown = false;
    WORD vk = GpKeyVk(s_key);
    bool focus = GpGameHasFocus();   // no key is read while another window is in front
    bool down = focus && vk && (GetAsyncKeyState(vk) & 0x8000) != 0;
    if (down && !wasDown)
    {
        LONG v = !s_visible;
        InterlockedExchange(&s_visible, v);
        OLOG("OVERLAY: %s (%s)", v ? "shown" : "hidden", s_key);
    }
    wasDown = down || !focus;
    if (!s_visible) return;
    if (!TryAcquireSRWLockExclusive(&s_gfxLock)) return;

    {   // GLIDEPATH 0.6.2: a Direct3D 11 swap chain hands out the game's device
        ID3D11Device* d11 = NULL;
        if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&d11))) && d11)
        {
            static const char* last11 = "";
            static int changes11 = 0;
            const char* w = Draw11(sc, d11);
            d11->Release();
            if (strcmp(w, last11) && changes11++ < 12) OLOG("OVERLAY: %s%s", strcmp(w, "drawing") ? "frame skipped: " : "", w);
            last11 = w;
            ReleaseSRWLockExclusive(&s_gfxLock);
            return;
        }
    }
    IDXGISwapChain3* sc3 = NULL;
    ID3D12CommandQueue* q = NULL;
    ID3D12Device* dev = NULL;
    ID3D12Resource* bb = NULL;
    static int how = -1;
    static const char DRAWN[] = "drawing";
    static const char* lastWhy = "";
    const char* why = DRAWN;
    do
    {
        why = "not a DXGI 1.4 swap chain";
        if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) break;
        // the queue the swap chain presents on: Direct3D 12 swap chains hand it out as their "device";
        // else the last graphics queue this thread submitted to
        int found = 0;
        if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&q))) && q) found = 1;
        else if ((q = t_lastDirect) != NULL) { q->AddRef(); found = 2; }
        why = "no graphics queue seen yet";
        if (!q) break;
        if (found != how)
        {
            how = found;
            OLOG("OVERLAY: drawing on %s", found == 1 ? "the swap chain's queue" : "the last graphics queue used before Present");
        }
        why = "the queue's device";
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) break;
        DXGI_SWAP_CHAIN_DESC1 d = {};
        why = "no picture size (minimised?)";
        if (FAILED(sc3->GetDesc1(&d)) || !d.Width || !d.Height) break;
        static UINT checks = 0;
        if (checks++ % 120 == 0) CheckScreen(sc);
        s_bbW = d.Width; s_bbH = d.Height; s_bbFmt = d.Format;
        why = "setting up its graphics objects failed";
        if (dev != s_dev) { ReleaseAll(); if (!CreateObjects(dev, d.Height)) break; }
        // a much bigger or smaller picture: rebuild the font for it
        int want = FontPxFor(d.Height);
        if (abs(want - s_fontPx) > s_fontPx / 4) { ReleaseAll(); if (!CreateObjects(dev, d.Height)) break; }
        if (!s_luidSet) { s_luid = dev->GetAdapterLuid(); InterlockedExchange(&s_luidSet, 1); }
        ID3D12PipelineState* pso = PsoFor(d.Format);
        why = "no pipeline for the back buffer's format";
        if (!pso) break;

        // a part of ours still in use by the GPU: skip this frame rather than wait
        UINT slot = s_slot % SLOTS;
        why = "the GPU is still busy with an earlier panel";
        if (s_fence->GetCompletedValue() < s_slotFence[slot]) break;
        why = "the back buffer";
        if (FAILED(sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb)))) break;
        why = "command list";

        BuildPanel((float)d.Width, (float)d.Height);
        memcpy(s_vbMap + (size_t)slot * MAXV, s_v.data(), s_v.size() * sizeof(Vtx));

        HRESULT hr = s_alloc[slot]->Reset();
        if (SUCCEEDED(hr)) hr = s_list->Reset(s_alloc[slot], pso);
        if (FAILED(hr)) { Fail("command list reset", hr); break; }
        if (!s_atlasReady)
        {
            D3D12_RESOURCE_DESC td = s_atlas->GetDesc();
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
            dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, NULL, NULL, NULL);
            D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
            dst.pResource = s_atlas; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
            src.pResource = s_atlasUpload; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp;
            s_list->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
            D3D12_RESOURCE_BARRIER tb = {};
            tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; tb.Transition.pResource = s_atlas;
            tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; tb.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            s_list->ResourceBarrier(1, &tb);
            s_atlasReady = true;
        }
        D3D12_RESOURCE_BARRIER br = {};
        br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; br.Transition.pResource = bb;
        br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        br.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT; br.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        s_list->ResourceBarrier(1, &br);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = s_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += (SIZE_T)slot * s_rtvStep;
        dev->CreateRenderTargetView(bb, NULL, rtv);
        s_list->OMSetRenderTargets(1, &rtv, FALSE, NULL);
        D3D12_VIEWPORT vp = { 0, 0, (float)d.Width, (float)d.Height, 0, 1 };
        D3D12_RECT sr = { 0, 0, (LONG)d.Width, (LONG)d.Height };
        s_list->RSSetViewports(1, &vp); s_list->RSSetScissorRects(1, &sr);
        s_list->SetGraphicsRootSignature(s_rs);
        s_list->SetDescriptorHeaps(1, &s_srvHeap);
        float consts[4] = { 2.0f / d.Width, 2.0f / d.Height, OverlayBright(d.Format), 0 };
        s_list->SetGraphicsRoot32BitConstants(0, 4, consts, 0);
        s_list->SetGraphicsRootDescriptorTable(1, s_srvHeap->GetGPUDescriptorHandleForHeapStart());
        D3D12_VERTEX_BUFFER_VIEW vbv = { s_vb->GetGPUVirtualAddress() + (UINT64)slot * MAXV * sizeof(Vtx), (UINT)(s_v.size() * sizeof(Vtx)), sizeof(Vtx) };
        s_list->IASetVertexBuffers(0, 1, &vbv);
        s_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        if (!s_v.empty()) s_list->DrawInstanced((UINT)s_v.size(), 1, 0, 0);
        br.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; br.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        s_list->ResourceBarrier(1, &br);
        if (FAILED(hr = s_list->Close())) { Fail("command list", hr); break; }
        ID3D12CommandList* lists[] = { s_list };
        q->ExecuteCommandLists(1, lists);
        q->Signal(s_fence, ++s_fenceVal);
        s_slotFence[slot] = s_fenceVal;
        ++s_slot;
        why = DRAWN;
    } while (0);
    if (why != lastWhy)
    {
        lastWhy = why;
        static int changes = 0;
        if (changes++ < 12) OLOG("OVERLAY: %s%s", why == DRAWN ? "" : "frame skipped: ", why);
    }
    Rel(bb); Rel(dev); Rel(q); Rel(sc3);
    ReleaseSRWLockExclusive(&s_gfxLock);
}

// ============================================================================
// GLIDEPATH 0.6.2: Direct3D 11. Drawn on the game's immediate context inside a
// context state of our own (ID3D11DeviceContext1::SwapDeviceContextState):
// the game's whole pipeline state is put aside and comes back as it was.
// ============================================================================
static ID3D11Device* s11_dev;
static ID3DDeviceContextState* s11_state;
static ID3D11VertexShader* s11_vs;
static ID3D11PixelShader* s11_ps;
static ID3D11InputLayout* s11_il;
static ID3D11Buffer *s11_vb, *s11_cb;
static ID3D11Texture2D* s11_atlas;
static ID3D11ShaderResourceView* s11_srv;
static ID3D11SamplerState* s11_samp;
static ID3D11BlendState* s11_blend;
static ID3D11RasterizerState* s11_rs;
static ID3D11DepthStencilState* s11_ds;

static void Release11()
{
    Rel(s11_ds); Rel(s11_rs); Rel(s11_blend); Rel(s11_samp); Rel(s11_srv); Rel(s11_atlas);
    Rel(s11_cb); Rel(s11_vb); Rel(s11_il); Rel(s11_ps); Rel(s11_vs); Rel(s11_state); Rel(s11_dev);
}

static bool Fail11(const char* what, HRESULT hr)
{
    OLOG("OVERLAY: %s failed (0x%08lX) - the overlay is off for this session", what, (unsigned long)hr);
    s_failed = true;
    Release11();
    return false;
}

static bool Create11(ID3D11Device* dev, UINT bbHeight)
{
    s11_dev = dev; dev->AddRef();
    HRESULT hr;
    ID3D11Device1* d1 = NULL;
    if (FAILED(hr = dev->QueryInterface(IID_PPV_ARGS(&d1)))) return Fail11("Direct3D 11.1 (ID3D11Device1)", hr);
    D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
    UINT csFlags = (dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
    hr = d1->CreateDeviceContextState(csFlags, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), NULL, &s11_state);
    d1->Release();
    if (FAILED(hr)) return Fail11("context state", hr);
    if (FAILED(hr = dev->CreateVertexShader(g_overlayVS, sizeof(g_overlayVS), NULL, &s11_vs))) return Fail11("vertex shader (feature level 11 needed)", hr);
    if (FAILED(hr = dev->CreatePixelShader(g_overlayPS, sizeof(g_overlayPS), NULL, &s11_ps))) return Fail11("pixel shader", hr);
    D3D11_INPUT_ELEMENT_DESC il[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,   0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,   0, 8,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    if (FAILED(hr = dev->CreateInputLayout(il, 3, g_overlayVS, sizeof(g_overlayVS), &s11_il))) return Fail11("input layout", hr);
    D3D11_BUFFER_DESC bd = { (UINT)(MAXV * sizeof(Vtx)), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
    if (FAILED(hr = dev->CreateBuffer(&bd, NULL, &s11_vb))) return Fail11("vertex buffer", hr);
    D3D11_BUFFER_DESC cd = { 16, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
    if (FAILED(hr = dev->CreateBuffer(&cd, NULL, &s11_cb))) return Fail11("constant buffer", hr);
    int px = FontPxFor(bbHeight);
    if (!BuildAtlas(px)) return Fail11("font", E_FAIL);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = s_atlasW; td.Height = s_atlasH; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = { s_atlasPixels.data(), (UINT)s_atlasW, 0 };
    if (FAILED(hr = dev->CreateTexture2D(&td, &init, &s11_atlas))) return Fail11("font texture", hr);
    if (FAILED(hr = dev->CreateShaderResourceView(s11_atlas, NULL, &s11_srv))) return Fail11("font view", hr);
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(hr = dev->CreateSamplerState(&sd, &s11_samp))) return Fail11("sampler", hr);
    D3D11_BLEND_DESC bl = {};
    D3D11_RENDER_TARGET_BLEND_DESC& b = bl.RenderTarget[0];
    b.BlendEnable = TRUE;
    b.SrcBlend = D3D11_BLEND_SRC_ALPHA; b.DestBlend = D3D11_BLEND_INV_SRC_ALPHA; b.BlendOp = D3D11_BLEND_OP_ADD;
    b.SrcBlendAlpha = D3D11_BLEND_ONE; b.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    b.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(hr = dev->CreateBlendState(&bl, &s11_blend))) return Fail11("blend state", hr);
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
    if (FAILED(hr = dev->CreateRasterizerState(&rd, &s11_rs))) return Fail11("rasterizer state", hr);
    D3D11_DEPTH_STENCIL_DESC dd = {};
    dd.DepthEnable = FALSE; dd.StencilEnable = FALSE;
    if (FAILED(hr = dev->CreateDepthStencilState(&dd, &s11_ds))) return Fail11("depth state", hr);
    OLOG("OVERLAY: ready for Direct3D 11 (font %d px, atlas %dx%d)", px, s_atlasW, s_atlasH);
    return true;
}

// Returns what happened this frame, for the log.
static const char* Draw11(IDXGISwapChain* sc, ID3D11Device* dev)
{
    DXGI_SWAP_CHAIN_DESC d = {};
    if (FAILED(sc->GetDesc(&d)) || !d.BufferDesc.Width || !d.BufferDesc.Height) return "no picture size (minimised?)";
    static UINT checks = 0;
    if (checks++ % 120 == 0) CheckScreen(sc);
    UINT W = d.BufferDesc.Width, H = d.BufferDesc.Height;
    s_bbW = W; s_bbH = H; s_bbFmt = d.BufferDesc.Format;
    if (dev != s11_dev) { Release11(); if (!Create11(dev, H)) return "setting up its graphics objects failed"; }
    int want = FontPxFor(H);
    if (abs(want - s_fontPx) > s_fontPx / 4) { Release11(); if (!Create11(dev, H)) return "setting up its graphics objects failed"; }
    if (!s_luidSet)
    {
        IDXGIDevice* xd = NULL; IDXGIAdapter* ad = NULL; DXGI_ADAPTER_DESC ade = {};
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&xd))) && SUCCEEDED(xd->GetAdapter(&ad)) && SUCCEEDED(ad->GetDesc(&ade)))
        { s_luid = ade.AdapterLuid; InterlockedExchange(&s_luidSet, 1); }
        Rel(ad); Rel(xd);
    }
    ID3D11Texture2D* bb = NULL;
    if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return "the back buffer";
    ID3D11RenderTargetView* rtv = NULL;
    HRESULT hr = dev->CreateRenderTargetView(bb, NULL, &rtv);
    bb->Release();
    if (FAILED(hr) || !rtv) return "a view of the back buffer";
    ID3D11DeviceContext* ctx = NULL;
    dev->GetImmediateContext(&ctx);
    ID3D11DeviceContext1* c1 = NULL;
    if (!ctx || FAILED(ctx->QueryInterface(IID_PPV_ARGS(&c1)))) { Rel(ctx); rtv->Release(); return "the immediate context"; }
    ctx->Release();

    BuildPanel((float)W, (float)H);
    ID3DDeviceContextState* prev = NULL;
    c1->SwapDeviceContextState(s11_state, &prev);   // the game's state, put aside
    D3D11_MAPPED_SUBRESOURCE m = {};
    const char* why = "drawing";
    if (SUCCEEDED(c1->Map(s11_vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        memcpy(m.pData, s_v.data(), s_v.size() * sizeof(Vtx));
        c1->Unmap(s11_vb, 0);
        if (SUCCEEDED(c1->Map(s11_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        {
            float consts[4] = { 2.0f / W, 2.0f / H, OverlayBright(d.BufferDesc.Format), 0 };
            memcpy(m.pData, consts, sizeof(consts));
            c1->Unmap(s11_cb, 0);
        }
        UINT stride = sizeof(Vtx), off = 0;
        c1->IASetInputLayout(s11_il);
        c1->IASetVertexBuffers(0, 1, &s11_vb, &stride, &off);
        c1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c1->VSSetShader(s11_vs, NULL, 0);
        c1->VSSetConstantBuffers(0, 1, &s11_cb);
        c1->PSSetShader(s11_ps, NULL, 0);
        c1->PSSetConstantBuffers(0, 1, &s11_cb);
        c1->PSSetShaderResources(0, 1, &s11_srv);
        c1->PSSetSamplers(0, 1, &s11_samp);
        float bf[4] = { 0, 0, 0, 0 };
        c1->OMSetBlendState(s11_blend, bf, 0xFFFFFFFF);
        c1->OMSetDepthStencilState(s11_ds, 0);
        c1->RSSetState(s11_rs);
        D3D11_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0, 1 };
        c1->RSSetViewports(1, &vp);
        c1->OMSetRenderTargets(1, &rtv, NULL);
        if (!s_v.empty()) c1->Draw((UINT)s_v.size(), 0);
        ID3D11RenderTargetView* none = NULL;
        c1->OMSetRenderTargets(1, &none, NULL);   // our state object doesn't keep the game's back buffer alive
    }
    else why = "the vertex buffer";
    c1->SwapDeviceContextState(prev, NULL);           // and the game's state back
    Rel(prev);
    c1->Release();
    rtv->Release();
    return why;
}

void OverlayInit(const char* ini)
{
    s_mode = GetPrivateProfileIntA("Overlay", "Overlay", 0, ini);
    if (s_mode < 0 || s_mode > 2) s_mode = 0;
    if (!s_mode) return;
    GetPrivateProfileStringA("Overlay", "Key", "F10", s_key, sizeof(s_key), ini);
    GetPrivateProfileStringA("Overlay", "Font", "Arial", s_font, sizeof(s_font), ini);
    if (!s_font[0]) strcpy_s(s_font, "Arial");
    char pos[32] = "";
    GetPrivateProfileStringA("Overlay", "Position", "bottom-left", pos, sizeof(pos), ini);
    s_corner = !_stricmp(pos, "top-left") ? 1 : !_stricmp(pos, "top-right") ? 2 : !_stricmp(pos, "bottom-right") ? 3 : 0;
    static const char* const CORNER[] = { "bottom left", "top left", "top right", "bottom right" };
    s_sizePct = GetPrivateProfileIntA("Overlay", "Size", 100, ini);
    if (s_sizePct < 50) s_sizePct = 50; if (s_sizePct > 300) s_sizePct = 300;
    InterlockedExchange(&s_visible, s_mode == 1 ? 1 : 0);
    for (int r = 0; r < ROWS; ++r) for (int c = 0; c < 4; ++c) s_rows[r].c[c][0] = 0;
    OLOG("OVERLAY: on, %s at the start (%s shows and hides it) | %s | size %d%%",
         s_mode == 1 ? "shown" : "hidden", s_key[0] ? s_key : "no key", CORNER[s_corner], s_sizePct);
    HANDLE t = CreateThread(NULL, 0, StatsThread, NULL, 0, NULL);
    if (t) { SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(t); }
}
