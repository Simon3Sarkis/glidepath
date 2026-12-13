// preloadtest.exe <Game.exe>... - GLIDEPATH 0.7.8: which of UE 4's loaders [Preload] finds in an exe (mapped, not run)
#define PRELOADTEST_UE4
#include "../../preload.cpp"
bool DiagnoseOn(const char*) { return false; }
void DiagAssetWait(double, double, const wchar_t*, bool) {}
LONGLONG GpQpc0() { return 0; }
bool GpUseSpareCores() { return true; }
LONG GpSubmits();
void WidgetFrame(double, bool) {}
void UeConGameFrame() {}

// ---- "run": a stand-in for UE 4's loader, name table and object table inside this exe, driven for a few seconds ------
static const wchar_t* volatile g_msg = L"Cannot Flush Async Loading while async loading is suspended";
static volatile int g_bad, g_delegates, g_loads, g_flushes; static std::vector<std::wstring> g_order;
struct Obj { void* vt; INT32 flags, index; void* cls; UINT64 name; void* outer; };
static BYTE g_block[65536 * 2]; static int g_used;
struct Pool { BYTE pad[0x10]; BYTE* blocks[8192]; };
static Pool g_poolObj;      // writable data, as FNamePool is
static UINT64 Name(const char* t) { int at = g_used; int n = (int)strlen(t); *(UINT16*)(g_block + at) = (UINT16)(n << 6); memcpy(g_block + at + 2, t, n); g_used += (2 + n + 1) & ~1; return at / 2; }
struct Item { Obj* o; INT32 flags, cluster, serial, pad; };
static Item* g_chunk0; static Item** g_chunks;
struct ObjArray { Item** chunks; void* pre; INT32 maxEl, num, maxCh, numCh; }; static ObjArray g_objs;
static Obj* NewObj(const char* name, Obj* cls, Obj* outer, bool root)
{ Obj* o = new Obj{ NULL, 0, g_objs.num, cls, Name(name), outer }; Item& it = g_chunk0[g_objs.num]; it.o = o; it.flags = root ? 0x40000000 : 0; g_objs.num++; return o; }
static Obj *g_clsPackage, *g_clsWidget;
struct FakeLoader
{
    virtual ~FakeLoader() { g_bad = 1; }
    virtual void Init() { g_bad = 2; } virtual void Shutdown() { g_bad = 3; } virtual void StartThread() { g_bad = 4; }
    virtual INT32 LoadPackage(const FString& name, const void* guid, const wchar_t* file, UINT64* delegate, INT32 flags, INT32 pie, INT32 prio, const void* ctx)
    {
        if (guid || ctx || pie != -1 || flags || prio) g_bad = 5;
        if (delegate[0] || (INT32)delegate[1]) g_bad = 6;
        ++g_delegates; ++g_loads; g_order.push_back(name.data);
        char t[300]; sprintf_s(t, "%ls", name.data); Obj* p = NewObj(t, g_clsPackage, NULL, false);
        std::string leaf = strrchr(t, '/') + 1; NewObj((leaf + "_C").c_str(), g_clsWidget, p, false); NewObj("Something", g_clsWidget, p, false);
        return ++g_ids;
    }
    virtual INT32 ProcessLoading(bool a, bool b, float limit) { if (!a || b || limit != 3.25f) g_bad = 7; return 1; }
    virtual INT32 UntilComplete(void*, float) { g_bad = 8; OutputDebugStringW(L"Cannot Flush Async Loading while async loading is suspended"); Sleep(0); return 0; }
    virtual void Cancel() { g_bad = 9; } virtual void Suspend() { g_bad = 10; } virtual void Resume() { g_bad = 11; }
    virtual void Flush(INT32 id) { if (id < 0) { g_msg = L"Cannot Flush Async Loading while async loading is suspended"; g_bad = 12; } Sleep(8); ++g_flushes; }
    INT32 g_ids = 100;
};
static FakeLoader* volatile g_loader;
__declspec(noinline) static void SyncLoad(const wchar_t* n) { FString f = { n, (INT32)wcslen(n) + 1, (INT32)wcslen(n) + 1 }; UINT64 d[2] = { 0, 0 }; int id = g_loader->LoadPackage(f, NULL, n, d, 0, -1, 0, NULL); g_loader->Flush(id); }
static void Say(const char* f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); printf("\n"); }
LONG GpSubmits() { return 1000; }
static int Run(const char* dir, int pass)
{
    QueryPerformanceFrequency((LARGE_INTEGER*)&s_qpf);
    g_poolObj.blocks[0] = g_block; Name("None"); Name("ByteProperty");
    g_chunk0 = new Item[65536](); g_chunks = new Item*[64](); g_chunks[0] = g_chunk0; g_objs = { g_chunks, NULL, 65536 * 64, 0, 64, 1 };
    g_clsPackage = NewObj("Package", NULL, NULL, true); g_clsWidget = NewObj("WidgetBlueprintGeneratedClass", NULL, NULL, true);
    for (int i = 0; i < 1500; ++i) NewObj("Core", g_clsPackage, g_clsPackage, i < 100);
    g_loader = new FakeLoader;
    char ini[MAX_PATH], list[MAX_PATH]; sprintf_s(ini, "%s\\preloadtest.ini", dir); sprintf_s(list, "%s\\glidepath_preload.txt", dir);
    if (pass == 1) DeleteFileA(list);
    FILE* f; fopen_s(&f, ini, "w"); fputs("[Preload]\nLearn=1\nKeep=1\nPreload=1\n", f); fclose(f);
    PreloadInit(ini, dir, Say);
    ULONGLONG t0 = GetTickCount64(); bool did = false;
    while (GetTickCount64() - t0 < 12000)
    {
        g_loader->ProcessLoading(true, false, 3.25f);
        if (!did && GetTickCount64() - t0 > 9000) { did = true; SyncLoad(L"/Game/UI/WB_Hud"); Sleep(1); g_loader->ProcessLoading(true, false, 3.25f); SyncLoad(L"/Game/UI/WB_Other"); }
        Sleep(5);
    }
    PreloadExit();
    int rooted = 0; for (int i = 1502; i < g_objs.num; ++i) if (g_chunk0[i].flags & 0x40000000) { char t[300]; PreloadDescribeObject(g_chunk0[i].o, t, 300); printf("rooted: %s\n", t); ++rooted; }
    bool listed = false; fopen_s(&f, list, "rt, ccs=UTF-8"); if (f) { wchar_t l[600]; while (fgetws(l, 600, f)) if (wcsstr(l, L"/Game/UI/WB_Hud")) listed = true; fclose(f); }
    bool early = !g_order.empty() && g_loads >= 4 && pass == 2;   // both were asked for ahead, then again by the "game"
    bool ok = !g_bad && listed && rooted >= 2 && (pass == 1 ? g_loads == 2 : early);
    printf("pass %d: bad %d, loads %d, flushes %d, rooted %d, listed %d -> %s\n", pass, g_bad, g_loads, g_flushes, rooted, listed, ok ? "ALL OK" : "FAILED");
    fflush(stdout); TerminateProcess(GetCurrentProcess(), ok ? 0 : 1); return 0;
}
int main(int argc, char** argv)
{
    if (argc > 3 && !strcmp(argv[1], "run")) return Run(argv[2], atoi(argv[3]));
    for (int i = 1; i < argc; ++i)
    {
        HMODULE m = LoadLibraryExA(argv[i], NULL, DONT_RESOLVE_DLL_REFERENCES);
        const char* n = strrchr(argv[i], '\\'); n = n ? n + 1 : argv[i];
        if (!m) { printf("%s: can't map it (error %lu)\n", n, GetLastError()); continue; }
        char out[2000]; DWORD t = GetTickCount();
        PreloadFindersTest((BYTE*)m, out, sizeof(out));
        printf("%s %s (%lu ms)\n", n, out, GetTickCount() - t);
        FreeLibrary(m);
    }
}
