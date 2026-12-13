// Offline test of rtkeep.cpp: maps Cronos' exe (nothing of it is started) and runs its REAL code for the material ray
// tracing pipeline's request - the check whether the last pipeline can stand in, the request, what is kept for the next
// frame, and the shader lookups - around a made-up pipeline cache whose builds take as long as the test says.
// "rtkeeptest <exe>" on another exe only tells whether the functions are found.
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <vector>
#include "../../third_party/minhook/include/MinHook.h"
typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void*, void*, void**);
const char* RtKeepFind(BYTE* base, BYTE* (&f)[5]);
void RtKeepInitAt(BYTE* base, PFN_Log log, PFN_Hook hook);

static int s_fail, s_logs;
static void Log(const char* f, ...) { if (++s_logs > 12) return; va_list a; va_start(a, f); printf("    log: "); vprintf(f, a); printf("\n"); va_end(a); }
static void Ok(bool c, const char* w) { printf("%s  %s\n", c ? "PASS" : "FAIL", w); if (!c) ++s_fail; }

struct Shader { BYTE pad[0x88]; UINT32 hash[5]; };
static Shader* Mk(UINT32 id) { Shader* s = (Shader*)calloc(1, sizeof(Shader)); for (int i = 0; i < 5; ++i) s->hash[i] = id * 2654435761u + i * 7919u; return s; }
// the engine's hash map (TMap<FSHAHash, int>): elements 20h bytes {key 14h, value, next}, +8 count, +34h free count, hash at +38h/+40h, +48h size
struct Map { BYTE* el; int num, max; BYTE pad0[0x24]; int nfree; UINT32 inl[2]; int* buckets; int nb; };
static_assert(offsetof(Map, nfree) == 0x34 && offsetof(Map, buckets) == 0x40 && offsetof(Map, nb) == 0x48, "map layout");
static void Fill(Map* m, Shader** s, int n)
{
    memset(m, 0, sizeof(*m)); m->el = (BYTE*)calloc(n + 1, 0x20); m->num = m->max = n; m->nb = 1024; m->buckets = (int*)malloc(4096); memset(m->buckets, 0xFF, 4096);
    for (int i = 0; i < n; ++i)
    {
        BYTE* e = m->el + i * 0x20; memcpy(e, s[i]->hash, 20); *(int*)(e + 0x14) = i;
        int& b = m->buckets[s[i]->hash[0] & 1023]; *(int*)(e + 0x18) = b; b = i;
    }
}
#pragma pack(push, 8)
struct Init { UINT32 attr, payload; BYTE flag; BYTE pad[7]; UINT64 rg, ms, hg, cs; UINT16 f30; BYTE p2[6]; void* base; void* layout;
              Shader** rgT; int rgN, p3; Shader** msT; int msN, p4; Shader** hgT; int hgN, p5; Shader** csT; int csN, p6; BYTE tail[8]; };
#pragma pack(pop)
static_assert(offsetof(Init, msT) == 0x58 && offsetof(Init, hgT) == 0x68 && sizeof(Init) == 0x90, "request layout");
struct Pipe { BYTE b[0x300]; Init sig; bool ready; Map* Hit() { return (Map*)(b + 0x40); } Map* Miss() { return (Map*)(b + 0xE0); } };
static std::vector<Pipe*> g_cache; static int g_waits, g_builds;
static bool SameSig(const Init& a, const Init& b) { return a.attr == b.attr && a.payload == b.payload && a.flag == b.flag && !memcmp(&a.rg, &b.rg, 32); }
static Pipe* Cached(const Init& i) { for (Pipe* p : g_cache) if (SameSig(p->sig, i)) return p; return NULL; }
static void* __fastcall MockGet(void*, Init* in, bool nb)
{
    Pipe* p = Cached(*in);
    if (!p)
    {
        p = (Pipe*)calloc(1, sizeof(Pipe)); p->sig = *in; Fill(p->Hit(), in->hgT, in->hgN); Fill(p->Miss(), in->msT, in->msN); g_cache.push_back(p); ++g_builds;
    }
    if (p->ready) return p;
    if (nb) return NULL;
    ++g_waits; p->ready = true; return p;
}
static void* __fastcall MockBySig(Init* sig) { return Cached(*sig); }
static void Finish() { for (Pipe* p : g_cache) p->ready = true; }

static void Jmp(BYTE* at, void* to) { DWORD o; VirtualProtect(at, 14, PAGE_EXECUTE_READWRITE, &o); at[0] = 0xFF; at[1] = 0x25; *(UINT32*)(at + 2) = 0; *(void**)(at + 6) = to; VirtualProtect(at, 14, o, &o); FlushInstructionCache(GetCurrentProcess(), at, 14); }
static BYTE* g_get;
static bool Hook(void* t, void* d, void** o)
{
    if (t == g_get) { *o = (void*)MockGet; Jmp(g_get, d); return true; }   // the made-up cache stands where the request's code was
    return MH_CreateHook(t, d, o) == MH_OK && MH_EnableHook(t) == MH_OK;
}
struct In { void* entry; BYTE* view; Init* req; Shader** defHit; Shader* defMiss; void* out; BYTE left[0x30]; };
extern "C" void RunSite(In*); extern "C" void SiteExit();

static BYTE* B; static BYTE* g_f[5]; static BYTE g_view[0x4000], g_scene[0x4000];
static Shader *HG[600], *MS[40], *RG[8]; static Shader* g_def[2];
static UINT64 H(Shader** t, int n) { UINT64 h = 0x4f1a08f64cae0c3dull; for (int i = 0; i < n; ++i) h ^= *(UINT64*)t[i]->hash + (h << 6) + (h >> 2) + 0x9e3779b9; return h; }
static BYTE g_noise;
struct Frame { std::vector<Shader*> ms, hg; int rg = 7; UINT64 cs = 5; };
static Pipe* Draw(const Frame& f, In* keep = NULL)           // one frame: the game's own code
{
    std::vector<Shader*> hg = f.hg; hg.push_back(g_def[0]); hg.push_back(g_def[1]); std::vector<Shader*> ms = f.ms;
    Init i = {}; i.attr = 8; i.payload = 64; i.flag = 1; memset(i.pad, ++g_noise, 7);   // the engine leaves these bytes unset
    i.rgT = RG; i.rgN = f.rg; i.msT = ms.data(); i.msN = (int)ms.size(); i.hgT = hg.data(); i.hgN = (int)hg.size();
    i.rg = H(i.rgT, i.rgN); i.ms = H(i.msT, i.msN); i.hg = H(i.hgT, i.hgN); i.cs = f.cs;
    In in = { g_f[4] - 0x13, g_view, &i, g_def, f.ms[0] }; RunSite(&in);
    if (keep) *keep = in;
    return (Pipe*)in.out;
}
typedef int (__fastcall* PFN_Index)(Pipe*, Shader*, bool);
static int MissOf(Pipe* p, Shader* s) { return ((PFN_Index)g_f[3])(p, s, true); }

static int Walk(const char* what)        // the same walk with and without the fix: lights' shaders come and go, materials too
{
    g_cache.clear(); memset(g_scene, 0, sizeof(g_scene)); g_waits = g_builds = 0;
    Frame f; f.ms.assign(MS, MS + 8); f.hg.assign(HG, HG + 350); int bad = 0, n = 350;
    for (int k = 0; k < 2000; ++k)
    {
        if (k % 100 == 50) f.ms.push_back(MS[8 + (k / 100) % 20]);       // a light function material is loaded
        if (k % 100 == 90) f.ms.pop_back();                              // and unloaded
        if (k % 37 == 0 && n < 590) f.hg.push_back(HG[n++]);             // a new surface material
        Pipe* p = Draw(f);
        if (!p) { ++bad; continue; }
        for (Shader* s : f.ms) { int i = MissOf(p, s); if (i < 0 || i >= p->sig.msN) ++bad; }   // what the light binding does with each
        if (k % 5 == 4) Finish();                                        // builds take up to 5 frames
    }
    printf("    %s: 2000 frames, %d pipelines built, frames that waited: %d, bad shader positions: %d\n", what, g_builds, g_waits, bad);
    return bad ? -1 : g_waits;
}
int main(int c, char** v)
{
    if (c < 2) { printf("usage: rtkeeptest <Cronos-Win64-Shipping.exe>\n"); return 2; }
    const char* exe = v[1];
    B = (BYTE*)LoadLibraryExA(exe, NULL, DONT_RESOLVE_DLL_REFERENCES);
    if (!B) { printf("can't map %s (%lu)\n", exe, GetLastError()); return 1; }
    if (const char* why = RtKeepFind(B, g_f)) { printf("not found: %s\n", why); return c > 1 ? 0 : 1; }
    printf("found: request +%llX, by signature +%llX, hit +%llX, miss +%llX, stretch +%llX\n", (UINT64)(g_f[0] - B), (UINT64)(g_f[1] - B), (UINT64)(g_f[2] - B), (UINT64)(g_f[3] - B), (UINT64)(g_f[4] - B));
    if (c > 1) return 0;
    MH_Initialize();
    for (int i = 0; i < 600; ++i) HG[i] = Mk(1000 + i);
    for (int i = 0; i < 40; ++i) MS[i] = Mk(5000 + i);
    for (int i = 0; i < 8; ++i) RG[i] = Mk(7000 + i);
    g_def[0] = Mk(9001); g_def[1] = Mk(9002);
    *(BYTE**)(g_view + 0x26F0) = g_scene;
    BYTE save[14]; memcpy(save, g_f[0], 14); BYTE* bs = g_f[1]; BYTE save2[14]; memcpy(save2, bs, 14);
    Jmp(g_f[4] + 309, (void*)SiteExit); Jmp(bs, (void*)MockBySig);

    printf("\nthe game as it is:\n");
    Jmp(g_f[0], (void*)MockGet);
    const int before = Walk("without the fix");
    Ok(before >= 30, "the game's own code waits when a light's shader is loaded or unloaded (the stutter, reproduced)");

    printf("\nwith the fix:\n");
    DWORD o; VirtualProtect(g_f[0], 14, PAGE_EXECUTE_READWRITE, &o); memcpy(g_f[0], save, 14);
    VirtualProtect(bs, 14, PAGE_EXECUTE_READWRITE, &o); memcpy(bs, save2, 14);
    g_get = g_f[0];
    RtKeepInitAt(B, Log, Hook);
    Jmp(bs, (void*)MockBySig);
    const int after = Walk("with the fix");
    Ok(after == 1, "only the very first pipeline (while loading) is waited for");

    // one step at a time
    g_cache.clear(); memset(g_scene, 0, sizeof(g_scene)); g_waits = 0;
    Frame f; f.ms.assign(MS, MS + 8); f.hg.assign(HG, HG + 100);
    Pipe* a = Draw(f); Draw(f);
    Ok(a && a->ready && g_waits == 1, "first pipeline: made the normal way");
    f.ms.push_back(MS[8]);
    In in; Pipe* p = Draw(f, &in);
    Ok(p == a && g_waits == 1, "a light's shader is loaded: the frame is drawn with the finished pipeline");
    Ok(SameSig(*(Init*)(g_scene + 0x1A28), a->sig), "the engine keeps the finished pipeline as its stand-in, not the unfinished one");
    Ok(MissOf(a, MS[8]) == 0 && MissOf(a, MS[3]) == 3, "the new light gets the default shader for now, the others their own");
    Ok(((PFN_Index)g_f[3])(a, MS[20], false) == -1, "a lookup that may come back empty still does");
    p = Draw(f); Ok(p == a, "still building: still the finished one");
    Finish(); p = Draw(f);
    Ok(p && p != a && MissOf(p, MS[8]) == 8, "built: the new pipeline is used, the light has its own shader");
    Pipe* b = p; Draw(f);
    f.ms.pop_back(); f.hg.push_back(HG[100]); p = Draw(f);
    Ok(p == b && g_waits == 1, "a light's shader goes while a material comes: no wait");
    Finish(); p = Draw(f); Ok(p && p != b && p->sig.hgN == 103, "then the new pipeline");
    Draw(f); int w = g_waits; f.rg = 6; f.ms.push_back(MS[9]); p = Draw(f);
    Ok(g_waits == w + 1 && p->sig.rgN == 6, "other ray generation shaders: the game's normal way");
    Draw(f); w = g_waits; f.cs = 6; f.ms.push_back(MS[10]); p = Draw(f);
    Ok(g_waits == w + 1 && p->sig.cs == 6, "other callable shaders: the game's normal way");
    Draw(f); w = g_waits; Shader* old = g_def[1]; g_def[1] = Mk(9999); f.ms.push_back(MS[11]); p = Draw(f); g_def[1] = old;
    Ok(g_waits == w + 1 && p, "another default hit shader: the game's normal way");
    Draw(f); Finish(); Draw(f); w = g_waits; g_cache.clear(); f.ms.push_back(MS[12]); p = Draw(f);
    Ok(g_waits == w + 1 && p, "the finished pipeline is gone from the cache: the game's normal way");
    printf(s_fail ? "\n%d FAILED\n" : "\nALL PASSED\n", s_fail);
    return s_fail;
}
