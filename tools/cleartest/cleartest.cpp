// ============================================================================
//  cleartest.exe [rounds] - GLIDEPATH: clears through unordered-access views
//  with [Diagnostics] GpuListOps on. Glidepath times those two calls (a clear
//  that takes 1 ms or more gets a "GPU SLOW CALL" line); this checks that the
//  timed calls still reach Direct3D with the same arguments: each round clears
//  a buffer (uint) and a texture (float) to that round's value, copies both back
//  and compares. Needs winmm.dll (the build to test) and glidepath.ini beside
//  it; run_cleartest.py sets that up.
//  Exit 0: every value read back right.
// ============================================================================
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdio.h>
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "winmm.lib")
#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { printf("FAILED 0x%08lX line %d: %s\n", hr_, __LINE__, #x); return 2; } } while (0)

static D3D12_RESOURCE_BARRIER Tr(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER x = {}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; x.Transition.pResource = r;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; x.Transition.StateBefore = a; x.Transition.StateAfter = b; return x;
}

int main(int argc, char** argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 50;
    if (!LoadLibraryA(".\\winmm.dll")) { printf("no winmm.dll here\n"); return 2; }
    timeGetTime();
    Sleep(3000);     // a game loads it before anything else; here its hooks need a moment to be in before the device is made
    ID3D12Device* dev = NULL; CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
    D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* q = NULL; CHECK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)));
    ID3D12CommandAllocator* al = NULL; CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al)));
    ID3D12GraphicsCommandList* l = NULL; CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, IID_PPV_ARGS(&l)));
    CHECK(l->Close());
    ID3D12Fence* fence = NULL; CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);

    const UINT64 BUF = 1 << 20; const UINT W = 256, H = 256;
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd = {}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = BUF; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* buf = NULL; CHECK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, IID_PPV_ARGS(&buf)));
    D3D12_RESOURCE_DESC td = {}; td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = W; td.Height = H; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32_FLOAT; td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* tex = NULL; CHECK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, IID_PPV_ARGS(&tex)));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {}; UINT64 texBytes = 0; dev->GetCopyableFootprints(&td, 0, 1, 4096, &fp, NULL, NULL, &texBytes);
    D3D12_HEAP_PROPERTIES rp = {}; rp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = bd; rd.Width = 4096 + texBytes; rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* back = NULL; CHECK(dev->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&back)));

    D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap* vis = NULL; CHECK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&vis)));
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ID3D12DescriptorHeap* cpu = NULL; CHECK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cpu)));
    UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {}; ud.Format = DXGI_FORMAT_R32_UINT; ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = (UINT)(BUF / 4);
    D3D12_CPU_DESCRIPTOR_HANDLE v0 = vis->GetCPUDescriptorHandleForHeapStart(), c0 = cpu->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE v1 = { v0.ptr + inc }, c1 = { c0.ptr + inc };
    D3D12_GPU_DESCRIPTOR_HANDLE g0 = vis->GetGPUDescriptorHandleForHeapStart(), g1 = { g0.ptr + inc };
    dev->CreateUnorderedAccessView(buf, NULL, &ud, v0); dev->CreateUnorderedAccessView(buf, NULL, &ud, c0);
    dev->CreateUnorderedAccessView(tex, NULL, NULL, v1); dev->CreateUnorderedAccessView(tex, NULL, NULL, c1);

    int bad = 0;
    for (int i = 1; i <= rounds; ++i)
    {
        CHECK(al->Reset()); CHECK(l->Reset(al, NULL));
        l->SetDescriptorHeaps(1, &vis);
        UINT u[4] = { (UINT)i * 7, 0, 0, 0 }; FLOAT f[4] = { i * 0.5f, 0, 0, 0 };
        l->ClearUnorderedAccessViewUint(g0, c0, buf, u, 0, NULL);
        l->ClearUnorderedAccessViewFloat(g1, c1, tex, f, 0, NULL);
        D3D12_RESOURCE_BARRIER b[2] = { Tr(buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE), Tr(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE) };
        l->ResourceBarrier(2, b);
        l->CopyBufferRegion(back, 0, buf, BUF - 4096, 4096);
        D3D12_TEXTURE_COPY_LOCATION dst = {}; dst.pResource = back; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src = {}; src.pResource = tex; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
        D3D12_RESOURCE_BARRIER b2[2] = { Tr(buf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS), Tr(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) };
        l->ResourceBarrier(2, b2);
        CHECK(l->Close());
        ID3D12CommandList* ls[1] = { l }; q->ExecuteCommandLists(1, ls);
        CHECK(q->Signal(fence, i)); CHECK(fence->SetEventOnCompletion(i, ev));
        if (WaitForSingleObject(ev, 20000) != WAIT_OBJECT_0) { printf("FAILED: the GPU didn't finish round %d\n", i); return 2; }
        BYTE* p = NULL; D3D12_RANGE rr = { 0, (SIZE_T)(4096 + texBytes) }; CHECK(back->Map(0, &rr, (void**)&p));
        UINT gotU0 = *(UINT*)p, gotU1 = *(UINT*)(p + 4092);
        FLOAT gotF0 = *(FLOAT*)(p + fp.Offset), gotF1 = *(FLOAT*)(p + fp.Offset + (UINT64)(H - 1) * fp.Footprint.RowPitch + (W - 1) * 4);
        D3D12_RANGE none = { 0, 0 }; back->Unmap(0, &none);
        if (gotU0 != u[0] || gotU1 != u[0] || gotF0 != f[0] || gotF1 != f[0])
        {
            if (++bad <= 5) printf("round %d: buffer %u / %u (want %u), texture %g / %g (want %g)\n", i, gotU0, gotU1, u[0], gotF0, gotF1, f[0]);
        }
    }
    printf(bad ? "FAILED: %d of %d rounds read back wrong\n" : "ok: %d%s rounds, every uint and float clear read back right\n", bad ? bad : rounds, bad ? "" : "", rounds);
    return bad ? 1 : 0;
}
