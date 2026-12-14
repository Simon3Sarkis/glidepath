// Offline test of skytimer.cpp: maps The Medium's exe (nothing of it is started) and runs its REAL function
// AMediumAtmosphereCtrl::SetSkylightData, first as it is and then with the hook in place, around a made-up controller,
// sky light, world and settings. "3 seconds later" = the time of the last picture is set back. The offsets are those of
// the exe of 2021-08 (Steam); any other exe: only tells whether the function is found.
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "../../third_party/minhook/include/MinHook.h"

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void*, void*, void**);
const char* SkyTimerFind(BYTE* base, BYTE** fn);
void SkyTimerInitAt(BYTE* base, PFN_Log log, PFN_Hook hook);
static int g_building;
int PsoStandInsBuilding() { return g_building; }
static LARGE_INTEGER g_q0;
long long GpQpc0() { return g_q0.QuadPart; }

static void Log(const char* f, ...) { va_list a; va_start(a, f); printf("    log: "); vprintf(f, a); printf("\n"); va_end(a); }
static bool Hook(void* t, void* d, void** o) { return MH_CreateHook(t, d, o) == MH_OK && MH_EnableHook(t) == MH_OK; }
static int s_fail;
static void Ok(bool c, const char* w) { printf("%s  %s\n", c ? "PASS" : "FAIL", w); if (!c) ++s_fail; }
static void Nop() {}

static BYTE ctrl[0xC00], comp[0x400], sett[0x80], all_[0x1000], world[0x800];
static void* levels[8]; static float loc[3];
static BYTE light[0xC8];
typedef void (*PFN_Set)(BYTE*, BYTE*, BYTE*, BYTE*, float*, BYTE*, bool);
static PFN_Set Set;
static float& F(BYTE* p, int o) { return *(float*)(p + o); }
static double& Last() { return *(double*)light; }
// one update; true = the game wants a new picture now (and "takes" it)
static bool Update(double secondsLater)
{
    Last() -= secondsLater;
    Set(ctrl, comp, sett, light, loc, all_, false);
    const bool r = light[0x20] != 0; light[0x20] = 0;
    return r;
}
static void Start()
{
    memset(ctrl, 0, sizeof(ctrl)); memset(comp, 0, sizeof(comp)); memset(sett, 0, sizeof(sett)); memset(light, 0, sizeof(light));
    ctrl[0x239] = 1; F(ctrl, 0xB68) = 3.f;
    sett[0] = 1; F(sett, 0x14) = 150000.f;
    *(void**)(comp + 0xA8) = world; *(void**)(world + 0x148) = levels; *(int*)(world + 0x150) = 3;
    for (int i = 0; i < 8; ++i) levels[i] = world + i * 16;
    for (int o = 0x80; o <= 0xBC; o += 4) F(light, o) = 0.5f;
    *(UINT64*)(light + 0x78) = 77; loc[0] = loc[1] = loc[2] = 1000.f;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) { printf("usage: skytimertest <Medium-Win64-Shipping.exe>\n"); return 2; }
    HMODULE m = LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES);
    if (!m) { printf("can't map %s (%lu)\n", argv[1], GetLastError()); return 2; }
    BYTE* B = (BYTE*)m; BYTE* f = NULL;
    const char* why = SkyTimerFind(B, &f);
    if (why || f - B != 0xF29DC0) { printf("%s\n", why ? why : "found, but not the exe this test knows"); return 1; }
    Ok(true, "the function is found where the disassembly has it");
    MH_Initialize();
    void* d;
    const UINT stubs[] = { 0x24E8650u, 0x250F830u, 0x250FA70u, 0x24C3580u, 0x24C34E0u, 0x24C55E0u, 0x250EFE0u, 0x250F040u, 0x2486BA0u };
    for (UINT rva : stubs)   // what it does to the component
        if (!Hook(B + rva, (void*)Nop, &d)) { printf("stub %X failed\n", rva); return 2; }
    DWORD old; LARGE_INTEGER q; QueryPerformanceFrequency(&q); QueryPerformanceCounter(&g_q0);
    VirtualProtect(B + 0x33D7970, 8, PAGE_READWRITE, &old); *(void**)(B + 0x33D7970) = (void*)QueryPerformanceCounter;
    VirtualProtect(B + 0x483F148, 8, PAGE_READWRITE, &old); *(double*)(B + 0x483F148) = 1.0 / q.QuadPart;
    VirtualProtect(B + 0x4870656, 1, PAGE_READWRITE, &old); B[0x4870656] = 0;
    Set = (PFN_Set)f;

    printf("-- the game as it is\n");
    Start(); Update(0);
    int n = 0; for (int i = 0; i < 20; ++i) n += Update(3.1);
    Ok(n == 20, "20 times 3 seconds with nothing changed: 20 new pictures");
    n = 0; for (int i = 0; i < 20; ++i) n += Update(0.1);
    Ok(n == 0, "between them none");

    SkyTimerInitAt(B, Log, Hook);
    printf("-- with the fix\n");
    Start();
    Ok(Update(0), "the first picture is taken");
    Ok(!Update(2.9), "not before the 3 seconds");
    n = 0; for (int i = 0; i < 5; ++i) n += Update(3.1);
    Ok(n == 1, "one more when the levels have settled");
    n = 0; for (int i = 0; i < 200; ++i) n += Update(3.1);
    Ok(n == 0, "then 200 times 3 seconds with nothing changed: none");
    loc[0] += 100000; n = 0; for (int i = 0; i < 5; ++i) n += Update(3.1);
    Ok(n == 0, "walking two thirds of the distance the sky starts at: none");
    loc[0] += 60000; n = 0; for (int i = 0; i < 5; ++i) n += Update(3.1);
    Ok(n == 1, "further than that distance: one");
    levels[3] = world + 999; *(int*)(world + 0x150) = 4; n = Update(3.1);
    Ok(n == 0, "a level added: not at once");
    levels[4] = world + 998; *(int*)(world + 0x150) = 5; n = Update(3.1);
    Ok(n == 0, "another one: still not");
    n = 0; for (int i = 0; i < 5; ++i) n += Update(3.1);
    Ok(n == 1, "then one picture for both");
    void* t = levels[0]; levels[0] = levels[1]; levels[1] = t; Ok(!Update(3.1), "the same levels in another order: none");
    levels[1] = world + 555; n = 0; for (int i = 0; i < 5; ++i) n += Update(3.1);
    Ok(n == 1, "one level swapped for another: one");
    F(light, 0x90) += 0.04f; n = 0; for (int i = 0; i < 5; ++i) n += Update(3.1);
    Ok(n == 1, "a small colour change (less than the game calls big): one, at the next 3 seconds");
    F(light, 0x90) += 0.3f; Ok(Update(0.2), "a big colour change: at once, as the game does it");
    Ok(!Update(3.1) && !Update(3.1), "and no second one");
    n = 0; for (int i = 0; i < 40; ++i) { F(light, 0x80) += 0.02f; n += Update(1.0); }
    Ok(n >= 4, "a sky that slowly gets brighter keeps getting new pictures"); printf("      %d in 40 s\n", n);
    for (int i = 0; i < 4; ++i) Update(3.1);
    *(int*)(light + 0xC0) = 5; g_building = 3; n = 0; for (int i = 0; i < 4; ++i) n += Update(3.1);
    g_building = 0; const int n2 = Update(3.1) + Update(3.1) + Update(3.1);
    printf("      %d while building, %d after\n", n, n2);
    Ok(n == 1 && n2 == 1, "a picture while shaders are being built: one more, when they are done");
    ctrl[0x239] = 0; n = 0; for (int i = 0; i < 3; ++i) n += Update(3.1);
    Ok(n == 3, "not in play: as the game does it"); ctrl[0x239] = 1;
    *(void**)(comp + 0xA8) = (void*)0x1234; Ok(Update(3.1), "a world that can't be read: as the game does it"); *(void**)(comp + 0xA8) = world;
    light[0x21] = 0; Ok(Update(0), "a sky light new to the game: at once");
    sett[0] = 0; Ok(!Update(3.1), "a hidden sky light: none, as the game does it");
    printf(s_fail ? "\n%d FAILED\n" : "\nALL PASSED\n", s_fail);
    return s_fail ? 1 : 0;
}
