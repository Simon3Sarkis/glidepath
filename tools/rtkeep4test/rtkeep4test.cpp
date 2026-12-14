// Offline test of rtkeep4.cpp: maps The Medium's exe (nothing of it is started) and runs its REAL code for the material
// ray tracing pipeline's request, the hit group lookup and the binding of a light's shader, around a made-up pipeline
// cache whose builds take as long as the test says. First as it is, then with the hooks.
// Any other exe: only tells whether the functions are found.
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <vector>
#include "../../third_party/minhook/include/MinHook.h"
typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void*, void*, void**);
const char* RtKeep4Find(BYTE* base, BYTE* (&f)[5]);
void RtKeep4InitAt(BYTE* base, PFN_Log log, PFN_Hook hook);
static int s_fail, s_logs;
static void Log(const char* f, ...) { if (++s_logs > 14) return; va_list a; va_start(a, f); printf("    log: "); vprintf(f, a); printf("\n"); va_end(a); }
static void Ok(bool c, const char* w) { printf("%s  %s\n", c ? "PASS" : "FAIL", w); if (!c) ++s_fail; }

struct Shader { BYTE pad[0x18]; UINT32 hash[5]; BYTE tail[0x20]; };
static Shader* Mk(UINT32 id) { Shader* s = (Shader*)calloc(1, sizeof(Shader)); for (int i = 0; i < 5; ++i) s->hash[i] = id * 2654435761u + i * 7919u; return s; }
struct Map { BYTE* el; int num, max; BYTE pad0[0x24]; int nfree; UINT32 inl[2]; int* buckets; int nb; };
static_assert(offsetof(Map, nfree) == 0x34 && offsetof(Map, buckets) == 0x40 && offsetof(Map, nb) == 0x48, "map layout");
static void Fill(Map* m, Shader** s, int n)
{
    memset(m, 0, sizeof(*m)); m->el = (BYTE*)calloc(n + 1, 0x20); m->num = m->max = n; m->nb = 1024; m->buckets = (int*)malloc(4096); memset(m->buckets, 0xFF, 4096);
    for (int i = 0; i < n; ++i) { BYTE* e = m->el + i * 0x20; memcpy(e, s[i]->hash, 20); *(int*)(e + 0x14) = i; int& b = m->buckets[s[i]->hash[0] & 1023]; *(int*)(e + 0x18) = b; b = i; }
}
struct Init { UINT32 payload; BYTE flag, pad[3]; UINT64 rg, ms, hg, cs; BYTE partial, p1[7]; void* base; Shader** rgT; int rgN, p2; Shader** msT; int msN, p3; Shader** hgT; int hgN, p4; Shader** csT; int csN, p5; };
static_assert(offsetof(Init, partial) == 0x28 && offsetof(Init, rgT) == 0x38 && offsetof(Init, hgT) == 0x58 && offsetof(Init, csT) == 0x68 && sizeof(Init) == 0x78, "request layout");
struct Pipe { BYTE b[0x200]; Init sig; bool ready; std::vector<Shader*>* cs; };
static std::vector<Pipe*> g_cache; static int g_waits, g_builds;
static bool Same(const Init& a, const Init& b) { return a.payload == b.payload && a.flag == b.flag && !memcmp(&a.rg, &b.rg, 32); }
static Pipe* Cached(const Init& i) { for (Pipe* p : g_cache) if (Same(p->sig, i)) return p; return NULL; }
static void* __fastcall MockGet(void*, Init* in, UINT32 flags)
{
    Pipe* p = Cached(*in);
    if (!p) { p = (Pipe*)calloc(1, sizeof(Pipe)); p->sig = *in; p->cs = new std::vector<Shader*>(in->csT, in->csT + in->csN); Fill((Map*)(p->b + 0x30), in->hgT, in->hgN); g_cache.push_back(p); ++g_builds; }
    if (p->ready) return p;
    if (flags & 1) return NULL;
    ++g_waits; p->ready = true; return p;
}
static void* __fastcall MockBySig(Init* sig) { Pipe* p = Cached(*sig); return p && p->ready ? p : NULL; }
static void Finish() { for (Pipe* p : g_cache) p->ready = true; }
static void Jmp(BYTE* at, void* to) { DWORD o; VirtualProtect(at, 14, PAGE_EXECUTE_READWRITE, &o); at[0] = 0xFF; at[1] = 0x25; *(UINT32*)(at + 2) = 0; *(void**)(at + 6) = to; VirtualProtect(at, 14, o, &o); FlushInstructionCache(GetCurrentProcess(), at, 14); }
static BYTE *g_get, *g_sig;
static bool Hook(void* t, void* d, void** o)
{
    if (t == g_get) { *o = (void*)MockGet; Jmp(g_get, d); return true; }      // the made-up cache stands where the engine's was
    if (t == g_sig) { *o = (void*)MockBySig; Jmp(g_sig, d); return true; }
    return MH_CreateHook(t, d, o) == MH_OK && MH_EnableHook(t) == MH_OK;
}
struct In { void* entry; BYTE* view; Init* req; Shader** defHit; void* cmd; void* out; };
extern "C" void RunSite4(In*); extern "C" void SiteExit4();

static BYTE* B; static BYTE* g_f[5]; static BYTE g_view[0x4000], g_state[0x2000], g_cmd[0x100], g_arena[0x10000];
static Shader *HG[600], *CS[40], *RG[8], *MS[8], *g_def[3];
static UINT64 H(Shader** t, int n) { UINT64 h = 0x4f1a08f64cae0c3dull; for (int i = 0; i < n; ++i) h ^= *(UINT64*)t[i]->hash + (h << 6) + (h >> 2) + 0x9e3779b9; return h; }
struct Frame { std::vector<Shader*> hg, cs; int rg = 5, ms = 1; };
static int g_bad, g_empty;      // lights that got another light's shader / none
typedef void(__fastcall* PFN_Bind)(void* self, void* cmd, void* scene, Pipe* p, UINT32 index, UINT32 slot);
static Pipe* Draw(const Frame& f)          // one frame: the request, then each light's shader by its place in this frame's list
{
    std::vector<Shader*> hg = f.hg, cs = f.cs; for (Shader* d : g_def) hg.push_back(d);
    Init i = {}; i.payload = 64; i.flag = 1; i.rgT = RG; i.rgN = f.rg; i.msT = MS; i.msN = f.ms; i.hgT = hg.data(); i.hgN = (int)hg.size(); i.csT = cs.data(); i.csN = (int)cs.size();
    i.rg = H(i.rgT, i.rgN); i.ms = H(i.msT, i.msN); i.hg = H(i.hgT, i.hgN); i.cs = H(i.csT, i.csN);
    In in = { g_f[4], g_view, &i, g_def, g_cmd }; RunSite4(&in);
    Pipe* p = (Pipe*)in.out; if (!p) { ++g_bad; return NULL; }
    for (int k = 0; k < (int)cs.size(); ++k)
    {
        static BYTE layout[0x20], self[0x80]; *(void**)(self + 0x10) = NULL; *(void**)self = layout; *(UINT16*)(self + 0x72) = 8;   // no bindings of its own
        *(BYTE**)(g_cmd + 0x30) = g_arena; *(BYTE**)(g_cmd + 0x38) = g_arena + sizeof(g_arena); void* link = NULL; *(void**)(g_cmd + 8) = &link;
        ((PFN_Bind)g_f[3])(self, g_cmd, NULL, p, k, 100 + k);
        BYTE* c = (BYTE*)link;
        if (!c) { ++g_empty; for (Shader* s : *p->cs) if (!memcmp(s->hash, cs[k]->hash, 20)) ++g_bad; continue; }   // left out although the pipeline has it
        const int at = *(int*)(c + 0x30);
        if (*(int*)(c + 0x24) != 100 + k || at < 0 || at >= (int)p->cs->size() || memcmp((*p->cs)[at]->hash, cs[k]->hash, 20)) ++g_bad;
    }
    return p;
}
static void Reset() { g_cache.clear(); memset(g_state, 0, sizeof(g_state)); g_waits = g_builds = g_bad = g_empty = 0; }
static int Walk(const char* what)         // light functions and materials come and go
{
    Reset(); Frame f; f.cs.assign(CS, CS + 2); f.hg.assign(HG, HG + 60); int n = 60; srand(5);
    for (int k = 0; k < 3000; ++k)
    {
        if (k % 100 == 50) f.cs.insert(f.cs.begin() + rand() % (f.cs.size() + 1), CS[2 + (k / 100) % 38]);   // a level with a patterned light, anywhere in the list
        if (k % 100 == 90) f.cs.erase(f.cs.begin() + rand() % f.cs.size());
        if (k % 37 == 0 && n < 590) f.hg.push_back(HG[n++]);
        Draw(f); if (k % 5 == 4) Finish();
    }
    printf("    %s: 3000 frames, %d pipelines built, frames that waited: %d, a light without its shader for a frame: %d, wrong shaders: %d\n", what, g_builds, g_waits, g_empty, g_bad);
    return g_bad ? -1 : g_waits;
}
int main(int c, char** v)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (c < 2) { printf("usage: rtkeep4test <Medium-Win64-Shipping.exe>\n"); return 2; }
    B = (BYTE*)LoadLibraryExA(v[1], NULL, DONT_RESOLVE_DLL_REFERENCES);
    if (!B) { printf("can't map %s (%lu)\n", v[1], GetLastError()); return 2; }
    const char* why = RtKeep4Find(B, g_f);
    if (why || g_f[4] - B != 0x1939D7E) { printf("%s\n", why ? why : "found, but not the exe this test knows"); return 1; }
    Ok(g_f[0] - B == 0x1F11E70 && g_f[1] - B == 0x1F13150 && g_f[2] - B == 0x1F10A40 && g_f[3] - B == 0x180B610, "all four functions are found where the disassembly has them");
    MH_Initialize(); DWORD o;
    for (int i = 0; i < 600; ++i) HG[i] = Mk(1000 + i);
    for (int i = 0; i < 40; ++i) CS[i] = Mk(5000 + i);
    for (int i = 0; i < 8; ++i) { RG[i] = Mk(7000 + i); MS[i] = Mk(8000 + i); }
    for (int i = 0; i < 3; ++i) g_def[i] = Mk(9001 + i);
    *(BYTE**)(g_view + 0x15C0) = g_state;
    VirtualProtect(B + 0x4954F98, 4, PAGE_READWRITE, &o); *(int*)(B + 0x4954F98) = 1;          // r.RayTracing.NonBlockingPipelineCreation=1
    { BYTE* t = B + 0x3350E3D; t = t + 6 + *(INT32*)(t + 2); VirtualProtect(t, 8, PAGE_READWRITE, &o); *(void**)t = (void*)memset; }
    Jmp(g_f[4] + 300, (void*)SiteExit4);
    g_get = g_f[0]; g_sig = g_f[1]; BYTE s0[14], s1[14]; memcpy(s0, g_get, 14); memcpy(s1, g_sig, 14);

    printf("-- the game as it is\n");
    Jmp(g_get, (void*)MockGet); Jmp(g_sig, (void*)MockBySig);
    const int before = Walk("without the fix");
    Ok(before >= 40, "the game's own code waits when a light function comes or goes (the stutter, reproduced)");

    printf("-- with the fix\n");
    VirtualProtect(g_get, 14, PAGE_EXECUTE_READWRITE, &o); memcpy(g_get, s0, 14); VirtualProtect(g_sig, 14, PAGE_EXECUTE_READWRITE, &o); memcpy(g_sig, s1, 14);
    RtKeep4InitAt(B, Log, Hook);
    Ok(Walk("with the fix") == 1, "only the very first pipeline is waited for, and no light ever gets another light's shader");

    Reset(); Frame f; f.cs.assign(CS, CS + 2); f.hg.assign(HG, HG + 50);
    Pipe* a = Draw(f); Draw(f); Ok(a && a->ready && g_waits == 1, "first pipeline: made the normal way");
    f.cs.erase(f.cs.begin()); Pipe* p = Draw(f);                                             // mark 4 of run 3
    Ok(p == a && g_waits == 1 && !g_bad && !g_empty, "the first of two light functions goes: no wait, the other one keeps its own shader");
    Ok(Same(*(Init*)(g_state + 0xD20), a->sig), "the engine keeps the finished pipeline as its stand-in");
    p = Draw(f); Ok(p == a && g_waits == 1, "still building: still the finished one");
    Finish(); p = Draw(f); Ok(p && p != a && p->cs->size() == 1 && !g_bad, "built: the new pipeline is used"); Pipe* b = p; Draw(f);
    f.cs.insert(f.cs.begin(), CS[7]); p = Draw(f); Ok(p == b && g_waits == 1 && g_empty == 1 && !g_bad, "a new light function: left out for now, the old one right");
    f.hg.push_back(HG[300]); p = Draw(f); Ok(p == b && g_waits == 1 && !g_bad, "a new material while that builds: no wait");
    Finish(); p = Draw(f); Ok(p && p->cs->size() == 2 && p->sig.hgN == 54 && !g_bad, "then the new pipeline"); b = p; g_empty = 0; Draw(f); Ok(!g_empty, "every light has its shader again");
    f.hg.push_back(HG[301]); p = Draw(f); Ok(p == b && g_waits == 1 && !g_bad && !g_empty, "only a new material: the engine's own way, the lights untouched");
    Finish(); Draw(f); Draw(f);
    f.cs.clear(); p = Draw(f); Ok(p && g_waits == 1, "the last light function goes: no wait"); Finish(); Draw(f); Draw(f);
    f.cs.push_back(CS[9]); p = Draw(f); Ok(p && g_waits == 1 && !g_bad, "the first one comes: no wait"); Finish(); Draw(f); Draw(f);
    int w = g_waits; f.rg = 4; f.cs.push_back(CS[10]); Draw(f); Ok(g_waits == w + 1, "other ray generation shaders: the engine's normal way"); Draw(f);
    w = g_waits; f.ms = 2; f.cs.push_back(CS[11]); Draw(f); Ok(g_waits == w + 1, "other miss shaders: the engine's normal way"); Draw(f);
    w = g_waits; Shader* od = g_def[1]; g_def[1] = Mk(9999); f.cs.push_back(CS[12]); Draw(f); g_def[1] = od; Ok(g_waits == w + 1, "another default hit shader: the engine's normal way"); Draw(f); Finish(); Draw(f); Draw(f);
    w = g_waits; g_cache.clear(); f.cs.push_back(CS[13]); Draw(f); Ok(g_waits == w + 1, "the finished pipeline is gone from the cache: the engine's normal way");
    w = g_waits; *(int*)(B + 0x4954F98) = 0; f.cs.push_back(CS[14]); Draw(f); Ok(g_waits == w + 1 && !g_bad, "the engine's own \"don't wait\" switched off: the engine's normal way");
    printf(s_fail ? "\n%d FAILED\n" : "\nALL PASSED\n", s_fail);
    return s_fail;
}
