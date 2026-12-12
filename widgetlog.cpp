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
//
//  [Fix] PrebuildWidgets = class, class  +  PrebuildWidgetsWith = class (0.7.7):
//  screens the game builds the first time they open and keeps after that
//  (S.T.A.L.K.E.R. 2's bag W_Inventory_C, 38 ms, and PDA W_PDABookView_C,
//  45 ms, on every launch). When the game builds the PrebuildWidgetsWith
//  widget (its HUD, during the loading screen) each listed screen is built
//  right after it with the same owner, world and player, and made ready for
//  the screen (UWidget::TakeWidget: the Slate widgets, and the game's own
//  Construct). The game's first CreateWidget of that class gets it back, and
//  showing it no longer builds anything. TakeWidget_Private is found in
//  UUserWidget::RebuildWidget ("SSpacer", UMG/Private/UserWidget.cpp).
//  A screen whose class isn't loaded yet then (S.T.A.L.K.E.R. 2 loads both
//  from disk when the key is pressed) is loaded with StaticLoadObject ("Failed
//  to find object '{ClassName} ..."), from the package the game built it from
//  last time: noted in glidepath_prebuild.txt next to the DLL on the first
//  launch, [Paths] class = package.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

bool DiagnoseOn(const char* ini);   // GLIDEPATH 0.7.7: diagnose.cpp ([Diagnostics] Diagnose turns this on too)
void DiagScreenBuilt(double t0, double t1, const char* cls);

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

// ---- [Fix] PrebuildWidgets (0.7.7)
typedef void* (__fastcall* PFN_TakeWidget)(void* self, void* ret, void* construct);   // UWidget::TakeWidget_Private
struct SlateRef { void* obj; BYTE* ctrl; };   // a TSharedRef<SWidget>: shared count at ctrl+8, weak count at ctrl+0xC
struct Pre { wchar_t name[96]; void* cls; void* widget; void* outer; void* world; void* player; SlateRef slate; double buildMs, readyMs; int state; bool pastLoad; };
enum { PRE_NONE, PRE_READY, PRE_HANDED };   // READY: ours, rooted, waiting; HANDED: the game's now (slate held until it takes it)
static Pre s_pre[16];                   // game thread only
static int s_preN;
static wchar_t s_preWith[96];
static volatile LONG s_preOk;           // 1 once names and the object table are found
static PFN_TakeWidget s_take;
static void* s_takeThunk;               // the engine's own "wrap in SObjectWidget" construct method (from RebuildWidget)
static int __declspec(thread) t_takeDepth;
static BYTE s_takeDummy[8];
static bool s_clsByRef;                // 0.7.7: CreateInstanceInternal gets a pointer to the class (UE5)
int PreloadFindClasses(const wchar_t* const* names, int n, void** out);   // preload.cpp
void PreloadWatchPackages(const wchar_t* const* names, int n);
// set when the PrebuildWidgetsWith widget was built and some class wasn't loaded yet: tried again every 250 ms
// until the loading screen ends (WidgetFrame, from the loader's per-frame call)
static void* s_retryOuter; static void* s_retryWorld; static void* s_retryPlayer; static void* s_retryWClass;
typedef void* (__fastcall* PFN_LoadObject)(void* cls, void* outer, const wchar_t* name, const wchar_t* file, UINT32 flags,
                                          void* sandbox, bool reconcile, void* instancing);   // StaticLoadObject
static PFN_LoadObject s_loadObject;
static wchar_t s_preFile[MAX_PATH];     // glidepath_prebuild.txt
static bool s_retry;
static double s_retryLast;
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

static bool ClassIs(void* cls, const wchar_t* name)
{
    wchar_t n[96];
    return name[0] && cls && PreloadObjectName(cls, n, 96) && !_wcsicmp(n, name);
}
// the engine's release of a TSharedRef (as UUserWidget::RebuildWidget does it): DestroyObject, then delete. Game thread.
static void ReleaseRef(SlateRef& r)
{
    BYTE* c = r.ctrl;
    r.obj = NULL; r.ctrl = NULL;
    if (!c) return;
    if (InterlockedDecrement((volatile LONG*)(c + 8)) == 0)
    {
        void** vt = *(void***)c;
        ((void (__fastcall*)(void*))vt[0])(c);
        if (InterlockedDecrement((volatile LONG*)(c + 0xC)) == 0) ((void (__fastcall*)(void*, unsigned))vt[1])(c, 1);
    }
}
static void LetGo(Pre& e, const char* why)
{
    if (e.state == PRE_NONE) return;
    char wd[256]; Describe(e.widget, wd, sizeof(wd));
    ReleaseRef(e.slate);
    if (e.state == PRE_READY && PreloadObjectAlive(e.widget)) PreloadSetRoot(e.widget, false);
    if (e.state == PRE_READY) s_log("WIDGET: prebuilt %s let go (%s)", wd, why);
    e.widget = NULL; e.state = PRE_NONE; e.pastLoad = false;
}
// right after the PrebuildWidgetsWith widget is built (game thread)
// a class not loaded yet: loaded from the package noted last time (game thread; a loading screen)
static void* LoadNoted(const wchar_t* name, void* wclass)
{
    if (!s_loadObject || !wclass || !s_preFile[0]) return NULL;
    wchar_t pkg[400] = L"";
    GetPrivateProfileStringW(L"Paths", name, L"", pkg, 400, s_preFile);
    if (pkg[0] != L'/') return NULL;
    wchar_t full[512];
    swprintf_s(full, L"%s.%s", pkg, name);
    double t0 = NowMs();
    void* c = s_loadObject(wclass, NULL, full, NULL, 0, NULL, true, NULL);
    bool ok = c && ClassIs(c, name);
    s_log("WIDGET: PrebuildWidgets - loaded %ls in %.1f ms%s", full, NowMs() - t0, ok ? "" : " - FAILED");
    return ok ? c : NULL;
}

static void Prebuild(void* outer, void* world, void* player, bool missingOnly, void* wclass)
{
    s_retry = false;
    const wchar_t* want[16]; void* got[16]; int idx[16], m = 0;
    for (int i = 0; i < s_preN; ++i)
        if ((!missingOnly || s_pre[i].state == PRE_NONE) && (!s_pre[i].cls || !PreloadObjectAlive(s_pre[i].cls))) { s_pre[i].cls = NULL; want[m] = s_pre[i].name; got[m] = NULL; idx[m++] = i; }
    if (m)
    {
        double t0 = NowMs();
        int n = PreloadFindClasses(want, m, got);
        for (int k = 0; k < m; ++k) s_pre[idx[k]].cls = got[k];
        for (int k = 0; k < m; ++k) if (!got[k] && (s_pre[idx[k]].cls = LoadNoted(want[k], wclass)) != NULL) ++n;
        if (!missingOnly || n) s_log("WIDGET: PrebuildWidgets - found %d of %d class(es) in %.1f ms%s", n, m, NowMs() - t0, missingOnly ? " (tried again)" : "");
    }
    for (int i = 0; i < s_preN; ++i)
    {
        Pre& e = s_pre[i];
        if (missingOnly && (e.state != PRE_NONE || !e.cls)) { if (e.state == PRE_NONE) s_retry = true; continue; }
        LetGo(e, "a new loading screen");
        if (!e.cls)
        {
            s_retry = true;
            s_log("WIDGET: PrebuildWidgets - %ls isn't loaded yet; looked for again until the loading screen ends", e.name);
            continue;
        }
        ++t_depth; ++t_takeDepth;
        double t0 = NowMs();
        void* cp = e.cls;
        void* w = s_create(outer, s_clsByRef ? (void*)&cp : e.cls, 0, world, player);
        double t1 = NowMs();
        SlateRef r = {};
        if (w && s_take)
        {
            BYTE ret[16] = {};
            void* construct[2] = { s_takeThunk, s_takeDummy };
            s_take(w, ret, construct);
            r.obj = *(void**)ret; r.ctrl = *(BYTE**)(ret + 8);
        }
        double t2 = NowMs();
        --t_depth; --t_takeDepth;
        if (!w) { s_log("WIDGET: PrebuildWidgets - the game returned no %ls", e.name); continue; }
        PreloadSetRoot(w, true);
        e.widget = w; e.outer = outer; e.world = world; e.player = player; e.slate = r;
        e.buildMs = t1 - t0; e.readyMs = t2 - t1; e.state = PRE_READY; e.pastLoad = false;
        char wd[256]; Describe(w, wd, sizeof(wd));
        s_log("WIDGET: prebuilt %s during loading - built in %.1f ms, made ready for the screen in %.1f ms%s",
              wd, e.buildMs, e.readyMs, s_take ? "" : " (TakeWidget not found: built only)");
    }
}

// 0.7.7: Unreal Engine 5's TSubclassOf (a TObjectPtr inside) isn't trivially copied, so CreateInstanceInternal gets
// a pointer to it (S.T.A.L.K.E.R. 2: mov r15, [rdx] first thing); UE4 passes the class itself (Stellar Blade)
static void* ClassArg(void* cls)
{
    if (!s_clsByRef || !cls) return cls;
    __try { return *(void**)cls; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }
}
static bool ClassArgByRef(const BYTE* f)
{
    __try
    {
        for (int i = 0; i < 0x40; ++i)   // mov r64, [rdx] (REX.W 8B, mod 00, rm 010) before rdx is used otherwise
            if ((f[i] == 0x48 || f[i] == 0x4C) && f[i + 1] == 0x8B && (f[i + 2] & 0xC7) == 0x02) return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

static void* __fastcall Create(void* outer, void* clsArg, UINT64 name, void* world, void* localPlayer)
{
    void* cls = ClassArg(clsArg);   // the UClass
    // 0.7.7: [Fix] PrebuildWidgets - the game's first CreateWidget of a prebuilt class gets the prebuilt one
    if (s_preN && s_preOk && t_depth == 0 && (UINT32)name == 0 && cls)
        for (int i = 0; i < s_preN; ++i)
        {
            Pre& e = s_pre[i];
            if (e.cls != cls && !(e.state == PRE_NONE && ClassIs(cls, e.name))) continue;
            if (e.state == PRE_NONE)
            {
                if (InterlockedIncrement(&s_lines) <= 4000)
                {
                    char cd[256]; Describe(cls, cd, sizeof(cd));
                    s_log("WIDGET: %ls wasn't prebuilt - the game builds it now (class %s)", e.name, cd);
                }
                // note the package, so the next launch can load it during the loading screen
                wchar_t pkg[400], had[400] = L"";
                void* po = NULL;
                __try { po = *(void**)((BYTE*)cls + 0x20); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                if (s_preFile[0] && po && PreloadObjectName(po, pkg, 400) && pkg[0] == L'/')
                {
                    GetPrivateProfileStringW(L"Paths", e.name, L"", had, 400, s_preFile);
                    if (wcscmp(had, pkg) && WritePrivateProfileStringW(L"Paths", e.name, pkg, s_preFile))
                        s_log("WIDGET: PrebuildWidgets - noted %ls for the next launch (glidepath_prebuild.txt)", pkg);
                }
                continue;
            }
            if (e.state != PRE_READY) continue;
            bool alive = PreloadObjectAlive(e.widget);
            if (alive && e.outer == outer && e.world == world && e.player == localPlayer)
            {
                e.state = PRE_HANDED;
                PreloadSetRoot(e.widget, false);
                char wd[256]; Describe(e.widget, wd, sizeof(wd));
                s_log("WIDGET: prebuilt %s handed back - %.1f ms of building done during loading", wd, e.buildMs + e.readyMs);
                return e.widget;
            }
            char od[256], wo[256];
            Describe(outer, od, sizeof(od)); Describe(world, wo, sizeof(wo));
            s_log("WIDGET: prebuilt %ls not handed back - %s (asked with outer %s, world %s, player %p; built with player %p)", e.name,
                  !alive ? "the game destroyed it" : e.outer != outer ? "another owner" : e.world != world ? "another world" : "another player",
                  od, wo, localPlayer, e.player);
            LetGo(e, "not used");
        }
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
    void* w = s_create(outer, clsArg, name, world, localPlayer);
    double t1 = NowMs();
    --t_depth;
    double ms = t1 - t0;
    if (s_preN && s_preOk && depth == 0 && w && ClassIs(cls, s_preWith))
    {
        void* wclass = NULL;
        __try { wclass = *(void**)((BYTE*)cls + 0x10); } __except (EXCEPTION_EXECUTE_HANDLER) {}   // WidgetBlueprintGeneratedClass
        Prebuild(outer, world, localPlayer, false, wclass);
        s_retryWClass = wclass;
        s_retryOuter = outer; s_retryWorld = world; s_retryPlayer = localPlayer; s_retryLast = NowMs();
    }
    if (keep && w && PreloadSetRoot(w, true))
    {
        *keep = { cls, w, outer, world, localPlayer, ms, 0 };
        char wd[256]; Describe(w, wd, sizeof(wd));
        s_log("WIDGET: keeping %s (built in %.1f ms) - handed back on the next open", wd, ms);
    }
    if (depth == 0 && s_names && w)   // 0.7.7: diagnose.cpp - the class of each widget built outside another one's build
    {
        char wd[256]; Describe(w, wd, sizeof(wd));
        char* sp = strchr(wd, ' '); if (sp) *sp = 0;
        DiagScreenBuilt(t0, t1, wd);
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

// 0.7.7: the loader's per-frame call (preload.cpp), game thread
// GLIDEPATH 0.7.7: a widget kept in the root set holds what it points at - its owner and, through it, the world. Kept
// across a map change, the old map could never be freed (and Unreal's check for leaked worlds can stop the game).
// So at the start of a loading screen kept widgets are let go (built again once after it), and so are prebuilt
// widgets that were already waiting before the last loading screen ended (made for an earlier map). The ones
// prebuilt during this loading screen stay.
static bool s_wasLoading;
static void LoadingStarted(double now)
{
    int kept = 0, pre = 0;
    if (s_objectsOk)
        for (int i = 0; i < 16; ++i)
            if (s_kept[i].widget)
            {
                if (PreloadObjectAlive(s_kept[i].widget)) PreloadSetRoot(s_kept[i].widget, false);
                s_kept[i].widget = NULL; ++kept;
            }
    for (int i = 0; i < s_preN; ++i)
        if (s_pre[i].state == PRE_READY && s_pre[i].pastLoad) { LetGo(s_pre[i], "a new loading screen - made for the map before"); ++pre; }
    if (kept || pre) s_log("WIDGET: a loading screen at %.1f ms - %d kept and %d prebuilt widget(s) let go, so the old map can be freed", now, kept, pre);
}
void WidgetFrame(double now, bool loading)
{
    if (loading != s_wasLoading)
    {
        s_wasLoading = loading;
        if (loading) LoadingStarted(now);
        else for (int i = 0; i < s_preN; ++i) if (s_pre[i].state == PRE_READY) s_pre[i].pastLoad = true;
    }
    if (!s_retry || !s_preOk) return;
    if (!loading) { s_retry = false; s_log("WIDGET: PrebuildWidgets - the loading screen ended at %.1f ms; not looked for again", now); return; }
    if (now - s_retryLast < 250) return;
    s_retryLast = now;
    // the owner, world or player noted when the loading screen began may be gone since
    if ((s_retryOuter && !PreloadObjectAlive(s_retryOuter)) || (s_retryWorld && !PreloadObjectAlive(s_retryWorld)) ||
        (s_retryPlayer && !PreloadObjectAlive(s_retryPlayer)))
    {
        s_retry = false;
        s_log("WIDGET: PrebuildWidgets - the owner noted at the start of the loading screen is gone; not looked for again");
        return;
    }
    Prebuild(s_retryOuter, s_retryWorld, s_retryPlayer, true, s_retryWClass);
}

// 0.7.7: UWidget::TakeWidget_Private - builds the Slate widgets the first time a widget goes on screen. Logged when it
// takes 1 ms or more outside another one's; a prebuilt widget's extra reference is dropped once the game holds its own.
static void* __fastcall TakeWidget(void* self, void* ret, void* construct)
{
    int d = t_takeDepth++;
    double t0 = d == 0 && s_logOn ? NowMs() : 0;
    void* r = s_take(self, ret, construct);
    --t_takeDepth;
    if (s_preN)
        for (int i = 0; i < s_preN; ++i)
            if (s_pre[i].state == PRE_HANDED && s_pre[i].widget == self && s_pre[i].slate.ctrl)
            {
                ReleaseRef(s_pre[i].slate);   // the caller holds the one just returned, so this never destroys it
                char wd[256]; Describe(self, wd, sizeof(wd));
                s_log("WIDGET: prebuilt %s shown by the game - nothing left to build", wd);
            }
    if (d == 0 && s_logOn)
    {
        double t1 = NowMs();
        if (t1 - t0 >= 1.0 && InterlockedIncrement(&s_lines) <= 4000)
        {
            char wd[256]; Describe(self, wd, sizeof(wd));
            s_log("WIDGET: made ready for the screen %s | %.2f ms | ended at %.1f ms", wd, t1 - t0, t1);
        }
    }
    return r;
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
// the exe the finders look in: the game's own, or (offline self-test, tools\findertest) a game exe mapped by the test
static BYTE* s_img;
static BYTE* Img() { return s_img ? s_img : (BYTE*)GetModuleHandleA(NULL); }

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
// GLIDEPATH 0.7.7: only committed, readable pages are scanned. S.T.A.L.K.E.R. 2's exe has pages in its sections
// that can't be read at startup (2026-12-10: an access violation in this scan 1 s into the launch, WidgetLog on).
static bool PageReadable(DWORD prot)
{
    if (prot & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    return (prot & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}
template <class F> static void ForReadable(BYTE* p, size_t n, F f)
{
    BYTE* end = p + n;
    while (p < end)
    {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(p, &mbi, sizeof(mbi))) break;
        BYTE* rend = (BYTE*)mbi.BaseAddress + mbi.RegionSize;
        if (rend > end) rend = end;
        if (mbi.State == MEM_COMMIT && PageReadable(mbi.Protect)) f(p, (size_t)(rend - p));
        p = rend;
    }
}

static BYTE* ByWideText(const wchar_t* text)
{
    BYTE* base = Img();
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    size_t nb = (wcslen(text) + 1) * 2;
    BYTE* str = NULL;
    for (int i = 0; i < nt->FileHeader.NumberOfSections && !str; ++i)
    {
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        ForReadable(base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, [&](BYTE* p, size_t n) {
            for (size_t k = 2; !str && k + nb <= n; k += 2)
                if (p[k] == (BYTE)text[0] && p[k - 2] == 0 && p[k - 1] == 0 && memcmp(p + k, text, nb) == 0) str = p + k;
        });
    }
    if (!str) return NULL;
    BYTE* found = NULL; int fns = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    {
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        ForReadable(base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, [&](BYTE* p, size_t n) {
            for (size_t k = 0; k + 7 <= n; ++k)
            {
                if ((p[k] != 0x48 && p[k] != 0x4C) || p[k + 1] != 0x8D || (p[k + 2] & 0xC7) != 0x05) continue;
                if (p + k + 7 + *(const INT32*)(p + k + 3) != str) continue;
                BYTE* f = FuncStart(p + k);
                if (f && f != found) { found = f; ++fns; }
            }
        });
    }
    return fns == 1 ? found : NULL;
}

// 0.7.7: UWidget::TakeWidget_Private and the construct method UUserWidget::RebuildWidget passes it. RebuildWidget is
// the one function that loads both "SSpacer" and UMG/Private/UserWidget.cpp (both ANSI); in it:
//   lea rax, [rip+thunk] ; mov [r8], rax ; ... ; call TakeWidget_Private
static BYTE* AnsiText(const char* text, bool suffix)
{
    BYTE* base = Img();
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    size_t nb = strlen(text) + 1;
    BYTE* str = NULL;
    for (int i = 0; i < nt->FileHeader.NumberOfSections && !str; ++i)
    {
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        ForReadable(base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, [&](BYTE* p, size_t n) {
            for (size_t k = 1; !str && k + nb <= n; ++k)
            {
                if (p[k] != (BYTE)text[0] || memcmp(p + k, text, nb)) continue;
                if (!suffix) { if (p[k - 1] == 0) str = p + k; continue; }
                size_t j = k;
                while (j > 0 && p[j - 1] >= 0x20 && p[j - 1] < 0x7F && k - j < 512) --j;
                if (j > 0 && p[j - 1] == 0) str = p + j;
            }
        });
    }
    return str;
}
static bool FindTakeWidget(BYTE** take, BYTE** thunk)
{
    BYTE* a = AnsiText("SSpacer", false);
    BYTE* b = AnsiText("UMG/Private/UserWidget.cpp", true);
    if (!a || !b) return false;
    BYTE* base = Img();
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    BYTE* fa[64]; int na = 0; BYTE* fb[64]; int nbf = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    {
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        ForReadable(base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, [&](BYTE* p, size_t n) {
            for (size_t k = 0; k + 7 <= n; ++k)
            {
                if ((p[k] != 0x48 && p[k] != 0x4C) || p[k + 1] != 0x8D || (p[k + 2] & 0xC7) != 0x05) continue;
                BYTE* t = p + k + 7 + *(const INT32*)(p + k + 3);
                if (t != a && t != b) continue;
                BYTE* f = FuncStart(p + k);
                if (!f) continue;
                if (t == a && na < 64) fa[na++] = f;
                if (t == b && nbf < 64) fb[nbf++] = f;
            }
        });
    }
    BYTE* rebuild = NULL; int fns = 0;
    for (int i = 0; i < na; ++i)
        for (int j = 0; j < nbf; ++j)
            if (fa[i] == fb[j] && fa[i] != rebuild) { rebuild = fa[i]; ++fns; }
    if (fns != 1) return false;
    __try
    {
        for (int k = 0; k < 0x200; ++k)
        {
            const BYTE* q = rebuild + k;
            if (q[0] != 0x48 || q[1] != 0x8D || q[2] != 0x05 || q[7] != 0x49 || q[8] != 0x89 || q[9] != 0x00) continue;
            for (int j = 10; j < 40; ++j)
                if (q[j] == 0xE8)
                {
                    *thunk = (BYTE*)q + 7 + *(const INT32*)(q + 3);
                    *take = (BYTE*)q + j + 5 + *(const INT32*)(q + j + 1);
                    // TakeWidget_Private starts by testing its cached Slate widget: cmp qword ptr [rcx+X], 0
                    for (int m = 0; m < 0x40; ++m)
                        if ((*take)[m] == 0x48 && (*take)[m + 1] == 0x83 && (*take)[m + 2] == 0xB9 && (*take)[m + 7] == 0x00) return true;
                    return false;
                }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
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
    if (s_preN)
    {
        if (s_names && PreloadObjectsReady()) { InterlockedExchange(&s_preOk, 1); s_log("WIDGET: PrebuildWidgets on - %d screen(s) built during loading, with %ls", s_preN, s_preWith); }
        else s_log("WIDGET: PrebuildWidgets off - the engine's %s wasn't found", s_names ? "object table" : "name table");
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
    s_logOn = GetPrivateProfileIntA("Diagnostics", "WidgetLog", 0, ini) != 0 || DiagnoseOn(ini);   // 0.7.7: Diagnose reads the builds too
    char keep[1024] = "";
    GetPrivateProfileStringA("Fix", "KeepWidgets", "", keep, sizeof(keep), ini);
    char* ctx = NULL;
    for (char* t = strtok_s(keep, ",; ", &ctx); t && s_keepN < 16; t = strtok_s(NULL, ",; ", &ctx))
        if (*t && strcmp(t, "0")) MultiByteToWideChar(CP_UTF8, 0, t, -1, s_keepNames[s_keepN++], 96);
    char pre[1024] = "";
    GetPrivateProfileStringA("Fix", "PrebuildWidgets", "", pre, sizeof(pre), ini);
    char with[96] = "";
    GetPrivateProfileStringA("Fix", "PrebuildWidgetsWith", "", with, sizeof(with), ini);
    if (with[0] && strcmp(with, "0"))
    {
        MultiByteToWideChar(CP_UTF8, 0, with, -1, s_preWith, 96);
        for (char* t = strtok_s(pre, ",; ", &ctx); t && s_preN < 16; t = strtok_s(NULL, ",; ", &ctx))
            if (*t && strcmp(t, "0")) MultiByteToWideChar(CP_UTF8, 0, t, -1, s_pre[s_preN++].name, 96);
    }
    if (s_preN)
    {
        MultiByteToWideChar(CP_ACP, 0, ini, -1, s_preFile, MAX_PATH);
        wchar_t* sl = wcsrchr(s_preFile, L'\\'); if (!sl) sl = wcsrchr(s_preFile, L'/');
        if (sl && (sl - s_preFile) + 24 < MAX_PATH) wcscpy_s(sl + 1, MAX_PATH - (sl + 1 - s_preFile), L"glidepath_prebuild.txt"); else s_preFile[0] = 0;
    }
    if (s_preN) { const wchar_t* nm[16]; for (int i = 0; i < s_preN; ++i) nm[i] = s_pre[i].name; PreloadWatchPackages(nm, s_preN); }
    if (!s_logOn && !s_keepN && !s_preN) return;
    s_log = log;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = (double)f.QuadPart;
    s_minMs = GetPrivateProfileIntA("Diagnostics", "WidgetLogMinUs", 500, ini) / 1000.0;
    BYTE* create = ByWideText(L"Unable to create the widget {0}, no outer provided.");
    BYTE* add = ByWideText(L"WidgetAlreadyOnScreen");
    BYTE* base = Img();
    s_clsByRef = create && ClassArgByRef(create);
    bool okC = create && hook(create, (void*)Create, (void**)&s_create);
    if (add) s_fullScreenOff = FindFullScreenOff(add);
    bool okA = add && hook(add, (void*)AddToScreen, (void**)&s_add);
    log("WIDGET: %s - CreateWidget %s (exe+0x%llX), AddToScreen %s (exe+0x%llX); widgets taking %.1f ms or more are listed; on-screen test at +0x%X; class passed %s",
        s_logOn && s_keepN ? "WidgetLog and KeepWidgets" : s_logOn ? "WidgetLog on" : "KeepWidgets", okC ? "hooked" : create ? "hook FAILED" : "not found", create ? (unsigned long long)(create - base) : 0ull,
        okA ? "hooked" : add ? "hook FAILED" : "not found", add ? (unsigned long long)(add - base) : 0ull, s_minMs, s_fullScreenOff,
        s_clsByRef ? "by reference (UE5)" : "directly");
    // 0.7.7: TakeWidget_Private (PrebuildWidgets needs it; the widget log times it)
    BYTE* take = NULL; BYTE* thunk = NULL;
    bool okT = FindTakeWidget(&take, &thunk) && hook(take, (void*)TakeWidget, (void**)&s_take);
    if (okT) s_takeThunk = thunk;
    if (s_preN)
    {
        BYTE* lo = ByWideText(L"Failed to find object '{ClassName} {OuterName}.{ObjectName}'");
        s_loadObject = (PFN_LoadObject)lo;
        log("WIDGET: StaticLoadObject %s (exe+0x%llX) - screens not loaded yet are %s", lo ? "found" : "not found",
            lo ? (unsigned long long)(lo - base) : 0ull, lo ? "loaded from the package noted in glidepath_prebuild.txt" : "only prebuilt once the game loads them");
    }
    log("WIDGET: TakeWidget %s (exe+0x%llX)%s", okT ? "hooked" : take ? "hook FAILED" : "not found", take ? (unsigned long long)(take - base) : 0ull,
        s_preN && !okC ? " - PrebuildWidgets off: CreateWidget not hooked" : "");
    if (!okC) s_preN = 0;
    if (okC || okA)
    {
        HANDLE t = CreateThread(NULL, 0, NamesThread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
}

// GLIDEPATH 0.7.7: offline self-test (tools\findertest\findertest.exe <game.exe>): every finder above, run on a game exe
// mapped as an image without running it. Offsets from the exe's start; 0 = not found.
int WidgetFindersTest(BYTE* img, char* out, int cap)
{
    s_img = img;
    BYTE* create = ByWideText(L"Unable to create the widget {0}, no outer provided.");
    BYTE* add = ByWideText(L"WidgetAlreadyOnScreen");
    BYTE* take = NULL; BYTE* thunk = NULL;
    bool okT = FindTakeWidget(&take, &thunk);
    BYTE* lo = ByWideText(L"Failed to find object '{ClassName} {OuterName}.{ObjectName}'");
    auto rel = [&](BYTE* p) { return p ? (unsigned long long)(p - img) : 0ull; };
    sprintf_s(out, cap, "CreateWidget=0x%llX ClassByRef=%d AddToScreen=0x%llX FullScreenOff=0x%X TakeWidget=0x%llX TakeThunk=0x%llX StaticLoadObject=0x%llX",
              rel(create), create && ClassArgByRef(create) ? 1 : 0, rel(add), add ? FindFullScreenOff(add) : 0,
              okT ? rel(take) : 0ull, okT ? rel(thunk) : 0ull, rel(lo));
    s_img = NULL;
    return (create ? 1 : 0) + (okT ? 1 : 0) + (lo ? 1 : 0);
}
