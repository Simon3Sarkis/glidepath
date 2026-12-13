// viewtest [copies per frame] [frames]: streams small pieces of data like the RE Engine (two raw views and a dispatch each)
// through a mod's device (moddev.cpp), and checks every copied byte on the GPU's side. Exit code 0: all right.
#include <windows.h>
#include <mmsystem.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>
#include <algorithm>
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxguid.lib")
struct Args { ID3D12Device* dev; ID3D12Resource* dst; const void* ud; SIZE_T uh; ID3D12Resource* src; const void* sd; SIZE_T sh; void* a; void* b; void* c; };
extern "C" void CopyViews(Args*);
#define OK(x) do { HRESULT h_ = (x); if (FAILED(h_)) { printf("FAILED line %d 0x%08lX\n", __LINE__, h_); return 2; } } while (0)
static ID3D12Resource* Buf(ID3D12Device* d, D3D12_HEAP_TYPE t, UINT64 n, D3D12_RESOURCE_FLAGS f, D3D12_RESOURCE_STATES s)
{ D3D12_HEAP_PROPERTIES h = { t }; D3D12_RESOURCE_DESC r = {}; r.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; r.Width = n; r.Height = r.DepthOrArraySize = r.MipLevels = 1; r.SampleDesc.Count = 1; r.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; r.Flags = f; ID3D12Resource* o = NULL; d->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE, &r, s, NULL, IID_PPV_ARGS(&o)); return o; }
int main(int c, char** v)
{
    setvbuf(stdout, NULL, _IONBF, 0); timeBeginPeriod(1);
    int N = c > 1 ? atoi(v[1]) : 1000, F = c > 2 ? atoi(v[2]) : 300; const UINT SZ = 1024;
    Sleep(c > 3 ? 0 : 1500);   // a third argument: the mod loads before Glidepath is ready
    HMODULE m = LoadLibraryA("d3d12.dll"); if (c > 3) Sleep(1500); typedef HRESULT(WINAPI* PFN)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    ID3D12Device* dev = NULL; OK(((PFN)GetProcAddress(m, "D3D12CreateDevice"))(NULL, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)));
    auto calls = (LONG(*)())GetProcAddress(m, "ModCalls"); if (!calls) { printf("not the mod's d3d12.dll\n"); return 2; }
    Sleep(1500);   // Glidepath looks for the routine meanwhile
    ID3D12CommandQueue* q; D3D12_COMMAND_QUEUE_DESC qd = {}; OK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))); ID3D12CommandAllocator* al; OK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al))); ID3D12GraphicsCommandList* l; OK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, IID_PPV_ARGS(&l))); l->Close(); ID3D12Fence* fe; OK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe))); HANDLE ev = CreateEventA(0, 0, 0, 0);
    D3D12_DESCRIPTOR_RANGE r0 = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 }, r1 = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 }; D3D12_ROOT_PARAMETER rp[2] = {}; rp[0].DescriptorTable = { 1, &r0 }; rp[1].DescriptorTable = { 1, &r1 }; D3D12_ROOT_SIGNATURE_DESC rd = { 2, rp, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    char sysd[MAX_PATH]; GetSystemDirectoryA(sysd, MAX_PATH); strcat_s(sysd, "\\d3d12.dll"); auto ser = (PFN_D3D12_SERIALIZE_ROOT_SIGNATURE)GetProcAddress(LoadLibraryA(sysd), "D3D12SerializeRootSignature"); ID3DBlob *b = NULL, *e = NULL; OK(ser(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e)); ID3D12RootSignature* rs; OK(dev->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&rs)));
    const char hl[] = "RWByteAddressBuffer d:register(u0);ByteAddressBuffer s:register(t0);[numthreads(64,1,1)]void m(uint3 i:SV_DispatchThreadID){uint n;s.GetDimensions(n);if(i.x*4<n)d.Store(i.x*4,s.Load(i.x*4));}"; ID3DBlob* cs; OK(D3DCompile(hl, sizeof(hl) - 1, 0, 0, 0, "m", "cs_5_0", 0, 0, &cs, &e)); D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {}; pd.pRootSignature = rs; pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() }; ID3D12PipelineState* ps; OK(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&ps)));
    ID3D12DescriptorHeap* hp; D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, (UINT)N * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 }; OK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&hp))); UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); SIZE_T ch = hp->GetCPUDescriptorHandleForHeapStart().ptr; UINT64 gh = hp->GetGPUDescriptorHandleForHeapStart().ptr;
    UINT64 total = (UINT64)N * SZ; ID3D12Resource *up = Buf(dev, D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ), *dst = Buf(dev, D3D12_HEAP_TYPE_DEFAULT, total, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON), *rb = Buf(dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    UINT *pu, *pr; OK(up->Map(0, NULL, (void**)&pu)); OK(rb->Map(0, NULL, (void**)&pr)); static BYTE zero[64]; LARGE_INTEGER qf, t0, t1; QueryPerformanceFrequency(&qf); std::vector<double> ms; long long bad = 0; UINT64 fv = 0;
    for (int f = 0; f < F; ++f)
    {
        for (UINT64 i = 0; i < total / 4; ++i) pu[i] = (UINT)(i * 2654435761u) ^ (f * 7919u);
        OK(al->Reset()); OK(l->Reset(al, ps)); l->SetComputeRootSignature(rs); l->SetDescriptorHeaps(1, &hp);
        QueryPerformanceCounter(&t0);
        for (int i = 0; i < N; ++i)
        {
            int k = (i * 7 + f) % N;   // pieces land in another order than they come
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {}; ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; ud.Buffer.FirstElement = (UINT64)i * SZ / 4; ud.Buffer.NumElements = SZ / 4; ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            D3D12_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.Format = DXGI_FORMAT_R32_TYPELESS; sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Buffer.FirstElement = (UINT64)k * SZ / 4; sd.Buffer.NumElements = SZ / 4; sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            Args a = { dev, dst, &ud, ch + inc * (2 * i), up, &sd, ch + inc * (2 * i + 1), zero, zero, zero }; CopyViews(&a);
            l->SetComputeRootDescriptorTable(0, { gh + inc * (2 * i) }); l->SetComputeRootDescriptorTable(1, { gh + inc * (2 * i + 1) }); l->Dispatch(SZ / 256, 1, 1);
        }
        QueryPerformanceCounter(&t1); ms.push_back((t1.QuadPart - t0.QuadPart) * 1000.0 / qf.QuadPart);
        D3D12_RESOURCE_BARRIER br = {}; br.Transition = { dst, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE }; l->ResourceBarrier(1, &br); l->CopyResource(rb, dst); OK(l->Close()); ID3D12CommandList* cl = l; q->ExecuteCommandLists(1, &cl); q->Signal(fe, ++fv); fe->SetEventOnCompletion(fv, ev); WaitForSingleObject(ev, INFINITE);
        for (int i = 0; i < N; ++i) { int k = (i * 7 + f) % N; if (memcmp(pr + i * (SZ / 4), pu + k * (SZ / 4), SZ)) ++bad; }
    }
    std::sort(ms.begin(), ms.end()); HRESULT gone = dev->GetDeviceRemovedReason();
    printf("%d copies a frame: median %.3f ms (%.0f ns each), worst %.3f | descriptors through the mod %ld of %lld | wrong pieces %lld | device %s\n", N, ms[ms.size() / 2], ms[ms.size() / 2] * 1e6 / N, ms.back(), calls(), 2ll * N * F, bad, gone == S_OK ? "fine" : "REMOVED");
    return bad || gone != S_OK;
}
