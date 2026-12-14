// dlsssparetest - what a mod or game does when a new view first needs DLSS, through Glidepath ([Fix] DlssSpares).
//
// RE4 with the RE4RS upscaler mod (2026-12-14): the sniper scope's picture is a 1024x1024 view of its own, and the mod makes
// a DLSS instance for it at the first look through the scope and one more on leaving it, on the drawing thread:
// NVSDK_NGX_D3D12_CreateFeature, ~25 ms each, in a game that runs at 7 ms a frame.
//
// This calls NVIDIA's library (_nvngx.dll from the driver's folder) the way such a mod does: one instance for the screen
// at "launch", then after a pause three small ones, each timed, each run once on the same picture. The pictures that
// come out are compared, so an instance Glidepath made ahead must give what one made on the spot gives.
//
//   dlsssparetest.exe <folder with nvngx_dlss.dll> [pause ms] [flags of the small ones, hex]
//   winmm.dll + glidepath.ini beside it (or neither)
//
// Other flags for the small ones than for the screen's (default: the same, 4b): no spare may be handed over then.
// At the end one small instance is let go, a second screen instance is made (a settings change) and a small one is asked
// for once more: the fourth time.
// Last line: "small instances: A ms, B ms, C ms | pictures differ by ..." Exit code 0 = all calls worked.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdio.h>
#include <math.h>
#include <string>
#include <vector>

struct ID3D11Resource;
struct NVSDK_NGX_Parameter          // NVIDIA's public interface (nvsdk_ngx_params.h), in its declared order
{
    virtual void Set(const char* name, unsigned long long v) = 0;
    virtual void Set(const char* name, float v) = 0;
    virtual void Set(const char* name, double v) = 0;
    virtual void Set(const char* name, unsigned int v) = 0;
    virtual void Set(const char* name, int v) = 0;
    virtual void Set(const char* name, ID3D11Resource* v) = 0;
    virtual void Set(const char* name, ID3D12Resource* v) = 0;
    virtual void Set(const char* name, void* v) = 0;
    virtual int Get(const char* name, unsigned long long* v) const = 0;
    virtual int Get(const char* name, float* v) const = 0;
    virtual int Get(const char* name, double* v) const = 0;
    virtual int Get(const char* name, unsigned int* v) const = 0;
    virtual int Get(const char* name, int* v) const = 0;
    virtual int Get(const char* name, ID3D11Resource** v) const = 0;
    virtual int Get(const char* name, ID3D12Resource** v) const = 0;
    virtual int Get(const char* name, void** v) const = 0;
    virtual void Reset() = 0;
};
struct NVSDK_NGX_Handle { unsigned int Id; };
struct PathList { const wchar_t* const* Path; unsigned int Length; };
struct LoggingInfo { void* Callback; int MinimumLevel; bool DisableOtherSinks; };
struct CommonInfo { PathList Paths; void* Internal; LoggingInfo Logging; };
typedef int (*PFN_InitPid)(const char*, int, const char*, const wchar_t*, ID3D12Device*, int, const CommonInfo*);
typedef int (*PFN_Params)(NVSDK_NGX_Parameter**);
typedef int (*PFN_Create)(ID3D12GraphicsCommandList*, int, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
typedef int (*PFN_Eval)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
typedef int (*PFN_Release)(NVSDK_NGX_Handle*);
typedef int (*PFN_Shutdown1)(ID3D12Device*, int*);   // the second one isn't in NVIDIA's documentation; the library writes through it

static LARGE_INTEGER F;
static double Now() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart * 1000.0 / F.QuadPart; }
static ID3D12Device* dev; static ID3D12CommandQueue* Q; static ID3D12Fence* fe; static UINT64 fv; static HANDLE ev;
static ID3D12CommandAllocator* al; static ID3D12GraphicsCommandList* cl;
static void Run() { cl->Close(); ID3D12CommandList* l = cl; Q->ExecuteCommandLists(1, &l); Q->Signal(fe, ++fv); if (fe->GetCompletedValue() < fv) { fe->SetEventOnCompletion(fv, ev); WaitForSingleObject(ev, INFINITE); } al->Reset(); cl->Reset(al, 0); }
static NVSDK_NGX_Parameter* P; static PFN_Create fCreate; static PFN_Eval fEval;

static int Make(unsigned w, unsigned h, unsigned ow, unsigned oh, int quality, NVSDK_NGX_Handle** out, double* ms, int flags = 0x4b)
{
    P->Set("CreationNodeMask", 1u); P->Set("VisibilityNodeMask", 1u);
    P->Set("Width", w); P->Set("Height", h); P->Set("OutWidth", ow); P->Set("OutHeight", oh);
    P->Set("PerfQualityValue", quality); P->Set("DLSS.Feature.Create.Flags", flags); P->Set("DLSS.Enable.Output.Subrects", 0);
    for (const char* n : { "DLSS.Hint.Render.Preset.DLAA", "DLSS.Hint.Render.Preset.Quality", "DLSS.Hint.Render.Preset.Balanced",
                           "DLSS.Hint.Render.Preset.Performance", "DLSS.Hint.Render.Preset.UltraPerformance", "DLSS.Hint.Render.Preset.UltraQuality" }) P->Set(n, 11u);
    double t0 = Now(); int r = fCreate(cl, 1, P, out); *ms = Now() - t0;
    Run();
    return r;
}
static ID3D12Resource* Tex(unsigned w, unsigned h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC d = { D3D12_RESOURCE_DIMENSION_TEXTURE2D,0,w,h,1,1,f,{1,0},D3D12_TEXTURE_LAYOUT_UNKNOWN,fl };
    ID3D12Resource* r = 0; dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, 0, IID_PPV_ARGS(&r)); return r;
}

int wmain(int c, wchar_t** v)
{
    setvbuf(stdout, 0, _IONBF, 0); QueryPerformanceFrequency(&F);
    if (c < 2) { printf("usage: dlsssparetest <folder with nvngx_dlss.dll> [pause ms]\n"); return 1; }
    int pause = c > 2 ? _wtoi(v[2]) : 3000; int smallFlags = c > 3 ? (int)wcstoul(v[3], 0, 16) : 0x4b;
    if (GetFileAttributesA(".\\winmm.dll") != INVALID_FILE_ATTRIBUTES) { if (!LoadLibraryA(".\\winmm.dll")) { printf("winmm.dll here didn't load\n"); return 1; } Sleep(2000); }
    else printf("no winmm.dll here: NVIDIA's library alone\n");
    IDXGIFactory6* fac = 0; CreateDXGIFactory1(IID_PPV_ARGS(&fac)); IDXGIAdapter1* ad = 0;
    fac->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad));
    if (FAILED(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)))) return 2;
    D3D12_COMMAND_QUEUE_DESC qd = {}; dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&Q));
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe)); ev = CreateEvent(0, 0, 0, 0);
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al)); dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, 0, IID_PPV_ARGS(&cl));

    // NVIDIA's library, from where the driver says it is
    wchar_t dir[MAX_PATH] = L""; DWORD n = sizeof(dir);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore", L"NGXPath", RRF_RT_REG_SZ, 0, dir, &n)) { printf("no NVIDIA NGX on this PC\n"); return 3; }
    std::wstring lib = std::wstring(dir) + L"\\_nvngx.dll";
    HMODULE ngx = LoadLibraryExW(lib.c_str(), 0, LOAD_WITH_ALTERED_SEARCH_PATH); if (!ngx) { printf("_nvngx.dll didn't load\n"); return 3; }
    auto fInit = (PFN_InitPid)GetProcAddress(ngx, "NVSDK_NGX_D3D12_Init_ProjectID"); auto fParams = (PFN_Params)GetProcAddress(ngx, "NVSDK_NGX_D3D12_GetCapabilityParameters");
    fCreate = (PFN_Create)GetProcAddress(ngx, "NVSDK_NGX_D3D12_CreateFeature"); fEval = (PFN_Eval)GetProcAddress(ngx, "NVSDK_NGX_D3D12_EvaluateFeature");
    auto fRelease = (PFN_Release)GetProcAddress(ngx, "NVSDK_NGX_D3D12_ReleaseFeature"); auto fDown = (PFN_Shutdown1)GetProcAddress(ngx, "NVSDK_NGX_D3D12_Shutdown1");
    auto fDestroy = (int (*)(NVSDK_NGX_Parameter*))GetProcAddress(ngx, "NVSDK_NGX_D3D12_DestroyParameters");
    if (!fInit || !fParams || !fCreate || !fEval || !fRelease || !fDown || !fDestroy) { printf("_nvngx.dll lacks a function\n"); return 3; }
    wchar_t here[MAX_PATH]; GetCurrentDirectoryW(MAX_PATH, here);
    const wchar_t* paths[1] = { v[1] }; CommonInfo ci = {}; ci.Paths.Path = paths; ci.Paths.Length = 1;
    int r = fInit("7c1e5a0b-3d42-4f8e-9a61-2b5f0c8d9e13", 0, "1.0", here, dev, 0x15, &ci);
    printf("init 0x%X\n", r); if (r != 1) return 4;
    r = fParams(&P); if (r != 1 || !P) { printf("no parameters 0x%X\n", r); return 4; }
    int have = 0; P->Get("SuperSampling.Available", &have); printf("DLSS available: %d\n", have); if (!have) return 4;

    // "launch": the instance for the screen
    NVSDK_NGX_Handle* big = 0; double ms = 0;
    r = Make(3840, 2160, 3840, 2160, 5, &big, &ms); printf("screen instance 3840x2160: 0x%X, %.1f ms\n", r, ms); if (r != 1) return 5;
    Sleep(pause);

    // the picture every small instance gets
    const unsigned S = 1024; const float col[4] = { 0.5f, 0.4f, 0.3f, 1 }, half[4] = { 0.5f, 0, 0, 0 }, none[4] = {};
    ID3D12Resource* color = Tex(S, S, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* depth = Tex(S, S, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* mv = Tex(S, S, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* outT = Tex(S, S, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* rh = 0; D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1 }; dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rh));
    D3D12_CPU_DESCRIPTOR_HANDLE at = rh->GetCPUDescriptorHandleForHeapStart();
    struct { ID3D12Resource* t; const float* c; } fill[3] = { { color, col }, { depth, half }, { mv, none } };
    for (auto& f : fill)
    {
        dev->CreateRenderTargetView(f.t, 0, at); cl->ClearRenderTargetView(at, f.c, 0, 0);
        D3D12_RESOURCE_BARRIER b = {}; b.Transition = { f.t, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE }; cl->ResourceBarrier(1, &b);
    }
    Run();
    D3D12_HEAP_PROPERTIES rb = { D3D12_HEAP_TYPE_READBACK }; const UINT pitch = S * 8; const UINT64 bytes = (UINT64)pitch * S;
    D3D12_RESOURCE_DESC bd = { D3D12_RESOURCE_DIMENSION_BUFFER,0,bytes,1,1,1,DXGI_FORMAT_UNKNOWN,{1,0},D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
    ID3D12Resource* R = 0; dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, 0, IID_PPV_ARGS(&R)); unsigned short* map = 0; R->Map(0, 0, (void**)&map);

    NVSDK_NGX_Handle* inst[3] = {}; double t[3] = {}; std::vector<unsigned short> pic[3]; bool ok = true;
    for (int i = 0; i < 3; ++i)
    {
        r = Make(S, S, S, S, 5, &inst[i], &t[i], smallFlags);
        printf("small instance %d (1024x1024): 0x%X, %.2f ms, handle %p\n", i + 1, r, t[i], (void*)inst[i]); if (r != 1) return 5;
        for (int k = 0; k < i; ++k) if (inst[k] == inst[i]) { printf("the same handle twice\n"); ok = false; }
        // run it once: a new picture ("Reset"), nothing moved
        P->Set("Color", color); P->Set("Depth", depth); P->Set("MotionVectors", mv); P->Set("Output", outT);
        P->Set("Jitter.Offset.X", 0.0f); P->Set("Jitter.Offset.Y", 0.0f); P->Set("Sharpness", 0.0f); P->Set("Reset", 1);
        P->Set("MV.Scale.X", 1.0f); P->Set("MV.Scale.Y", 1.0f); P->Set("DLSS.Pre.Exposure", 1.0f); P->Set("DLSS.Exposure.Scale", 1.0f);
        P->Set("DLSS.Render.Subrect.Dimensions.Width", S); P->Set("DLSS.Render.Subrect.Dimensions.Height", S); P->Set("FrameTimeDeltaInMsec", 7.0f);
        const float clear[4] = {}; (void)clear;
        r = fEval(cl, inst[i], P, 0); if (r != 1) { printf("running instance %d failed 0x%X\n", i + 1, r); return 6; }
        D3D12_RESOURCE_BARRIER b = {}; b.Transition = { outT, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE }; cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION sl = { outT, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }, dl = { R, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        dl.PlacedFootprint = { 0, { DXGI_FORMAT_R16G16B16A16_FLOAT, S, S, 1, pitch } }; cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, 0);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; cl->ResourceBarrier(1, &b);
        Run();
        pic[i].assign(map, map + bytes / 2);
        Sleep(400);
    }
    UINT64 nonzero = 0, differ = 0; for (size_t k = 0; k < pic[0].size(); ++k) { if (pic[0][k]) nonzero++; if (pic[0][k] != pic[2][k] || pic[1][k] != pic[2][k]) differ++; }
    if (!nonzero) { printf("the picture that came out is empty\n"); ok = false; }
    // a settings change: one small instance goes, the screen's is made anew, the small one is asked for again
    NVSDK_NGX_Handle* big2 = 0, *again = 0; double t4 = 0;
    if ((r = fRelease(inst[0])) != 1) { printf("release 0x%X\n", r); ok = false; }
    inst[0] = 0;
    r = Make(2560, 1440, 2560, 1440, 5, &big2, &ms); printf("second screen instance 2560x1440: 0x%X, %.1f ms\n", r, ms); if (r != 1) return 5;
    r = Make(S, S, S, S, 5, &again, &t4, smallFlags); printf("small instance 4, after the change: 0x%X, %.2f ms\n", r, t4); if (r != 1) return 5;
    for (auto h : { inst[1], inst[2], again, big2 }) if ((r = fRelease(h)) != 1) { printf("release 0x%X\n", r); ok = false; }
    if ((r = fRelease(big)) != 1) { printf("release 0x%X\n", r); ok = false; }
    for (const char* nm : { "Color", "Depth", "MotionVectors", "Output" }) P->Set(nm, (ID3D12Resource*)0);
    if ((r = fDestroy(P)) != 1) { printf("parameters not destroyed 0x%X\n", r); ok = false; }
    int downInfo = 0; r = fDown(dev, &downInfo); if (r != 1) { printf("shutdown 0x%X\n", r); ok = false; }
    HRESULT gone = dev->GetDeviceRemovedReason(); if (gone != S_OK) { printf("device REMOVED\n"); ok = false; }
    printf("small instances: %.2f ms, %.2f ms, %.2f ms, after a change %.2f ms | pictures: %llu values set, %llu differ between the three\n", t[0], t[1], t[2], t4, nonzero, differ);
    return ok && !differ ? 0 : 7;
}
