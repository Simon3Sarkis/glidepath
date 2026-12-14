// ============================================================================
//  duringtest - does the compute build-ahead get done during a game's own
//  shader compile screen? ([Shaders] AheadDuringCompile, 0.7.10)
// ----------------------------------------------------------------------------
//  A small "game" like Black Myth: Wukong's first launch (2026-12-14): it makes
//  a few compute pipelines (Glidepath learns their layout), then compiles
//  graphics pipelines on low-priority threads for a while (the compile screen)
//  and shows frames meanwhile, then "plays": its drawing thread asks for
//  compute pipelines whose shaders are in glidepath_compute_shaders.bin. Every
//  one the build-ahead didn't finish is compiled right there, on that thread.
//
//    duringtest.exe <screen seconds> <shaders in the file> <seed> [screen threads]
//    winmm.dll + glidepath.ini beside it; the shader file is written here.
//  Prints how many of the play pipelines the drawing thread had to wait for.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <dxcapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <vector>
#include <atomic>

static double g_freq;
static double NowMs() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart * 1000.0 / g_freq; }

static ID3DBlob* Compile(const char* src, const char* target)
{
    ID3DBlob* b = NULL; ID3DBlob* e = NULL;
    if (FAILED(D3DCompile(src, strlen(src), NULL, NULL, NULL, "main", target, D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &b, &e)))
    { printf("shader compile failed: %s\n", e ? (const char*)e->GetBufferPointer() : "?"); exit(3); }
    return b;
}
// DirectX 12 (DXIL) compute shaders of two kinds, each kind with its own resource bindings, as a game has many:
// Glidepath learns a kind's layout from the game's own pipelines and builds the file's shaders of that kind with it.
static DxcCreateInstanceProc g_dxc;
static IDxcBlob* ComputeVariant(IDxcCompiler3* c, int seed, int n)
{
    char src[900];
    _snprintf_s(src, sizeof(src), _TRUNCATE,
        "cbuffer C : register(b0) { float4 k; };\n"
        "Texture2D<float4> i : register(t0);\n%s"
        "RWTexture2D<float4> o : register(u0);\n"
        "[numthreads(8,8,1)] void main(uint3 id : SV_DispatchThreadID)\n"
        "{ float4 v = i[id.xy] * k%s; for (int n = 0; n < %d; ++n) v = v * %d.5 + sin(v * %d.25 + %d); o[id.xy] = v + %d; }\n",
        n & 1 ? "Texture2D<float4> j : register(t1);\n" : "", n & 1 ? " + j[id.xy]" : "", 3 + n % 5, 1 + n % 97, 1 + seed % 89, n, seed);
    DxcBuffer buf = { src, strlen(src), CP_UTF8 }; LPCWSTR args[] = { L"-T", L"cs_6_0", L"-E", L"main" };
    IDxcResult* r = NULL; IDxcBlob* o = NULL; HRESULT st = E_FAIL;
    if (FAILED(c->Compile(&buf, args, 4, NULL, IID_PPV_ARGS(&r))) || FAILED(r->GetStatus(&st)) || FAILED(st) || FAILED(r->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&o), NULL)) || !o)
    { printf("compute shader %d didn't compile\n", n); exit(3); }
    r->Release();
    return o;
}
static ID3DBlob* PixelVariant(int seed, int n)
{
    char src[500];
    _snprintf_s(src, sizeof(src), _TRUNCATE,
        "float4 main(float4 p : SV_Position) : SV_Target\n"
        "{ float4 v = p * %d.125; for (int n = 0; n < %d; ++n) v = v * %d.5 + cos(v * %d.25 + %d); return v + %d; }\n",
        1 + seed % 83, 3 + n % 6, 1 + n % 101, 1 + n % 13, n, seed);
    return Compile(src, "ps_5_0");
}

static std::vector<IDxcBlob*> g_cs;        // [0..learn) learning shaders, then the file's; odd ones are the second kind
static std::vector<ID3DBlob*> g_pix;       // one for each pipeline of the compile screen
static int g_seed;
static std::atomic<LONG> g_next{ 0 };
static DWORD WINAPI CompileThread(LPVOID)
{
    IDxcCompiler3* c = NULL; if (FAILED(g_dxc(CLSID_DxcCompiler, IID_PPV_ARGS(&c)))) { printf("no shader compiler\n"); exit(3); }
    for (;;)
    {
        LONG i = g_next++, nc = (LONG)g_cs.size();
        if (i >= nc + (LONG)g_pix.size()) return 0;
        if (i < nc) g_cs[i] = ComputeVariant(c, g_seed, i); else g_pix[i - nc] = PixelVariant(g_seed, i - nc);
    }
}

static ID3D12Device* g_dev; static ID3D12RootSignature* g_rs; static ID3D12RootSignature* g_rs2; static ID3DBlob* g_vs; static std::atomic<LONG> g_pixNext{ 0 };
static std::atomic<bool> g_screen{ true }; static std::atomic<LONG> g_screenMade{ 0 }, g_screenFailed{ 0 };
static DWORD WINAPI ScreenThread(LPVOID p)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // as Unreal's pipeline precompile threads
    for (; g_screen; )
    {
        LONG n = g_pixNext++; if (n >= (LONG)g_pix.size()) return 0;   // out of shaders: the screen ends early (printed)
        ID3DBlob* ps = g_pix[n];
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = g_rs;
        d.VS = { g_vs->GetBufferPointer(), g_vs->GetBufferSize() }; d.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
        d.SampleMask = ~0u;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1; d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
        ID3D12PipelineState* pso = NULL;
        if (SUCCEEDED(g_dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso))) && pso) { pso->Release(); ++g_screenMade; }
        else ++g_screenFailed;
    }
    return 0;
}

int main(int c, char** v)
{
    if (c < 4) { printf("duringtest.exe <screen seconds> <shaders in the file> <seed> [screen threads]\n"); return 1; }
    int secs = atoi(v[1]), nFile = atoi(v[2]); g_seed = atoi(v[3]); int nScreen = c > 4 ? atoi(v[4]) : 8;
    const int nLearn = 12, nPlay = 200;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_freq = (double)f.QuadPart;

    // the shaders, and the file a player's own game files would give
    HMODULE dx = LoadLibraryA(".\\dxcompiler.dll"); g_dxc = dx ? (DxcCreateInstanceProc)GetProcAddress(dx, "DxcCreateInstance") : NULL;
    if (!g_dxc) { printf("no dxcompiler.dll here\n"); return 1; }
    g_cs.resize(nLearn + nFile + 2); g_pix.resize((size_t)secs * 1500);   // a new pixel shader for every pipeline of the screen
    HANDLE ct[16]; for (int i = 0; i < 16; ++i) ct[i] = CreateThread(NULL, 0, CompileThread, NULL, 0, NULL);
    WaitForMultipleObjects(16, ct, TRUE, INFINITE);
    {
        FILE* fp = NULL; fopen_s(&fp, "glidepath_compute_shaders.bin", "wb"); if (!fp) return 4;
        UINT32 n = (UINT32)nFile + 2; fwrite("GPCS", 4, 1, fp); fwrite(&n, 4, 1, fp);
        for (int i = 0; i < nFile + 2; ++i) { UINT32 s = (UINT32)g_cs[nLearn + i]->GetBufferSize(); fwrite(&s, 4, 1, fp); fwrite(g_cs[nLearn + i]->GetBufferPointer(), s, 1, fp); }
        fclose(fp);
    }
    g_vs = Compile("float4 main(uint i : SV_VertexID) : SV_Position { return float4((i << 1 & 2) * 2.0 - 1.0, (i & 2) * 2.0 - 1.0, 0, 1); }", "vs_5_0");

    if (!LoadLibraryA(".\\winmm.dll")) { printf("no winmm.dll here\n"); return 1; }
    Sleep(3000);   // a game loads it before anything else; here its hooks need a moment to be in before the device is made
    IDXGIFactory4* fac = NULL; if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return 2;
    IDXGIAdapter1* ad = NULL; fac->EnumAdapters1(0, &ad);
    if (FAILED(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_dev)))) return 2;
    D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* q = NULL; if (FAILED(g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return 2;

    // a window and frames, so the "Ready to play" message has a game to sit on
    WNDCLASSA wc = {}; wc.lpfnWndProc = DefWindowProcA; wc.lpszClassName = "duringtestgame"; RegisterClassA(&wc);
    HWND w = CreateWindowExA(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, "duringtestgame", "Glidepath test - closes by itself", WS_POPUP, 60, 60, 960, 540, 0, 0, 0, 0);
    ShowWindow(w, SW_SHOWNOACTIVATE);
    DXGI_SWAP_CHAIN_DESC1 sd = {}; sd.Width = 960; sd.Height = 540; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc = NULL; if (FAILED(fac->CreateSwapChainForHwnd(q, w, &sd, NULL, NULL, &sc))) return 2;

    D3D12_DESCRIPTOR_RANGE rs[2] = {}; rs[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rs[0].NumDescriptors = 1; rs[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rs[1].NumDescriptors = 1;
    D3D12_ROOT_PARAMETER rp[3] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable = { 1, &rs[0] };
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[2].DescriptorTable = { 1, &rs[1] };
    D3D12_ROOT_SIGNATURE_DESC rd = {}; rd.NumParameters = 3; rd.pParameters = rp;
    ID3DBlob* rb = NULL; if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &rb, NULL))) return 2;
    if (FAILED(g_dev->CreateRootSignature(0, rb->GetBufferPointer(), rb->GetBufferSize(), IID_PPV_ARGS(&g_rs)))) return 2;
    rs[0].NumDescriptors = 2;   // the second kind reads two textures
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &rb, NULL))) return 2;
    if (FAILED(g_dev->CreateRootSignature(0, rb->GetBufferPointer(), rb->GetBufferSize(), IID_PPV_ARGS(&g_rs2)))) return 2;

    auto MakeCompute = [&](int i, double* ms) -> bool
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {}; d.pRootSignature = i & 1 ? g_rs2 : g_rs; d.CS = { g_cs[i]->GetBufferPointer(), g_cs[i]->GetBufferSize() };
        ID3D12PipelineState* pso = NULL; double t0 = NowMs();
        HRESULT hr = g_dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso)); *ms = NowMs() - t0;
        if (pso) pso->Release();
        return SUCCEEDED(hr);
    };
    double ms = 0, t0 = NowMs();
    HRESULT ph = sc->Present(1, 0); if (FAILED(ph)) printf("Present failed: 0x%08lX\n", (unsigned long)ph);
    for (int i = 0; i < nLearn; ++i) { if (!MakeCompute(i, &ms)) return 5; sc->Present(1, 0); }   // Glidepath learns the layout here

    std::vector<HANDLE> st; for (int i = 0; i < nScreen; ++i) st.push_back(CreateThread(NULL, 0, ScreenThread, (LPVOID)(INT_PTR)(i + 1), 0, NULL));
    while (NowMs() - t0 < secs * 1000.0) { MSG m; while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageA(&m); sc->Present(1, 0); }
    g_screen = false; WaitForMultipleObjects((DWORD)st.size(), st.data(), TRUE, INFINITE);
    double screenEnd = NowMs() - t0;

    // play: the drawing thread asks for pipelines from all over the file
    int waited = 0; double worst = 0, sum = 0;
    for (int k = 0; k < nPlay; ++k)
    {
        int i = nLearn + (int)((long long)k * nFile / nPlay) + (k & 1);   // both kinds
        if (!MakeCompute(i, &ms)) return 6;
        if (ms >= 1.0) ++waited;
        if (ms > worst) worst = ms; sum += ms;
        if (k % 4 == 0) sc->Present(1, 0);
    }
    printf("screen: %.1f s, %ld graphics pipelines on %d low-priority threads (%ld failed)%s\n", screenEnd / 1000.0, g_screenMade.load(), nScreen, g_screenFailed.load(),
           g_pixNext.load() >= (LONG)g_pix.size() ? " - RAN OUT OF SHADERS before its time was up" : "");
    printf("play: %d compute pipelines asked on the drawing thread | waited for (1 ms or more) %d | worst %.1f ms | in all %.0f ms\n", nPlay, waited, worst, sum);
    for (double e = NowMs() + 16000; NowMs() < e; ) { MSG m; while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageA(&m); sc->Present(1, 0); }   // the message says "Ready to play" and goes
    fflush(stdout);
    ExitProcess(0);
}
