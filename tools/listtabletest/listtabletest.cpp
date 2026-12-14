// listtabletest.exe [seconds] - GLIDEPATH: the whole DLL against a D3D12Core that gives each command list its own
// function table (1.619 on), in a process whose other threads reuse freed memory at once, as a game's do.
// Needs beside it: winmm.dll (the build to test), glidepath.ini, D3D12\D3D12Core.dll (1.619 or newer). run_listtabletest.py
// sets that up. It also destroys a queue and makes new ones while frames go on (the GPU timer's part).
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <string>
#include <vector>
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "user32.lib")
#ifndef SYSTEM_D3D12   // listtabletest_sys.exe runs on Windows' own D3D12
extern "C" { __declspec(dllexport) extern const UINT D3D12SDKVersion = 619; __declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\"; }
#endif
#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { printf("FAILED 0x%08lX line %d: %s\n", hr_, __LINE__, #x); fflush(stdout); TerminateProcess(GetCurrentProcess(), 3); } } while (0)

static volatile LONG g_stop = 0, g_phase = 0;
static DWORD WINAPI Churn(void*)   // freed blocks of any size get new owners with text in them
{
    std::vector<char*> live(4096, nullptr); unsigned r = GetTickCount() * 2654435761u + GetCurrentThreadId();
    while (!g_stop)
    {
        for (int i = 0; i < 512; ++i)
        {
            r = r * 1664525u + 1013904223u; size_t k = (r >> 8) & 4095, n = 64 + ((r >> 4) & 8191);
            free(live[k]); live[k] = (char*)malloc(n); memset(live[k], 'A' + (r & 15), n);
        }
        if (g_phase) Sleep(1);
    }
    return 0;
}
static LONG WINAPI Crash(EXCEPTION_POINTERS* e)
{
    HMODULE m = NULL; char n[MAX_PATH] = "?";
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)e->ExceptionRecord->ExceptionAddress, &m);
    if (m) GetModuleFileNameA(m, n, MAX_PATH);
    const char* b = strrchr(n, '\\');
    printf("CRASH 0x%08lX at %s+0x%llX\n", e->ExceptionRecord->ExceptionCode, b ? b + 1 : n, (unsigned long long)((char*)e->ExceptionRecord->ExceptionAddress - (char*)m));
    fflush(stdout); TerminateProcess(GetCurrentProcess(), 2); return 0;
}
static ID3DBlob* Compile(const std::string& src, const char* entry, const char* target)
{
    ID3DBlob *b = NULL, *e = NULL;
    if (FAILED(D3DCompile(src.data(), src.size(), NULL, NULL, NULL, entry, target, 0, 0, &b, &e))) { printf("shader: %s\n", e ? (char*)e->GetBufferPointer() : "?"); exit(3); }
    return b;
}
int main(int argc, char** argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 20;
    SetUnhandledExceptionFilter(Crash);
    timeBeginPeriod(1);
    Sleep(2000);   // a game takes longer than this to make its device; Glidepath's hooks are in by then
    for (int i = 0; i < 6; ++i) CloseHandle(CreateThread(NULL, 0, Churn, NULL, 0, NULL));
    WNDCLASSA wc = {}; wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "listtabletest"; RegisterClassA(&wc);
    HWND w = CreateWindowExA(WS_EX_NOACTIVATE, "listtabletest", "listtabletest", WS_OVERLAPPEDWINDOW, 0, 0, 640, 360, NULL, NULL, wc.hInstance, NULL);   // never shown
    IDXGIFactory4* f = NULL; CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&f)));
    ID3D12Device4* d = NULL; CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d)));
    D3D12_COMMAND_QUEUE_DESC qd = {}; ID3D12CommandQueue* q = NULL; CHECK(d->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)));
    DXGI_SWAP_CHAIN_DESC1 sd = {}; sd.Width = 640; sd.Height = 360; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc1 = NULL; CHECK(f->CreateSwapChainForHwnd(q, w, &sd, NULL, NULL, &sc1)); IDXGISwapChain3* sc = NULL; CHECK(sc1->QueryInterface(IID_PPV_ARGS(&sc)));
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = 640; rd.Height = 360; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
    ID3D12Resource *rt = NULL, *ds = NULL; rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    CHECK(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, IID_PPV_ARGS(&rt)));
    rd.Format = DXGI_FORMAT_D32_FLOAT; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    CHECK(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, NULL, IID_PPV_ARGS(&ds)));
    D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.NumDescriptors = 1; ID3D12DescriptorHeap *rh, *dh;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; CHECK(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rh))); hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; CHECK(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dh)));
    auto rtv = rh->GetCPUDescriptorHandleForHeapStart(), dsv = dh->GetCPUDescriptorHandleForHeapStart();
    d->CreateRenderTargetView(rt, NULL, rtv); d->CreateDepthStencilView(ds, NULL, dsv);
    D3D12_ROOT_SIGNATURE_DESC rsd = {}; ID3DBlob* rb = NULL; CHECK(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rb, NULL));
    ID3D12RootSignature* rs = NULL; CHECK(d->CreateRootSignature(0, rb->GetBufferPointer(), rb->GetBufferSize(), IID_PPV_ARGS(&rs)));
    ID3D12CommandAllocator* al[2]; ID3D12GraphicsCommandList* l[2];   // one list of each kind, used in turn
    for (int i = 0; i < 2; ++i) CHECK(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al[i])));
    CHECK(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al[0], NULL, IID_PPV_ARGS(&l[0]))); l[0]->Close();
    CHECK(d->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(&l[1])));
    ID3D12Fence* fe = NULL; CHECK(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe))); UINT64 fv = 0; HANDLE ev = CreateEventA(NULL, 0, 0, NULL);
    auto wait = [&](ID3D12CommandQueue* on) { CHECK(on->Signal(fe, ++fv)); CHECK(fe->SetEventOnCompletion(fv, ev)); WaitForSingleObject(ev, 10000); };
    g_phase = 1;   // set up: the other threads calm down
    std::string vs = "float4 v(uint i:SV_VertexID):SV_Position{return float4(i==1?3:-1,i==2?3:-1,0.5,1);}";
    ID3DBlob* vb = Compile(vs, "v", "vs_5_0");
    ID3D12PipelineState* pso = NULL; std::vector<ID3D12PipelineState*> all;
    ULONGLONG t0 = GetTickCount64(); int frames = 0, made = 0, queues = 0; unsigned seed = GetTickCount() ^ GetCurrentProcessId();
    while (GetTickCount64() - t0 < (ULONGLONG)seconds * 1000)
    {
        MSG m; while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
        ID3D12CommandQueue* use = q; ID3D12CommandQueue* extra = NULL;
        bool second = GetTickCount64() - t0 > 5000;
        if (second && frames % 20 == 0)   // a shader no cache has ever seen
        {
            char s[900]; sprintf_s(s, "float4 p(float4 x:SV_Position):SV_Target{float4 a=x*%u.0+%d;[loop]for(int i=0;i<%d;++i){a=frac(sin(a*12.9898+i)*43758.5)+a.yzwx*0.%u1;if(a.x>0.%u9)a+=cos(a.wxyz*%d.7);}return a;}", seed % 9973, made, 9 + made % 7, seed % 89 + 1, made % 8 + 1, made + 3);
            ID3DBlob* pb = Compile(s, "p", "ps_5_0");
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {}; pd.pRootSignature = rs; pd.VS = { vb->GetBufferPointer(), vb->GetBufferSize() }; pd.PS = { pb->GetBufferPointer(), pb->GetBufferSize() };
            pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 15; pd.SampleMask = ~0u; pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.DepthStencilState.DepthEnable = TRUE; pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL; pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; pd.DSVFormat = DXGI_FORMAT_D32_FLOAT; pd.SampleDesc.Count = 1;
            CHECK(d->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso))); all.push_back(pso); ++made; pb->Release();
        }
        if (second && frames % 50 < 25) { CHECK(d->CreateCommandQueue(&qd, IID_PPV_ARGS(&extra))); ++queues; use = extra; }   // lives for one frame
        int k = frames & 1;
        CHECK(al[k]->Reset()); CHECK(l[k]->Reset(al[k], NULL));
        l[k]->SetGraphicsRootSignature(rs); l[k]->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        D3D12_VIEWPORT vp = { 0, 0, 640, 360, 0, 1 }; D3D12_RECT sr = { 0, 0, 640, 360 }; l[k]->RSSetViewports(1, &vp); l[k]->RSSetScissorRects(1, &sr);
        l[k]->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); l[k]->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, NULL);
        if (pso) { l[k]->SetPipelineState(pso); l[k]->DrawInstanced(3, 1, 0, 0); }
        CHECK(l[k]->Close());
        ID3D12CommandList* run[1] = { l[k] }; use->ExecuteCommandLists(1, run); wait(use);
        if (extra) extra->Release();
        CHECK(sc->Present(0, 0)); ++frames; Sleep(2);
    }
    CHECK(d->GetDeviceRemovedReason());
    printf("OK: %d frames, %d new shaders, %d short-lived queues, no crash\n", frames, made, queues);
    fflush(stdout); g_stop = 1; Sleep(50);
    TerminateProcess(GetCurrentProcess(), 0);
}
