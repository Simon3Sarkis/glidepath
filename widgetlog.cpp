// ============================================================================
//  widgetlog.cpp - GLIDEPATH 0.7.5: [Diagnostics] WidgetLog
// ----------------------------------------------------------------------------
//  Stellar Blade's menu takes ~215 ms to open, every time: the game thread
//  builds the menu's widgets from scratch (CreateWidget, the widget tree,
//  then the Slate widgets when it goes on screen). Before anything is kept
//  and reused, this log says which widgets the game creates when, how long
//  each took (including the widgets created inside it) and what goes on
//  screen - with the hitch log's clock, so a menu hitch lines up with them.
//
//  Hooks, found by the text each one uses:
//   UUserWidget::CreateInstanceInternal(Outer, Class, Name, World, LocalPlayer)
//       "Unable to create the widget {0}, no outer provided."
//   UUserWidget::AddToScreen(LocalPlayer, ZOrder)          "WidgetAlreadyOnScreen"
//  Engine names come from the name table (preload.cpp, PreloadNamesReady).
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
typedef void* (__fastcall* PFN_Create)(void* outer, void* cls, UINT64 name, void* world, void* localPlayer);
typedef void (__fastcall* PFN_AddToScreen)(void* self, void* localPlayer, int zOrder);

bool PreloadNamesReady();                                   // preload.cpp
bool PreloadDescribeObject(void* obj, char* out, int cap);
LONG GpSubmits();                                           // glidepath.cpp
LONGLONG GpQpc0();

static PFN_Log s_log;
static PFN_Create s_create;
static PFN_AddToScreen s_add;
static double s_freq = 1;
static volatile LONG s_names;           // 1 once the name table is found
static volatile LONG s_lines;
static int __declspec(thread) t_depth;
static double s_minMs = 0.5;

static double NowMs() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (t.QuadPart - GpQpc0()) * 1000.0 / s_freq; }

static void Describe(void* obj, char* out, int cap)
{
    if (!obj) { strcpy_s(out, cap, "(none)"); return; }
    if (!s_names || !PreloadDescribeObject(obj, out, cap)) sprintf_s(out, cap, "%p", obj);
}

static void* __fastcall Create(void* outer, void* cls, UINT64 name, void* world, void* localPlayer)
{
    int depth = t_depth++;
    double t0 = NowMs();
    void* w = s_create(outer, cls, name, world, localPlayer);
    double t1 = NowMs();
    --t_depth;
    double ms = t1 - t0;
    if ((depth == 0 || ms >= s_minMs) && InterlockedIncrement(&s_lines) <= 4000)
    {
        char wd[256], od[256];
        Describe(w, wd, sizeof(wd));
        Describe(outer, od, sizeof(od));
        s_log("WIDGET: %*screate %s | outer %s | %.2f ms | ended at %.1f ms", depth * 2, "", wd, od, ms, t1);
    }
    return w;
}

static void __fastcall AddToScreen(void* self, void* localPlayer, int zOrder)
{
    double t0 = NowMs();
    s_add(self, localPlayer, zOrder);
    double t1 = NowMs();
    if (InterlockedIncrement(&s_lines) <= 4000)
    {
        char wd[256];
        Describe(self, wd, sizeof(wd));
        s_log("WIDGET: on screen %s (z %d) | %.2f ms | ended at %.1f ms", wd, zOrder, t1 - t0, t1);
    }
}

// ---------------------------------------------------------------- finding them
static BYTE* FuncStart(BYTE* addr)
{
    DWORD64 ib = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)addr, &ib, NULL);
    for (int guard = 0; rf && guard < 32; ++guard)
    {
        if (rf->UnwindData & 1) { rf = (PRUNTIME_FUNCTION)((BYTE*)ib + (rf->UnwindData & ~1u)); continue; }
        BYTE* ui = (BYTE*)ib + rf->UnwindData;
        if (!((ui[0] >> 3) & 0x4)) break;   // not chained: the primary entry
        int slots = (ui[2] + 1) & ~1;
        rf = (PRUNTIME_FUNCTION)(ui + 4 + slots * 2);
    }
    return rf ? (BYTE*)ib + rf->BeginAddress : NULL;
}

// the one function that loads this wide text (lea r64, [rip+disp32]); NULL if none or several
static BYTE* ByWideText(const wchar_t* text)
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    size_t nb = (wcslen(text) + 1) * 2;
    BYTE* str = NULL;
    for (int i = 0; i < nt->FileHeader.NumberOfSections && !str; ++i)
    {
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        BYTE* p = base + sec[i].VirtualAddress; size_t n = sec[i].Misc.VirtualSize;
        for (size_t k = 2; k + nb <= n; k += 2)
            if (p[k] == (BYTE)text[0] && p[k - 2] == 0 && p[k - 1] == 0 && memcmp(p + k, text, nb) == 0) { str = p + k; break; }
    }
    if (!str) return NULL;
    BYTE* found = NULL; int fns = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    {
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        BYTE* p = base + sec[i].VirtualAddress; size_t n = sec[i].Misc.VirtualSize;
        for (size_t k = 0; k + 7 <= n; ++k)
        {
            if ((p[k] != 0x48 && p[k] != 0x4C) || p[k + 1] != 0x8D || (p[k + 2] & 0xC7) != 0x05) continue;
            if (p + k + 7 + *(const INT32*)(p + k + 3) != str) continue;
            BYTE* f = FuncStart(p + k);
            if (f && f != found) { found = f; ++fns; }
        }
    }
    return fns == 1 ? found : NULL;
}

static DWORD WINAPI NamesThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (int waited = 0; GpSubmits() < 200 && waited < 300000; waited += 100) Sleep(100);
    if (PreloadNamesReady()) { InterlockedExchange(&s_names, 1); s_log("WIDGET: engine names found - widgets are logged by name"); }
    else s_log("WIDGET: the engine's name table wasn't found - widgets are logged by address");
    return 0;
}

void WidgetLogInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    if (!GetPrivateProfileIntA("Diagnostics", "WidgetLog", 0, ini)) return;
    s_log = log;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = (double)f.QuadPart;
    s_minMs = GetPrivateProfileIntA("Diagnostics", "WidgetLogMinUs", 500, ini) / 1000.0;
    BYTE* create = ByWideText(L"Unable to create the widget {0}, no outer provided.");
    BYTE* add = ByWideText(L"WidgetAlreadyOnScreen");
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    bool okC = create && hook(create, (void*)Create, (void**)&s_create);
    bool okA = add && hook(add, (void*)AddToScreen, (void**)&s_add);
    log("WIDGET: WidgetLog on - CreateWidget %s (exe+0x%llX), AddToScreen %s (exe+0x%llX); widgets taking %.1f ms or more are listed",
        okC ? "hooked" : create ? "hook FAILED" : "not found", create ? (unsigned long long)(create - base) : 0ull,
        okA ? "hooked" : add ? "hook FAILED" : "not found", add ? (unsigned long long)(add - base) : 0ull, s_minMs);
    if (okC || okA)
    {
        HANDLE t = CreateThread(NULL, 0, NamesThread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
}
