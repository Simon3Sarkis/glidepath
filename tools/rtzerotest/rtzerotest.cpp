// rtzerotest - render targets and depth buffers made in one burst and let go again, over and over, through Glidepath.
//
// RE4 makes ~42 of them (~215 MB, zero-filled) in one frame each time the player looks through a sniper scope
// (2026-12-14). This asks: how long does the burst hold its thread, and does each target start empty although the pool's
// memory still holds the one written there before ([Fix] SuballocateRenderTargets = 2)?
//
//   rtzerotest.exe <seconds> [hold] [debug]      winmm.dll + glidepath.ini beside it
//
// hold: how many earlier bursts stay alive (0 = each is let go before the next, so memory is reused from the second on;
// 3 = the first four bursts each need memory nobody has used yet, like a game's first looks through the scope).
// hold -1: every burst is destroyed right after the submission that follows it, without waiting for the graphics card -
// a game that makes targets and drops them at once. Nothing is read back then; the device has to stay fine.
// Per burst: the creates, the game's next submission (the mod initializes the targets in it) and the wait for the
// graphics card to finish it.
// Last line: "bursts N | avg / median / worst ms | M of K targets didn't start empty". Exit code 0 = device fine.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3d12sdklayers.h>
#include <stdio.h>
#include <vector>
#include <algorithm>
static LARGE_INTEGER F;
static double Now() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart * 1000.0 / F.QuadPart; }
static ID3D12Device* dev; static ID3D12CommandQueue* Q; static ID3D12Fence* fe; static UINT64 fv; static HANDLE ev;
static void Done() { Q->Signal(fe, ++fv); if (fe->GetCompletedValue() < fv) { fe->SetEventOnCompletion(fv, ev); WaitForSingleObject(ev, INFINITE); } }
struct T { UINT w, h, n, mips; DXGI_FORMAT res, view, copy; UINT bpp, flags; D3D12_RESOURCE_STATES st; };
int main(int c, char** v)
{
    setvbuf(stdout, 0, _IONBF, 0); QueryPerformanceFrequency(&F);
    int secs = c > 1 ? atoi(v[1]) : 20; int holdArg = c > 2 ? atoi(v[2]) : 0; const bool quick = holdArg < 0; size_t hold = quick ? 0 : (size_t)holdArg; bool dbg = c > 3;
    if (!LoadLibraryA(".\\winmm.dll")) { printf("no winmm.dll here\n"); return 1; }
    Sleep(2000);
    if (dbg) { ID3D12Debug* d = 0; if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&d)))) d->EnableDebugLayer(); else printf("no debug layer\n"); }
    IDXGIFactory6* fac = 0; CreateDXGIFactory1(IID_PPV_ARGS(&fac)); IDXGIAdapter1* ad = 0;
    fac->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad));
    if (FAILED(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)))) return 2;
    D3D12_COMMAND_QUEUE_DESC qd = {}; dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&Q));
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe)); ev = CreateEvent(0, 0, 0, 0);
    ID3D12InfoQueue* iq = 0; if (dbg) dev->QueryInterface(IID_PPV_ARGS(&iq));
    WNDCLASSA wc = {}; wc.lpfnWndProc = DefWindowProcA; wc.lpszClassName = "rtzerotest"; RegisterClassA(&wc);
    HWND w = CreateWindowExA(WS_EX_NOACTIVATE, "rtzerotest", "Glidepath test - closes by itself", WS_POPUP, 0, 0, 320, 180, 0, 0, 0, 0); ShowWindow(w, SW_SHOWNOACTIVATE);
    DXGI_SWAP_CHAIN_DESC1 sd = {}; sd.Width = 320; sd.Height = 180; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 3; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc = 0; if (FAILED(fac->CreateSwapChainForHwnd(Q, w, &sd, 0, 0, &sc))) return 3;
    ID3D12CommandAllocator* al = 0; dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
    ID3D12GraphicsCommandList* cl = 0; dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, 0, IID_PPV_ARGS(&cl)); cl->Close();
    ID3D12CommandAllocator* al2 = 0; dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al2));
    ID3D12GraphicsCommandList* cl2 = 0; dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al2, 0, IID_PPV_ARGS(&cl2)); cl2->Close();
    ID3D12DescriptorHeap *hr = 0, *hd = 0; D3D12_DESCRIPTOR_HEAP_DESC h = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1 }; dev->CreateDescriptorHeap(&h, IID_PPV_ARGS(&hr));
    h.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; dev->CreateDescriptorHeap(&h, IID_PPV_ARGS(&hd));

    // the kinds of target in RE4's captures, at a 2560x1440 render size
    const UINT RT = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, RU = RT | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, DS = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    const D3D12_RESOURCE_STATES SR = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, TG = D3D12_RESOURCE_STATE_RENDER_TARGET;
    std::vector<T> ts;
    auto add = [&](int k, T t) { while (k--) ts.push_back(t); };
    add(3, { 2560,1440,1,1, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, 4, RU, TG });
    add(5, { 2560,1440,1,1, DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_TYPELESS, 4, RT, SR });
    add(1, { 2560,1440,1,1, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, RU, TG });
    add(2, { 2560,1440,1,1, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_TYPELESS, 4, DS, D3D12_RESOURCE_STATE_DEPTH_WRITE });
    add(1, { 1024,1024,4,1, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_TYPELESS, 4, DS, SR });
    add(4, { 1280,720,1,1, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, 4, RU, SR });
    add(5, { 256,256,6,5, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, 4, RT, TG });
    add(11, { 128,128,1,1, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4, RU, SR });
    add(10, { 64,64,1,1, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4, RU, TG });

    D3D12_HEAP_PROPERTIES rb = { D3D12_HEAP_TYPE_READBACK }, df = { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC bd = { D3D12_RESOURCE_DIMENSION_BUFFER,0,400ull << 20,1,1,1,DXGI_FORMAT_UNKNOWN,{1,0},D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
    ID3D12Resource* R = 0; if (FAILED(dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, 0, IID_PPV_ARGS(&R)))) return 5;
    BYTE* map; R->Map(0, 0, (void**)&map);
    double t0 = Now(), next = t0 + 1500; std::vector<double> B, FR; std::vector<std::vector<ID3D12Resource*>> kept; int rounds = 0, dirty = 0, made = 0; UINT64 total = 0;
    struct P { UINT64 at, n; };
    while (Now() - t0 < secs * 1000)
    {
        MSG m; while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
        sc->Present(1, 0); if (Now() < next) continue; next = Now() + 1200;
        std::vector<ID3D12Resource*> r(ts.size()); double a = Now();
        for (size_t i = 0; i < ts.size(); i++)
        {
            D3D12_RESOURCE_DESC d = { D3D12_RESOURCE_DIMENSION_TEXTURE2D,0,ts[i].w,ts[i].h,(UINT16)ts[i].n,(UINT16)ts[i].mips,ts[i].res,{1,0},D3D12_TEXTURE_LAYOUT_UNKNOWN,(D3D12_RESOURCE_FLAGS)ts[i].flags };
            D3D12_CLEAR_VALUE cv = {}; cv.Format = ts[i].view;
            HRESULT e = dev->CreateCommittedResource(&df, D3D12_HEAP_FLAG_NONE, &d, ts[i].st, &cv, IID_PPV_ARGS(&r[i]));
            if (FAILED(e)) { printf("create %zu 0x%08lX\n", i, e); return 4; }
            made++;
        }
        double t = Now() - a;
        // the game's next submission: an empty list. The mod puts the targets' initialization in front of it.
        al2->Reset(); cl2->Reset(al2, 0); cl2->Close(); ID3D12CommandList* L2 = cl2;
        double s0 = Now(); Q->ExecuteCommandLists(1, &L2); double s1 = Now();
        if (quick)
        {   // gone before the graphics card has run their initialization
            for (auto x : r) x->Release();
            printf("  burst %d at %.0f ms: creates %.2f ms, destroyed at once\n", rounds, a - t0, t); if (rounds) B.push_back(t); rounds++;
            for (int f = 0; f < 6; f++) sc->Present(1, 0);
            next = Now() + 150; continue;
        }
        Done(); double s2 = Now();
        if (rounds > (int)hold) { B.push_back(t); FR.push_back(s2 - a); }
        printf("  burst %d at %.0f ms: creates %.2f ms, submit %.2f ms, graphics card done after %.2f ms | in all %.2f ms%s\n", rounds, a - t0, t, s1 - s0, s2 - s1, s2 - a,
               rounds <= (int)hold ? " (new memory)" : "");
        rounds++;
        // copy out what they start with, then fill them with ones and let them go
        al->Reset(); cl->Reset(al, 0); UINT64 off = 0; std::vector<std::vector<P>> at(ts.size());
        for (size_t i = 0; i < ts.size(); i++)
        {
            const bool ds = (ts[i].flags & DS) != 0; const D3D12_RESOURCE_STATES wr = ds ? D3D12_RESOURCE_STATE_DEPTH_WRITE : TG;
            D3D12_RESOURCE_BARRIER b = {}; b.Transition = { r[i],D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,ts[i].st,D3D12_RESOURCE_STATE_COPY_SOURCE }; cl->ResourceBarrier(1, &b);
            for (UINT s = 0; s < ts[i].n * ts[i].mips; s++)
            {
                UINT mp = s % ts[i].mips, W = ts[i].w >> mp, H = ts[i].h >> mp, pitch = (W * ts[i].bpp + 255) & ~255u;
                if (off + (UINT64)pitch * H > bd.Width) { printf("readback buffer too small\n"); return 6; }
                D3D12_TEXTURE_COPY_LOCATION sl = { r[i],D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }, dl = { R,D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
                sl.SubresourceIndex = s; dl.PlacedFootprint = { off,{ts[i].copy,W,H,1,pitch} }; cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, 0);
                at[i].push_back({ off,(UINT64)pitch * H }); off = (off + (UINT64)pitch * H + 511) & ~511ull;
            }
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = wr; cl->ResourceBarrier(1, &b);
            for (UINT mp = 0; mp < ts[i].mips; mp++)
                if (ds)
                {
                    D3D12_DEPTH_STENCIL_VIEW_DESC vd = {}; vd.Format = ts[i].view; vd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY; vd.Texture2DArray.MipSlice = mp; vd.Texture2DArray.ArraySize = ts[i].n;
                    dev->CreateDepthStencilView(r[i], &vd, hd->GetCPUDescriptorHandleForHeapStart()); cl->ClearDepthStencilView(hd->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 0.7f, 0, 0, 0);
                }
                else
                {
                    D3D12_RENDER_TARGET_VIEW_DESC vd = {}; vd.Format = ts[i].view; vd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY; vd.Texture2DArray.MipSlice = mp; vd.Texture2DArray.ArraySize = ts[i].n;
                    const float one[4] = { 0.9f,0.6f,0.3f,1 }; dev->CreateRenderTargetView(r[i], &vd, hr->GetCPUDescriptorHandleForHeapStart()); cl->ClearRenderTargetView(hr->GetCPUDescriptorHandleForHeapStart(), one, 0, 0);
                }
        }
        total = off; cl->Close(); ID3D12CommandList* L = cl; Q->ExecuteCommandLists(1, &L); Done();
        for (size_t i = 0; i < ts.size(); i++)
        {
            bool z = true;
            for (auto& p : at[i]) for (UINT64 k = 0; k < p.n && z; k += 8) z = *(UINT64*)(map + p.at + k) == 0;
            if (!z) dirty++;
        }
        for (int f = 0; f < 30; f++) sc->Present(1, 0);      // "looking through the scope"
        kept.push_back(r);
        while (kept.size() > hold) { for (auto x : kept.front()) x->Release(); kept.erase(kept.begin()); }
    }
    std::sort(B.begin(), B.end()); double s = 0; for (double x : B) s += x;
    std::sort(FR.begin(), FR.end()); if (!FR.empty()) printf("with reused memory: creates + submission + graphics card, median %.2f ms, worst %.2f\n", FR[FR.size() / 2], FR.back());
    if (iq)
    {
        UINT64 n = iq->GetNumStoredMessages(); int bad = 0;
        for (UINT64 i = 0; i < n; i++) { SIZE_T l = 0; iq->GetMessage(i, 0, &l); std::vector<char> mb(l); auto* M = (D3D12_MESSAGE*)mb.data(); iq->GetMessage(i, M, &l); if (M->Severity <= D3D12_MESSAGE_SEVERITY_WARNING && bad++ < 6) printf("debug layer: %.300s\n", M->pDescription); }
        printf("debug layer: %d errors or warnings\n", bad);
    }
    printf("device %s\n", dev->GetDeviceRemovedReason() == S_OK ? "fine" : "REMOVED");
    if (!B.empty()) printf("%zu targets, %.0f MB | bursts %zu | avg %.2f ms, median %.2f, worst %.2f | %d of %d targets didn't start empty\n", ts.size(), total / 1048576.0, B.size(), s / B.size(), B[B.size() / 2], B.back(), dirty, made);
    return dev->GetDeviceRemovedReason() == S_OK ? 0 : 7;
}
