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
//
//  [Fix] KeepWidgets = class, class (0.7.5): menus the game throws away on
//  close and builds again on every open (Stellar Blade's WB_GameMenu_Master_C,
//  ~76 ms to build each time). The first one built is kept (rooted, so the
//  garbage collector leaves it) and handed back at the next CreateWidget of
//  that class - only when it is alive, not on screen, and asked for with the
//  same owner, world and player, and no name. Adding it to the screen still
//  runs the game's own Construct, so the menu is set up as on every open.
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
bool PreloadObjectsReady();
bool PreloadObjectName(void* obj, wchar_t* out, int cap);
bool PreloadSetRoot(void* obj, bool on);
bool PreloadObjectAlive(void* obj);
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
static bool s_logOn;

// ---- [Fix] KeepWidgets (0.7.5)
struct Kept { void* cls; void* widget; void* outer; void* world; void* player; double builtMs; int handed; };
static wchar_t s_keepNames[16][96];
static int s_keepN;
static Kept s_kept[16];                 // game thread only
static volatile LONG s_objectsOk;       // 1 once the object table is found (keeping needs it)
static int s_fullScreenOff;             // UUserWidget::FullScreenWidget (TWeakPtr): object at +0, controller at +8

static bool WantKept(void* cls)
{
    wchar_t n[96];
    if (!cls || !PreloadObjectName(cls, n, 96)) return false;
    for (int i = 0; i < s_keepN; ++i) if (!_wcsicmp(n, s_keepNames[i])) return true;
    return false;
}
// on screen = AddToScreen's own test: FullScreenWidget points at a live Slate widget
static bool OnScreen(void* w)
{
    if (!s_fullScreenOff) return true;   // can't tell: never hand back
    __try
    {
        void* obj = *(void**)((BYTE*)w + s_fullScreenOff);
        BYTE* ctrl = *(BYTE**)((BYTE*)w + s_fullScreenOff + 8);
        return obj && ctrl && *(volatile LONG*)(ctrl + 8) > 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return true; }
}

static double NowMs() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (t.QuadPart - GpQpc0()) * 1000.0 / s_freq; }

static void Describe(void* obj, char* out, int cap)
{
    if (!obj) { strcpy_s(out, cap, "(none)"); return; }
    if (!s_names || !PreloadDescribeObject(obj, out, cap)) sprintf_s(out, cap, "%p", obj);
}

static void* __fastcall Create(void* outer, void* cls, UINT64 name, void* world, void* localPlayer)
{
    Kept* keep = NULL;
    if (s_keepN && s_objectsOk && t_depth == 0 && (UINT32)name == 0 && WantKept(cls))
    {
        for (int i = 0; i < 16 && !keep; ++i) if (s_kept[i].cls == cls) keep = &s_kept[i];
        if (keep && keep->widget)
        {
            void* w = keep->widget;
            bool alive = PreloadObjectAlive(w);
            bool same = keep->outer == outer && keep->world == world && keep->player == localPlayer;
            if (alive && same && !OnScreen(w))
            {
                ++keep->handed;
                if (InterlockedIncrement(&s_lines) <= 4000)
                {
                    char wd[256]; Describe(w, wd, sizeof(wd));
                    s_log("WIDGET: kept %s handed back (open %d; building it took %.1f ms)", wd, keep->handed + 1, keep->builtMs);
                }
                return w;
            }
            if (alive && same) { s_log("WIDGET: kept widget is still on screen - a new one is built"); keep = NULL; }
            else
            {
                // another world or player (a map change, a new game): let the old one go, keep the new one
                if (alive) PreloadSetRoot(w, false);
                s_log("WIDGET: kept widget let go (%s) - the next one built is kept", !alive ? "the game destroyed it" : "another world or player");
                keep->widget = NULL;
            }
        }
        if (!keep)
            for (int i = 0; i < 16 && !keep; ++i) if (!s_kept[i].cls) keep = &s_kept[i];
    }
    int depth = t_depth++;
    double t0 = NowMs();
    void* w = s_create(outer, cls, name, world, localPlayer);
    double t1 = NowMs();
    --t_depth;
    double ms = t1 - t0;
    if (keep && w && PreloadSetRoot(w, true))
    {
        *keep = { cls, w, outer, world, localPlayer, ms, 0 };
        char wd[256]; Describe(w, wd, sizeof(wd));
        s_log("WIDGET: keeping %s (built in %.1f ms) - handed back on the next open", wd, ms);
    }
    if (s_logOn && (depth == 0 || ms >= s_minMs) && InterlockedIncrement(&s_lines) <= 4000)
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
    if (s_logOn && InterlockedIncrement(&s_lines) <= 4000)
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
    if (PreloadNamesReady()) { InterlockedExchange(&s_names, 1); if (s_logOn) s_log("WIDGET: engine names found - widgets are logged by name"); }
    else s_log("WIDGET: the engine's name table wasn't found - widgets are logged by address%s", s_keepN ? "; KeepWidgets off" : "");
    if (s_keepN && s_names)
    {
        if (PreloadObjectsReady() && s_fullScreenOff) { InterlockedExchange(&s_objectsOk, 1); s_log("WIDGET: KeepWidgets on - %d class(es) kept after their first build", s_keepN); }
        else s_log("WIDGET: KeepWidgets off - %s", s_fullScreenOff ? "the engine's object table wasn't found" : "AddToScreen's on-screen test wasn't recognised");
    }
    return 0;
}

// AddToScreen starts with "already on screen?": mov rcx,[rcx+X] (FullScreenWidget's reference controller) then
// lock cmpxchg [rcx+8] (its shared count). The weak pointer's object is at X-8.
static int FindFullScreenOff(const BYTE* f)
{
    __try
    {
        for (int i = 0; i < 0x80; ++i)
            if (f[i] == 0x48 && f[i + 1] == 0x8B && f[i + 2] == 0x89)
            {
                int x = *(const INT32*)(f + i + 3);
                for (int j = i + 7; j < i + 7 + 24; ++j)
                    if (f[j] == 0xF0 && ((f[j + 1] == 0x0F && f[j + 2] == 0xB1 && f[j + 4] == 0x08) ||
                                         ((f[j + 1] & 0xF0) == 0x40 && f[j + 2] == 0x0F && f[j + 3] == 0xB1 && f[j + 5] == 0x08)))
                        return x >= 0x100 && x <= 0x1000 ? x - 8 : 0;
            }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return 0;
}

void WidgetLogInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    s_logOn = GetPrivateProfileIntA("Diagnostics", "WidgetLog", 0, ini) != 0;
    char keep[1024] = "";
    GetPrivateProfileStringA("Fix", "KeepWidgets", "", keep, sizeof(keep), ini);
    char* ctx = NULL;
    for (char* t = strtok_s(keep, ",; ", &ctx); t && s_keepN < 16; t = strtok_s(NULL, ",; ", &ctx))
        if (*t && strcmp(t, "0")) MultiByteToWideChar(CP_UTF8, 0, t, -1, s_keepNames[s_keepN++], 96);
    if (!s_logOn && !s_keepN) return;
    s_log = log;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = (double)f.QuadPart;
    s_minMs = GetPrivateProfileIntA("Diagnostics", "WidgetLogMinUs", 500, ini) / 1000.0;
    BYTE* create = ByWideText(L"Unable to create the widget {0}, no outer provided.");
    BYTE* add = ByWideText(L"WidgetAlreadyOnScreen");
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    bool okC = create && hook(create, (void*)Create, (void**)&s_create);
    if (add) s_fullScreenOff = FindFullScreenOff(add);
    bool okA = add && hook(add, (void*)AddToScreen, (void**)&s_add);
    log("WIDGET: %s - CreateWidget %s (exe+0x%llX), AddToScreen %s (exe+0x%llX); widgets taking %.1f ms or more are listed; on-screen test at +0x%X",
        s_logOn && s_keepN ? "WidgetLog and KeepWidgets" : s_logOn ? "WidgetLog on" : "KeepWidgets", okC ? "hooked" : create ? "hook FAILED" : "not found", create ? (unsigned long long)(create - base) : 0ull,
        okA ? "hooked" : add ? "hook FAILED" : "not found", add ? (unsigned long long)(add - base) : 0ull, s_minMs, s_fullScreenOff);
    if (okC || okA)
    {
        HANDLE t = CreateThread(NULL, 0, NamesThread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
}
