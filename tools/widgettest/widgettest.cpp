// ============================================================================
//  widgettest.exe - GLIDEPATH 0.7.8 offline self-test of [Fix] PrebuildWidgetsEach
// ----------------------------------------------------------------------------
//  The real widgetlog.cpp against a mock game: menu widgets that "break" when
//  they are set up a second time (as Stellar Blade's does), a message loop, a
//  map load. Nothing of any game is needed.
// ============================================================================
#include "../../widgetlog.cpp"
#include <set>
#include <string>
#include <stdarg.h>

struct Obj { void* pad[2]; Obj* cls; const wchar_t* name; Obj* outer; BYTE rest[0x400]; };   // class at +0x10, name at +0x18, outer at +0x20
static std::set<void*> g_alive, g_root;
static Obj g_wbpClass, g_menuClass, g_hudClass, g_pkg, g_gi, g_world, g_world2, g_player;
static int g_built, g_loads, g_fail;
static BYTE g_ctrl[16];
static std::string g_lastLog;

bool DiagnoseOn(const char*) { return false; }
void DiagScreenBuilt(double, double, const char*) {}
bool PreloadNamesReady() { return true; }
bool PreloadDescribeObject(void* o, char* out, int cap) { sprintf_s(out, cap, "%ls %p", ((Obj*)o)->cls ? ((Obj*)o)->cls->name : L"?", o); return true; }
bool PreloadObjectsReady() { return true; }
bool PreloadObjectName(void* o, wchar_t* out, int cap) { if (!g_alive.count(o)) return false; wcscpy_s(out, cap, ((Obj*)o)->name); return true; }
bool PreloadSetRoot(void* o, bool on) { if (on) g_root.insert(o); else g_root.erase(o); return true; }
bool PreloadObjectAlive(void* o) { return g_alive.count(o) != 0; }
static bool g_menuLoaded;
int PreloadFindClasses(const wchar_t* const*, int n, void** out) { int f = 0; for (int i = 0; i < n; ++i) if (g_menuLoaded) { out[i] = &g_menuClass; ++f; } return f; }
void PreloadWatchPackages(const wchar_t* const*, int) {}
LONG GpSubmits() { return 1000; }
LONGLONG GpQpc0() { return 0; }
static void Log(const char* f, ...) { char b[2048]; va_list a; va_start(a, f); vsprintf_s(b, f, a); va_end(a); g_lastLog = b; printf("    %s\n", b); }

// a menu in parts, as Unreal builds it: Initialize for each part, one of them makes screens of its own
static int g_parts, g_partMs = 0, g_inside, g_mixed;
static void Busy(double ms) { double t = NowMs(); while (NowMs() - t < ms) {} }
static bool __fastcall GameInit(void*) { if (g_partMs) Busy(g_partMs); ++g_parts; return true; }
static void* __fastcall GameCreate(void* outer, void* cls, UINT64, void*, void*)
{
    Obj* o = new Obj(); memset(o, 0, sizeof(Obj)); o->cls = (Obj*)cls; o->name = L"w"; o->outer = (Obj*)outer;
    if (cls == &g_menuClass && g_partMs)
    {
        char guard[4096]; memset(guard, 0x5A, sizeof(guard));
        int took = t_depth;
        for (int i = 0; i < 30; ++i) { InitWidget(o); if (i == 10) for (int k = 0; k < 3; ++k) Create(o, &g_hudClass, 0, NULL, NULL); if (t_depth != took) ++g_mixed; }
        for (char ch : guard) if (ch != 0x5A) { ++g_mixed; break; }
    }
    g_alive.insert(o); if (cls == &g_menuClass) ++g_built;
    return o;
}
static void __fastcall GameAdd(void* self, void*, int) { *(void**)((BYTE*)self + 0x258) = self; *(BYTE**)((BYTE*)self + 0x260) = g_ctrl; *(LONG*)(g_ctrl + 8) = 1; }
static void GameClose(void* w) { *(void**)((BYTE*)w + 0x258) = NULL; }
static void* __fastcall GameLoad(void*, void*, const wchar_t* name, const wchar_t*, UINT32, void*, bool, void*)
{ ++g_loads; if (wcscmp(name, L"/Game/UI/WB_Menu.WB_Menu_C")) return NULL; g_menuLoaded = true; g_alive.insert(&g_menuClass); return &g_menuClass; }
static void Collect() { for (auto it = g_alive.begin(); it != g_alive.end();) { Obj* o = (Obj*)*it; if (o->cls == &g_menuClass && !g_root.count(o) && !OnScreen(o)) it = g_alive.erase(it); else ++it; } }
static void Pump(int ms) { DWORD t = GetTickCount(); MSG m; while (GetTickCount() - t < (DWORD)ms) { while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessage(&m); } Sleep(5); } }
static std::set<void*> g_used;
static void* Open(void* world, void* player)
{
    int b = g_built;
    void* w = Create(&g_gi, &g_menuClass, 0, world, player);
    if (!g_used.insert(w).second) { printf("  FAIL: a used menu was handed back\n"); ++g_fail; }
    AddToScreen(w, player, 0);
    printf("  open: %s\n", g_built == b ? "had one waiting" : "game built it");
    return w;
}
#define CHECK(c) do { if (!(c)) { printf("  FAIL: %s (line %d)\n", #c, __LINE__); ++g_fail; } } while (0)

int main()
{
    auto init = [](Obj& o, const wchar_t* n, Obj* c) { memset(&o, 0, sizeof(o)); o.name = n; o.cls = c; g_alive.insert(&o); };
    init(g_wbpClass, L"WidgetBlueprintGeneratedClass", NULL); init(g_pkg, L"/Game/UI/WB_Menu", NULL);
    init(g_menuClass, L"WB_Menu_C", &g_wbpClass); g_menuClass.outer = &g_pkg; init(g_hudClass, L"WB_HUD_C", &g_wbpClass);
    init(g_gi, L"GameInstance", NULL); init(g_world, L"World", NULL); init(g_world2, L"World2", NULL); init(g_player, L"Player", NULL);
    char ini[MAX_PATH]; GetTempPathA(MAX_PATH, ini); strcat_s(ini, "gp_widgettest.ini");
    FILE* f; fopen_s(&f, ini, "w"); fputs("[Fix]\nPrebuildWidgets = /Game/UI/WB_Menu\nPrebuildWidgetsWith = WB_HUD_C\nPrebuildWidgetsEach = 1\nPrebuildWidgetsDelayMs = 300\n[Diagnostics]\nWidgetLog = 1\n", f); fclose(f);
    WidgetLogInit(ini, Log, [](void*, void*, void**) { return false; });   // no game code here: the settings only
    CHECK(s_preN == 0);              // CreateWidget not found: off
    s_preN = 1; CHECK(!wcscmp(s_pre[0].name, L"WB_Menu_C")); CHECK(!wcscmp(s_pre[0].pkg, L"/Game/UI/WB_Menu")); CHECK(s_preEach && s_preDelay == 300);
    CHECK(WidgetsWantGc());
    s_create = GameCreate; s_add = GameAdd; s_loadObject = GameLoad; s_fullScreenOff = 0x258; s_names = s_preOk = 1; WidgetsGcHooked();

    printf("loading screen: the HUD is built\n");
    Create(&g_gi, &g_hudClass, 0, &g_world, &g_player);
    CHECK(g_loads == 1 && g_built == 1 && g_root.size() == 1);
    printf("the HUD is built again in the same map: nothing more\n");
    Create(&g_gi, &g_hudClass, 0, &g_world, &g_player); CHECK(g_built == 1);
    printf("first open\n");
    void* w = Open(&g_world, &g_player); CHECK(g_built == 1 && g_root.empty());
    Pump(150); CHECK(g_built == 1);
    Pump(700); CHECK(g_built == 2 && g_root.size() == 1);
    GameClose(w); Collect(); Pump(500); CHECK(g_built == 2);
    for (int i = 0; i < 3; ++i) { w = Open(&g_world, &g_player); CHECK(g_built == 2 + i); Pump(800); CHECK(g_built == 3 + i); GameClose(w); Collect(); }
    printf("closed at once, opened again\n");
    w = Open(&g_world, &g_player); CHECK(g_built == 5); Pump(50); GameClose(w); Collect(); Pump(500); CHECK(g_built == 5 && g_root.empty());
    w = Open(&g_world, &g_player); CHECK(g_built == 6); Pump(800); CHECK(g_built == 7);
    printf("a map load while one waits and the menu is open\n");
    WidgetsBeforeMapGc(); CHECK(g_root.empty()); GameClose(w); Collect(); g_alive.erase(&g_world); Pump(500); CHECK(g_built == 7);
    printf("new map\n");
    Create(&g_gi, &g_hudClass, 0, &g_world2, &g_player); CHECK(g_built == 8 && g_root.size() == 1);
    w = Open(&g_world2, &g_player); CHECK(g_built == 8); Pump(800); CHECK(g_built == 9); GameClose(w); Collect();
    printf("asked for with another player: not handed back, the old one let go\n");
    w = Open(&g_world2, NULL); CHECK(g_built == 10 && g_root.empty()); GameClose(w); Collect(); Pump(500);
    printf("a named one is the game's own\n");
    void* n = Create(&g_gi, &g_menuClass, 5, &g_world2, &g_player); CHECK(n && g_built == 11 && !s_pre[0].last); 
    CHECK(s_timer == 0);

    printf("in steps\n");
    s_initWidget = GameInit; g_partMs = 2; CHECK(s_stepMs == 2);
    auto upTo = [](int n) { MSG m; DWORD t = GetTickCount(); while (s_b.steps < n && GetTickCount() - t < 3000) { while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&m); Sleep(1); } };
    int b0 = g_built;
    w = Open(&g_world2, &g_player); CHECK(g_built == b0 + 1); Pump(1500);
    CHECK(g_built == b0 + 2 && g_root.size() == 1 && s_b.steps >= 10 && s_b.longest < 12 && !s_b.on && s_timer == 0 && !g_mixed && t_depth == 0);
    printf("  %d steps, longest %.1f ms\n", s_b.steps, s_b.longest);
    GameClose(w); Collect();
    w = Open(&g_world2, &g_player); CHECK(g_built == b0 + 2); CHECK(WidgetsHoldGc()); Sleep(450); CHECK(!WidgetsHoldGc());
    printf("opened again while the next one is half built\n");
    s_b.steps = 0; upTo(4); CHECK(s_b.on && g_built == b0 + 2); CHECK(WidgetsHoldGc());
    GameClose(w); void* w2 = Open(&g_world2, &g_player); CHECK(g_built == b0 + 3 && !s_b.on && w2 != w); Collect();
    printf("closed early: built during play\n");
    Pump(50); GameClose(w2); Pump(1500); CHECK(g_built == b0 + 4 && g_root.size() == 1 && s_timer == 0);
    printf("a map load while the next one is half built\n");
    w = Open(&g_world2, &g_player); s_b.steps = 0; upTo(4); CHECK(s_b.on);
    WidgetsBeforeMapGc(); CHECK(!s_b.on && g_root.empty()); WidgetsBeforeGc(); GameClose(w); Collect(); Pump(500); CHECK(g_root.empty() && s_timer == 0);
    printf("another collection while the next one is half built\n");
    w = Open(&g_world2, &g_player); Pump(800 + 700); CHECK(s_pre[0].state == PRE_READY); GameClose(w); Collect();
    w = Open(&g_world2, &g_player); s_b.steps = 0; upTo(4); CHECK(s_b.on); WidgetsBeforeGc(); CHECK(!s_b.on && s_pre[0].state == PRE_READY); Collect();
    CHECK(PreloadObjectAlive(s_pre[0].widget)); CHECK(!g_mixed && t_depth == 0 && t_takeDepth == 0); Pump(300); CHECK(s_timer == 0);
    DeleteFileA(ini);
    printf(g_fail ? "%d CHECK(S) FAILED\n" : "ALL OK\n", g_fail);
    return g_fail != 0;
}
