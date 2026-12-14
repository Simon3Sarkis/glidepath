// ============================================================================
//  shapetest - does the compute build-ahead still find the engine's layout for
//  a group of shaders when a plugin made its own pipelines of that group first?
// ----------------------------------------------------------------------------
//  Black Myth: Wukong, 2026-12-14: the upscaler makes its compute pipelines in
//  the first seconds, each with a root signature of its own. Six of them shared
//  one resource "shape" with 744 of the game's shaders; Glidepath kept four
//  layouts for a shape, so the engine's own never got a place and those shaders
//  were compiled on the drawing thread in play.
//
//  A small "game": <plugins> compute pipelines, each with its own root
//  signature, then 48 or more of the engine's own (one root signature for all), then a
//  wait, then "play": the drawing thread asks for compute pipelines whose
//  shaders are in glidepath_compute_shaders.bin. Those read other texture
//  registers than the engine's first ones, so only the shape can give them their
//  layout.
//
//    shapetest.exe <plugins> <shaders in the file> <seed> [seconds to wait]
//    winmm.dll + glidepath.ini beside it; the shader file is written here.
//  Prints how many of the play pipelines the drawing thread had to wait for.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <dxcapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <vector>
#include <atomic>

static double g_freq;
static double NowMs() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart * 1000.0 / g_freq; }

// every shader: one constant buffer, one texture, one written texture - the same shape; which texture register
// it reads differs (t0 for the plugins and the engine's first ones, t1-t7 in the file)
static DxcCreateInstanceProc g_dxc;
static IDxcBlob* ComputeVariant(IDxcCompiler3* c, int seed, int n, int reg)
{
    char src[900];
    _snprintf_s(src, sizeof(src), _TRUNCATE,
        "cbuffer C : register(b0) { float4 k; };\n"
        "Texture2D<float4> i : register(t%d);\n"
        "RWTexture2D<float4> o : register(u0);\n"
        "[numthreads(8,8,1)] void main(uint3 id : SV_DispatchThreadID)\n"
        "{ float4 v = i[id.xy] * k; for (int n = 0; n < %d; ++n) v = v * %d.5 + sin(v * %d.25 + %d); o[id.xy] = v + %d; }\n",
        reg, 3 + n % 5, 1 + n % 97, 1 + seed % 89, n, seed);
    DxcBuffer buf = { src, strlen(src), CP_UTF8 }; LPCWSTR args[] = { L"-T", L"cs_6_0", L"-E", L"main" };
    IDxcResult* r = NULL; IDxcBlob* o = NULL; HRESULT st = E_FAIL;
    if (FAILED(c->Compile(&buf, args, 4, NULL, IID_PPV_ARGS(&r))) || FAILED(r->GetStatus(&st)) || FAILED(st) || FAILED(r->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&o), NULL)) || !o)
    { printf("compute shader %d didn't compile\n", n); exit(3); }
    r->Release();
    return o;
}

static std::vector<IDxcBlob*> g_cs;   // [0, first): the plugins' and the engine's first ones (t0), then the file's (t1-t7)
static int g_seed, g_first;
static std::atomic<LONG> g_next{ 0 };
static DWORD WINAPI CompileThread(LPVOID)
{
    IDxcCompiler3* c = NULL; if (FAILED(g_dxc(CLSID_DxcCompiler, IID_PPV_ARGS(&c)))) { printf("no shader compiler\n"); exit(3); }
    for (;;)
    {
        LONG i = g_next++;
        if (i >= (LONG)g_cs.size()) return 0;
        g_cs[i] = ComputeVariant(c, g_seed, i, i < g_first ? 0 : 1 + i % 7);
    }
}

int main(int c, char** v)
{
    if (c < 4) { printf("shapetest.exe <plugins> <shaders in the file> <seed> [seconds to wait]\n"); return 1; }
    int nPlug = atoi(v[1]), nFile = atoi(v[2]); g_seed = atoi(v[3]); int secs = c > 4 ? atoi(v[4]) : 20;
    // enough of the engine's own for Glidepath to start building ahead: it holds back while one in four pipelines disagrees
    const int nLearn = 48 + 4 * nPlug, nPlay = 200; g_first = nPlug + nLearn;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_freq = (double)f.QuadPart;

    HMODULE dx = LoadLibraryA(".\\dxcompiler.dll"); g_dxc = dx ? (DxcCreateInstanceProc)GetProcAddress(dx, "DxcCreateInstance") : NULL;
    if (!g_dxc) { printf("no dxcompiler.dll here\n"); return 1; }
    g_cs.resize((size_t)g_first + nFile);
    HANDLE ct[16]; for (int i = 0; i < 16; ++i) ct[i] = CreateThread(NULL, 0, CompileThread, NULL, 0, NULL);
    WaitForMultipleObjects(16, ct, TRUE, INFINITE);
    {
        FILE* fp = NULL; fopen_s(&fp, "glidepath_compute_shaders.bin", "wb"); if (!fp) return 4;
        UINT32 n = (UINT32)nFile; fwrite("GPCS", 4, 1, fp); fwrite(&n, 4, 1, fp);
        for (int i = 0; i < nFile; ++i) { UINT32 s = (UINT32)g_cs[g_first + i]->GetBufferSize(); fwrite(&s, 4, 1, fp); fwrite(g_cs[g_first + i]->GetBufferPointer(), s, 1, fp); }
        fclose(fp);
    }

    if (!LoadLibraryA(".\\winmm.dll")) { printf("no winmm.dll here\n"); return 1; }
    Sleep(3000);   // a game loads it before anything else; here its hooks need a moment to be in before the device is made
    IDXGIFactory4* fac = NULL; if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return 2;
    IDXGIAdapter1* ad = NULL; fac->EnumAdapters1(0, &ad);
    ID3D12Device* dev = NULL; if (FAILED(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)))) return 2;
    D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* q = NULL; if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return 2;
    WNDCLASSA wc = {}; wc.lpfnWndProc = DefWindowProcA; wc.lpszClassName = "shapetestgame"; RegisterClassA(&wc);
    HWND w = CreateWindowExA(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, "shapetestgame", "Glidepath test - closes by itself", WS_POPUP, 60, 60, 960, 540, 0, 0, 0, 0);
    ShowWindow(w, SW_SHOWNOACTIVATE);
    DXGI_SWAP_CHAIN_DESC1 sd = {}; sd.Width = 960; sd.Height = 540; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc = NULL; if (FAILED(fac->CreateSwapChainForHwnd(q, w, &sd, NULL, NULL, &sc))) return 2;

    // a root signature with room for 'srvs' textures from t0: the engine's has 8 (every shader of the file fits),
    // each plugin pipeline gets one of another size
    auto RootSig = [&](UINT srvs) -> ID3D12RootSignature*
    {
        D3D12_DESCRIPTOR_RANGE rs[2] = {}; rs[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rs[0].NumDescriptors = srvs; rs[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rs[1].NumDescriptors = 1;
        D3D12_ROOT_PARAMETER rp[3] = {};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable = { 1, &rs[0] };
        rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[2].DescriptorTable = { 1, &rs[1] };
        D3D12_ROOT_SIGNATURE_DESC rd = {}; rd.NumParameters = 3; rd.pParameters = rp;
        ID3DBlob* rb = NULL; ID3D12RootSignature* o = NULL;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &rb, NULL)) || FAILED(dev->CreateRootSignature(0, rb->GetBufferPointer(), rb->GetBufferSize(), IID_PPV_ARGS(&o)))) { printf("no root signature\n"); exit(2); }
        return o;
    };
    ID3D12RootSignature* engine = RootSig(8);
    auto MakeCompute = [&](int i, ID3D12RootSignature* rs, double* ms) -> bool
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {}; d.pRootSignature = rs; d.CS = { g_cs[i]->GetBufferPointer(), g_cs[i]->GetBufferSize() };
        ID3D12PipelineState* pso = NULL; double t0 = NowMs();
        HRESULT hr = dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso)); *ms = NowMs() - t0;
        if (pso) pso->Release();
        return SUCCEEDED(hr);
    };
    double ms = 0, t0 = NowMs();
    sc->Present(1, 0);
    for (int i = 0; i < nPlug; ++i) { if (!MakeCompute(i, RootSig(20 + i), &ms)) return 5; sc->Present(1, 0); }      // the plugin, first
    for (int i = 0; i < nLearn; ++i) { if (!MakeCompute(nPlug + i, engine, &ms)) return 5; sc->Present(1, 0); }       // the engine's own: Glidepath learns the layout here
    while (NowMs() - t0 < secs * 1000.0) { MSG m; while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageA(&m); sc->Present(1, 0); }

    // play: the drawing thread asks for pipelines from all over the file
    int waited = 0; double worst = 0, sum = 0;
    for (int k = 0; k < nPlay; ++k)
    {
        int i = g_first + (int)((long long)k * nFile / nPlay);
        if (!MakeCompute(i, engine, &ms)) return 6;
        if (ms >= 1.0) ++waited;
        if (ms > worst) worst = ms; sum += ms;
        if (k % 4 == 0) sc->Present(1, 0);
    }
    printf("play: %d compute pipelines asked on the drawing thread, %d plugin pipelines made first | waited for (1 ms or more) %d | worst %.1f ms | in all %.0f ms\n", nPlay, nPlug, waited, worst, sum);
    for (double e = NowMs() + 3000; NowMs() < e; ) sc->Present(1, 0);
    fflush(stdout);
    ExitProcess(0);
}
