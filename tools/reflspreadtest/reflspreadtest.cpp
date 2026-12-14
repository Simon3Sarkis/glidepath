// Offline test of reflspread.cpp: maps The Medium's exe (nothing of it is started) and runs its REAL code that takes
// reflection captures off the waiting list and hands them to the renderer (UpdateReflectionCaptureContents,
// FScene::AllocateReflectionCaptures), first as it is and then with the hook, around made-up captures and a made-up
// scene. Only the upload of one picture itself, the GPU side of a bigger store and the memory functions are stand-ins.
// Any other exe: only tells whether the code is found.
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <vector>
#include "../../third_party/minhook/include/MinHook.h"
typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void*, void*, void**);
const char* ReflSpreadFind(BYTE* base, BYTE* (&f)[3]);
BYTE* ReflStoreFind(BYTE* base);
static bool g_whole; static int g_wholeMade;
void GpWholeBlockTexture(bool on) { g_whole = on; }
void ReflSpreadInitAt(BYTE* base, int most, PFN_Log log, PFN_Hook hook);

static void Log(const char* f, ...) { va_list a; va_start(a, f); printf("    log: "); vprintf(f, a); printf("\n"); va_end(a); }
static bool Hook(void* t, void* d, void** o) { return MH_CreateHook(t, d, o) == MH_OK && MH_EnableHook(t) == MH_OK; }
static int s_fail;
static void Ok(bool c, const char* w) { printf("%s  %s\n", c ? "PASS" : "FAIL", w); if (!c) ++s_fail; }

struct Arr { BYTE** p; int num, max; };
static BYTE* B; static Arr* g_list;
static std::vector<BYTE*> g_done; static int g_resizes; static void* g_vt[0x100]; static void* g_capVt[0x100];
static void Nop() {}
static void FindFree() { g_wholeMade += g_whole; }
static bool RetTrue() { return true; }
static int CubeSize() { return 128; }
static void* Alloc(size_t n, UINT32) { return malloc(n); }
static void* Realloc(void* p, size_t n, UINT32) { if (!n) { free(p); return NULL; } return realloc(p, n); }
static size_t Quant(size_t n, UINT32) { return (n + 15) & ~(size_t)15; }
static void Resize(BYTE* env, int max, int size) { ++g_resizes; *(int*)(env + 0x3C) = size; }          // scene+1338h -> +1374h
static void Upload(BYTE*, BYTE* cap, bool) { g_done.push_back(cap); }
static void Put(UINT rva, void* v, int n) { DWORD o; VirtualProtect(B + rva, n, PAGE_READWRITE, &o); memcpy(B + rva, v, n); }
static void PutPtr(BYTE* call, void* v) { BYTE* t = call + 6 + *(INT32*)(call + 2); Put((UINT)(t - B), &v, 8); }   // an import used by "call/jmp [rip+x]"

static BYTE world[0x800], scene[0x2000]; static int zero_[4], one_[4] = { 1, 1, 1, 1 };
typedef void (*PFN_Tick)(BYTE* world, const wchar_t* why, bool verify); static PFN_Tick Tick;
typedef void (*PFN_Grow)(Arr*, int); static PFN_Grow Grow;
typedef int (*PFN_Remove)(Arr*, BYTE**); static PFN_Remove Remove;
static BYTE* Cap() { BYTE* c = (BYTE*)calloc(1, 0x400); *(void**)c = g_capVt; *(void**)(c + 0xA8) = world; return c; }
static void Want(BYTE* c) { const int at = g_list->num++; if (g_list->num > g_list->max) Grow(g_list, at); g_list->p[at] = c; c[0x238] = 1; }   // as the engine adds one
static void NewScene()
{
    memset(scene, 0, sizeof(scene)); *(void**)scene = g_vt; *(int*)(scene + 8) = 3;
    *(int*)(scene + 0x1418 + 0x1C) = 128; *(int*)(scene + 0x1408 + 0x30) = -1; *(int*)(scene + 0x1374) = 128;
    *(void**)(world + 0x1D0) = scene;
}
struct Run { int frames, most; std::vector<BYTE*> order; };
static Run Play(int limit = 200) { Run r = {}; while (g_list->num && r.frames < limit) { g_done.clear(); Tick(world, L"test", false); ++r.frames; if ((int)g_done.size() > r.most) r.most = (int)g_done.size(); r.order.insert(r.order.end(), g_done.begin(), g_done.end()); } return r; }
static bool Once(const Run& r, const std::vector<BYTE*>& all) { if (r.order.size() != all.size()) return false; for (BYTE* c : all) { int n = 0; for (BYTE* d : r.order) n += d == c; if (n != 1 || c[0x238]) return false; } return true; }
static std::vector<BYTE*> Level(int n) { std::vector<BYTE*> v; for (int i = 0; i < n; ++i) { v.push_back(Cap()); Want(v.back()); } return v; }
static int Slots() { return *(int*)(scene + 0x1410) - *(int*)(scene + 0x143C); }

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) { printf("usage: reflspreadtest <Medium-Win64-Shipping.exe>\n"); return 2; }
    B = (BYTE*)LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES);
    if (!B) { printf("can't map %s (%lu)\n", argv[1], GetLastError()); return 2; }
    BYTE* f[3] = {};
    const char* why = ReflSpreadFind(B, f);
    if (why || f[0] - B != 0x197D240) { printf("%s\n", why ? why : "found, but not the exe this test knows"); return 1; }
    Ok(f[2] - B == 0x5CA5B0, "the code is found where the disassembly has it");
    Ok(ReflStoreFind(B) - B == 0x1998220, "the function that makes the big texture too");
    MH_Initialize();
    g_list = (Arr*)f[1]; Grow = (PFN_Grow)f[2]; Tick = (PFN_Tick)(B + 0x24ED6B0); Remove = (PFN_Remove)(B + 0x858180);
    void* d; bool ok = true;
    struct { UINT rva; void* to; } st[] = { { 0x268CA50, Nop }, { 0x1038C10, Alloc }, { 0x102B3C0, free }, { 0x103A7B0, Realloc }, { 0x103A330, Quant }, { 0x24DB7F0, CubeSize },
        { 0x1036E80, RetTrue }, { 0x1F435F0, Nop }, { 0x199FE30, Resize }, { 0x197FBC0, Nop }, { 0x10E4160, Nop }, { 0x10CD9C0, Nop }, { 0x1980430, Upload }, { 0x1F42D30, Nop }, { 0x1F415D0, FindFree } };
    for (auto& s : st) ok &= Hook(B + s.rva, s.to, &d);
    Ok(ok, "stand-ins in place");
    PutPtr(B + 0x3350E37, (void*)memmove); PutPtr(B + 0x3350E3D, (void*)memset); PutPtr(B + 0x3350EBB, (void*)(float (*)(float))logf); PutPtr(B + 0x3350EC1, (void*)(float (*)(float, float))powf);
    { void* p = zero_; Put(0x24ED768 + 0x24DEE00, &p, 8); p = one_; Put(0x197D5C0 + 0x2FDFE68, &p, 8); BYTE t = 1; Put(0x197D5B0 + 0x3022B1C, &t, 1); int l = 2048; Put(0x197D292 + 0x2B22BB2, &l, 4); }   // GMaxTextureArrayLayers as Direct3D 12 sets it
    for (auto& v : g_capVt) v = (void*)Nop;
    g_vt[0xD0 / 8] = f[0];

    printf("-- the game as it is\n");
    NewScene(); std::vector<BYTE*> a = Level(10); Run r = Play();
    Ok(r.frames == 1 && r.most == 10 && Once(r, a) && Slots() == 10, "a world's first 10: all in one frame");
    a = Level(8); r = Play();
    Ok(r.frames == 1 && r.most == 8 && Once(r, a) && Slots() == 18, "a level brings 8 more while playing: all 8 in one frame (the stutter, reproduced)");
    const std::vector<BYTE*> asIs = [&] { std::vector<BYTE*> v; for (BYTE* c : r.order) for (int i = 0; i < 8; ++i) if (a[i] == c) v.push_back((BYTE*)(INT_PTR)i); return v; }();
    const int resizesBefore = g_resizes;

    ReflSpreadInitAt(B, 1, Log, Hook);
    printf("-- with the fix\n"); g_resizes = 0;
    NewScene(); a = Level(10); r = Play();
    Ok(r.frames == 1 && r.most == 10 && Once(r, a) && Slots() == 10, "a world's first 10: still all in one frame");
    a = Level(8); r = Play();
    Ok(r.frames == 8 && r.most == 1 && Once(r, a) && Slots() == 18, "8 more while playing: one a frame, each exactly once, none left marked");
    { std::vector<BYTE*> v; for (BYTE* c : r.order) for (int i = 0; i < 8; ++i) if (a[i] == c) v.push_back((BYTE*)(INT_PTR)i); Ok(v == asIs, "in the engine's own order"); }
    printf("    the store was made bigger %d times, %d without the fix\n", g_resizes, resizesBefore);
    a = Level(100); r = Play();
    Ok(r.frames <= 60 && r.most == 4 && Once(r, a), "100 at once: at most 4 a frame"); printf("    over %d frames\n", r.frames);
    a = Level(1); r = Play(); Ok(r.frames == 1 && Once(r, a), "a single one: at once");

    // a level unloads while some of its captures wait: the engine takes marked captures off the list in BeginDestroy
    a = Level(12); for (int i = 0; i < 3; ++i) Tick(world, L"test", false);
    int gone = 0; for (BYTE* c : a) if (c[0x238]) { BYTE* k = c; gone += Remove(g_list, &k); memset(c, 0xDD, 0x400); }
    Ok(gone == 9 && g_list->num == 0, "a level unloads half-way: every waiting capture was on the list and is off it now");
    g_done.clear(); Tick(world, L"test", false); Ok(g_done.empty(), "none of them is touched afterwards");

    // another level arrives while one is still waiting
    a = Level(6); Tick(world, L"test", false); Tick(world, L"test", false); std::vector<BYTE*> b = Level(5); r = Play();
    int bad = 0; for (BYTE* c : a) bad += c[0x238]; for (BYTE* c : b) bad += c[0x238];
    Ok(!bad && r.frames == 9 && r.order.size() == 9, "two levels after another: all done, one a frame");
    // the same capture asked for twice in a row
    BYTE* c = Cap(); Want(c); Want(c); Want(Cap()); r = Play(); Ok(g_list->num == 0 && !c[0x238], "a capture that is on the list twice: done, and no endless loop");
    // a list entry without the mark can't be put back safely: everything goes the engine's way
    a = Level(4); a[1][0x238] = 0; r = Play(); Ok(r.frames == 1 && r.order.size() == 4, "one without the engine's mark: the engine's own way");
    Level(5); g_done.clear(); Tick(world, L"test", true); Ok(g_list->num == 0, "verify only: the engine's own way");
    // walking: levels of 1 to 20 captures come and go
    srand(7); int total = 0, worst = 0; std::vector<BYTE*> alive;
    for (int k = 0; k < 3000; ++k)
    {
        if (rand() % 40 == 0) { std::vector<BYTE*> v = Level(1 + rand() % 20); total += (int)v.size(); alive.insert(alive.end(), v.begin(), v.end()); }
        if (alive.size() > 60 && *(int*)(scene + 0x1440) > 200) break;
        g_done.clear(); Tick(world, L"test", false); if ((int)g_done.size() > worst) worst = (int)g_done.size();
        total -= (int)g_done.size();
    }
    r = Play(); total -= (int)r.order.size(); bad = 0; for (BYTE* x : alive) bad += x[0x238];
    Ok(total == 0 && !bad && worst <= 2, "3000 frames with levels coming in: every capture exactly once, 2 a frame at most");
    { BYTE st[0x80] = {}; st[0xC] = 3; *(int*)(st + 0x10) = 25; *(int*)(st + 0x14) = 128; BYTE* i = ReflStoreFind(B); ((void (*)(BYTE*))i)(st); }
    Ok(g_wholeMade == 1 && !g_whole, "the big texture is marked while it is made, and nothing after it");
    printf(s_fail ? "\n%d FAILED\n" : "\nALL PASSED\n", s_fail);
    return s_fail;
}
