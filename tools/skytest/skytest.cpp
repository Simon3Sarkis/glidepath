// Offline test of skylight.cpp: maps Cronos' exe (nothing of it is started), runs its REAL functions for the sky light's
// readback - both passes, ReadSurfaceFloatData and the wait - with the hooks in place, around a made-up engine (RHI,
// texture, command list) and a "GPU" that writes the copy's values when the test says so. The offsets are Cronos' (the
// exe of 2026-12); other exes: "skytest <exe>" only tells whether the functions are found.
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "../../third_party/minhook/include/MinHook.h"

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void*, void*, void**);
const char* SkyLightFind(BYTE* base, BYTE* (&f)[4]);
void SkyLightInitAt(BYTE* base, PFN_Log log, PFN_Hook hook);
void SkyLightBuffer(const D3D12_HEAP_PROPERTIES* hp, void* obj);
extern __declspec(thread) int t_skyCapture;

static int s_logs;
static void Log(const char* f, ...) { if (++s_logs > 16) return; va_list a; va_start(a, f); printf("    log: "); vprintf(f, a); printf("\n"); va_end(a); }
static bool Hook(void* t, void* d, void** o) { return MH_CreateHook(t, d, o) == MH_OK && MH_EnableHook(t) == MH_OK; }
static int s_fail;
static void Ok(bool c, const char* w) { printf("%s  %s\n", c ? "PASS" : "FAIL", w); if (!c) ++s_fail; }

static BYTE* B;
static ID3D12Device* g_dev;
static int g_waits, g_created, g_freed;
// ---- the made-up engine ----
struct Obj { void** vt; LONG refs; LONG pad; void* x[2]; ID3D12Resource* res; };   // FD3D12Resource: refs +8, resource +20h
static void ObjDtor(Obj* o, int) { ++g_freed; o->res->Release(); memset(o, 0xDD, sizeof(*o)); free(o); }
static void* g_objVt[4] = { (void*)ObjDtor };
struct Copy { UINT16* map; ID3D12Resource* res; };   // what the GPU still has to write
static Copy g_copies[4096]; static int g_nCopies;
static int __fastcall CreateBuffer(void* adapter, int heapType, UINT, UINT, UINT64 size, Obj** out)
{
    if (heapType != D3D12_HEAP_TYPE_READBACK) printf("heap type %d\n", heapType);
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = size; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = NULL;
    HRESULT hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&r));
    if (FAILED(hr)) return hr;
    if (t_skyCapture) SkyLightBuffer(&hp, r);                // what glidepath.cpp's hook does
    Obj* o = (Obj*)calloc(1, sizeof(Obj)); o->vt = g_objVt; o->refs = 1; o->res = r; ++g_created;
    *out = o;
    Copy& c = g_copies[g_nCopies++]; c.res = r; r->AddRef(); r->Map(0, NULL, (void**)&c.map);
    return 0;
}
static UINT16 g_px[36];                                      // the texture's texels now
static UINT16 g_pend[4096][36];
static void __fastcall RunCopy(void*, void*) { memcpy(g_pend[g_nCopies - 1], g_px, sizeof(g_px)); }   // the copy is recorded with the texels of now
static int g_gpuDone;
static void GpuCatchUp() { for (; g_gpuDone < g_nCopies; ++g_gpuDone) { memcpy(g_copies[g_gpuDone].map, g_pend[g_gpuDone], 72); g_copies[g_gpuDone].res->Release(); } }
static void (*o_IdleReal)(void*);
static void IdleInner(void*) { ++g_waits; GpuCatchUp(); }    // stands in for the per-queue wait (0x2B718D0)
static void __fastcall Nop3(void*, int, int) {}
struct Arr { UINT16* d; int num, max; };
static void __fastcall Grow(Arr* a, int) { a->d = (UINT16*)realloc(a->d, a->num * 8); a->max = a->num; }
static void __fastcall Free_(void* p) { free(p); }
static int __fastcall BytesPerPixel(int) { return 8; }
static void* __fastcall PassParams(void*, void* out) { memset(out, 0, 0x78); return out; }
static void __fastcall CopyParams(void*, void*) {}
// the RHI's function table: +4A8h what the passes call (flush, then +278h), +278h and +370h the game's own code
static void* g_rhiVt[256]; static BYTE g_rhi[0x400]; static BYTE g_adapter[0x1000], g_node[0x100], g_gpuDev[0x100];
typedef void (*PFN_Read)(void*, void*, int*, Arr*, int, int, int);
static void ReadFloat(void* rhi, void* list, void* tex, int* rect, Arr* out, int face, int arr, int mip)
{
    ((PFN_Read)g_rhiVt[0x278 / 8])(rhi, tex, rect, out, face, arr, mip);
}
static BYTE g_tex[0x400], g_dtex[0x400], g_res[0x200], g_desc[0x100]; static void* g_texVt[16];
static void* TexDesc(void*) { return g_desc; }
static void* TexBase(void*) { return g_dtex; }
// ---- the per-frame upload ----
static float g_uploaded[36];
static void* UploadInner(void*, void*, BYTE* sky, void*) { if (sky) memcpy(g_uploaded, sky + 0x30, 144); return NULL; }

typedef void (*PFN_Pass)(BYTE*, void*);
static void RunPass(UINT rva, float* out)
{
    static BYTE arena[0x10000]; BYTE cmd[0x100] = {}; BYTE pass[0x200] = {}; BYTE rdg[0x40] = {}; void* head = NULL;
    *(void**)cmd = arena; *(void**)(cmd + 8) = arena + sizeof(arena); *(void**)(cmd + 0x30) = &head;
    *(void**)(rdg + 0x10) = g_tex; *(void**)(pass + 0x1B8) = rdg; *(void**)(pass + 0x1C0) = out;
    ((PFN_Pass)(B + rva))(pass, cmd);
}
static UINT16 ToHalf(float f) { UINT32 u; memcpy(&u, &f, 4); int e = (int)((u >> 23) & 255) - 112; return (UINT16)(((u >> 16) & 0x8000) | (e <= 0 ? 0 : (e << 10)) | (e <= 0 ? 0 : ((u >> 13) & 0x3FF))); }
static float Want(int k, int c, int i) { return (i & 1 ? -1.f : 1.f) * (0.125f * (k + 1) + 0.03125f * c + 0.0625f * i); }
static void Sky(int k) { for (int i = 0; i < 9; ++i) { for (int c = 0; c < 3; ++c) g_px[i * 4 + c] = ToHalf(Want(k, c, i)); g_px[i * 4 + 3] = 0; } }
static bool Is(const float* sh, int k, float tol) { for (int c = 0; c < 3; ++c) for (int i = 0; i < 9; ++i) if (fabsf(sh[c * 12 + i] - Want(k, c, i)) > tol) return false; return true; }
typedef void* (*PFN_Upload)(void*, void*, BYTE*, void*);
static void Frame(BYTE* proxy) { ((PFN_Upload)(B + 0x28C63F0))(NULL, NULL, proxy, NULL); }

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) { printf("usage: skytest <Cronos-Win64-Shipping.exe>\n"); return 2; }
    const char* exe = argv[1];
    HMODULE m = LoadLibraryExA(exe, NULL, DONT_RESOLVE_DLL_REFERENCES);
    if (!m) { printf("can't map %s (%lu)\n", exe, GetLastError()); return 2; }
    B = (BYTE*)m;
    BYTE* f[4] = {};
    const char* why = SkyLightFind(B, f);
    if (argc > 1) { printf("%s\n", why ? why : "all four functions found"); return why ? 1 : 0; }
    Ok(!why, why ? why : "the four functions are found in the exe");
    if (why) return 1;
    Ok(f[0] - B == 0x2899510 && f[1] - B == 0x28996C0 && f[2] - B == 0x2B55090 && f[3] - B == 0x28C63F0, "at the places read from the disassembly");
    if (FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_dev)))) { printf("no D3D12 device\n"); return 2; }
    MH_Initialize();
    void* dummy;
    // the engine's helpers the functions call
    struct { UINT rva; void* to; } stubs[] = { { 0x2B979B0, (void*)CreateBuffer }, { 0x2B90AB0, (void*)RunCopy }, { 0x2CC5E40, (void*)Nop3 }, { 0x2B718D0, (void*)IdleInner },
        { 0x1B3C190, (void*)Grow }, { 0x1168CC0, (void*)Free_ }, { 0x2B9A730, (void*)BytesPerPixel }, { 0x2D2D280, (void*)PassParams }, { 0x22658D0, (void*)CopyParams },
        { 0x812EF39, (void*)(void* (*)(void*, const void*, size_t))memcpy }, { 0x812EF45, (void*)(void* (*)(void*, int, size_t))memset } };
    for (auto& s : stubs) if (!Hook(B + s.rva, s.to, &dummy)) { printf("stub %X failed\n", s.rva); return 2; }
    // a made-up RHI, texture, adapter
    g_rhiVt[0x278 / 8] = B + 0x2BA7FB0; g_rhiVt[0x370 / 8] = B + 0x2B55090; g_rhiVt[0x4A8 / 8] = (void*)ReadFloat;
    *(void***)g_rhi = g_rhiVt;
    static void* adapters[2] = { g_adapter, NULL }; *(void**)(g_rhi + 0x1A0) = adapters; *(int*)(g_rhi + 0x1A8) = 1;
    for (int i = 0; i < 33; ++i) *(void**)(g_adapter + 0x7D0 + i * 8) = g_node;
    *(UINT*)g_node = 1; *(void**)(g_node + 0x10) = g_gpuDev;
    DWORD old; VirtualProtect(B + 0xAF38578, 8, PAGE_READWRITE, &old); *(void**)(B + 0xAF38578) = g_rhi;
    BYTE* bypass = B + 0x2BA7D40 + 0x7F1CA8C; VirtualProtect(bypass, 1, PAGE_READWRITE, &old); *bypass = 1;   // run commands at once
    g_texVt[1] = (void*)TexDesc; g_texVt[6] = (void*)TexBase;
    *(void***)g_tex = g_texVt; *(void***)g_dtex = g_texVt; *(void**)(g_dtex + 0x128) = g_dtex; *(void**)(g_dtex + 0xB8) = g_res;
    *(int*)(g_res + 0x78) = *(int*)(B + 0x2BA7B44 + 0x7EF0A10); *(int*)(g_res + 0x68) = 9; *(int*)(g_res + 0x70) = 1; *(UINT16*)(g_res + 0x76) = 1;
    Hook(B + 0x28C63F0, (void*)UploadInner, &dummy);          // the upload's own work is not needed; skylight.cpp hooks on top
    MH_DisableHook(B + 0x28C63F0); MH_RemoveHook(B + 0x28C63F0);

    // first without Glidepath: the engine's code works in here, and waits
    float a0[36] = {}, avg = 0; Sky(0);
    RunPass(0x2899510, a0); Ok(Is(a0, 0, 1e-6f) && g_waits == 1, "the game's own code gives the light coefficients, with one wait");
    RunPass(0x28996C0, &avg); Ok(fabsf(avg - Want(0, 0, 0)) < 1e-6f && g_waits == 2, "and the average brightness, with one wait");
    Ok(g_created == 2 && g_freed == 2, "and frees its buffers");

    SkyLightInitAt(B, Log, [](void* t, void* d, void** o) -> bool {
        if (t == B + 0x28C63F0) { *o = (void*)UploadInner; void* x; return Hook(t, d, &x); }   // the rest of the upload needs a whole engine
        return Hook(t, d, o); });
    g_waits = 0;
    BYTE proxy[0x400] = {}, proxy2[0x400] = {};
    float comp[36] = {}, comp2[36] = {}, av = 0, av2 = 0;

    Sky(1); RunPass(0x28996C0, &av); RunPass(0x2899510, comp);
    Ok(Is(comp, 1, 1e-6f) && g_waits == 2, "first capture: done the normal way, right values");
    memcpy(proxy + 0x30, comp, 144); Frame(proxy);
    Ok(Is(g_uploaded, 1, 1e-6f), "its light is uploaded");

    g_waits = 0; int freed = g_freed, created = g_created;
    Sky(2); RunPass(0x28996C0, &av); RunPass(0x2899510, comp);
    Ok(g_waits == 0, "second capture of the same sky light: no wait");
    Ok(Is(comp, 1, 2e-5f), "the light from before stays meanwhile");
    Ok(fabsf(av - Want(1, 0, 0)) < 1e-6f, "the brightness from before stays too");
    Ok(g_created - created == 2 && g_freed == freed, "the buffers live on while the GPU has the copies to do");
    memset(proxy + 0x30, 0, 144); memcpy(proxy + 0x30, comp, 144);
    for (int i = 0; i < 3; ++i) { Frame(proxy); if (!Is(g_uploaded, 1, 2e-5f)) break; }
    Ok(Is(g_uploaded, 1, 2e-5f), "3 frames with the GPU not there yet: old light shown");
    GpuCatchUp(); Frame(proxy); Frame(proxy); Frame(proxy);
    Ok(Is(g_uploaded, 2, 1e-6f), "GPU done: the new light is shown, exactly");
    Frame(proxy); Frame(proxy);
    Ok(g_freed - freed == 2, "both buffers are freed now");
    memcpy(proxy2 + 0x30, comp, 144); Frame(proxy2);
    Ok(Is(g_uploaded, 2, 1e-6f), "a render copy made later from the component shows the new light too");

    Sky(3); RunPass(0x2899510, comp); memcpy(proxy + 0x30, comp, 144); Frame(proxy);
    Ok(Is(g_uploaded, 2, 2e-5f), "third capture: the second one's light until then (not the first one's)");
    Sky(4); RunPass(0x2899510, comp); memcpy(proxy + 0x30, comp, 144); Frame(proxy);
    Ok(Is(g_uploaded, 2, 4e-5f), "a fourth while the third is on its way: still the second one's light");
    GpuCatchUp(); for (int i = 0; i < 4; ++i) Frame(proxy);
    Ok(Is(g_uploaded, 4, 1e-6f), "then the fourth one's");

    Sky(5); RunPass(0x28996C0, &av2); RunPass(0x2899510, comp2);
    Ok(g_waits == 0, "a brand new sky light: no wait either");
    memset(proxy2, 0, sizeof(proxy2)); memcpy(proxy2 + 0x30, comp2, 144); Frame(proxy2);
    Ok(Is(g_uploaded, 4, 2e-5f), "the light last on screen is shown for it (never black)");
    GpuCatchUp(); for (int i = 0; i < 4; ++i) Frame(proxy2);
    Ok(Is(g_uploaded, 5, 1e-6f), "then its own");
    Frame(proxy); Ok(Is(g_uploaded, 4, 1e-6f), "the other sky light still has its own light");
    Frame(NULL);

    bool good = true; freed = g_freed; created = g_created;
    for (int k = 0; k < 1500; ++k)
    {
        Sky(k % 13); float* c = (k & 1) ? comp : comp2; RunPass(0x28996C0, &av); RunPass(0x2899510, c);
        BYTE* p = (k & 1) ? proxy : proxy2; memcpy(p + 0x30, c, 144); Frame(p); GpuCatchUp(); Frame(p); Frame(p); Frame(p);
        if (!Is(g_uploaded, k % 13, 1e-6f)) { good = false; printf("k=%d\n", k); break; }
        if (g_nCopies > 4000) { g_nCopies = g_gpuDone = 0; }
    }
    for (int i = 0; i < 5; ++i) Frame(proxy);
    Ok(good && g_waits == 0, "1,500 captures in a row: each ends with its own light, no waits");
    printf("      buffers made %d, freed %d\n", g_created, g_freed);
    Ok(g_created == g_freed, "and no buffer is left over");
    printf(s_fail ? "\n%d FAILED\n" : "\nALL PASSED\n", s_fail);
    return s_fail ? 1 : 0;
}
