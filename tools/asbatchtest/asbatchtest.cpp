// asbatchtest - [Fix] BatchAccelBuilds against the real graphics card, with the call order Unreal 4.25 uses when an area loads:
// mesh upload | transitions | build with its compacted size | size buffer to copy source | copy 8 bytes to readback | (and back) | texture upload ...
//   asbatchtest <mode 0|1|2> <pooled 0|1> [meshes]   pooled: every mesh's size goes into one shared buffer
// Prints the GPU time and a checksum over every compacted size and every serialized structure's size; those must be the same for all modes.
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <vector>
bool GpListTableShared(void* const*) { return true; }   // pso.cpp: Windows' own D3D12 shares its tables
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
void AsBatchDevice(ID3D12Device* dev, bool (*patch)(void**, int, void*, void**), void (*log)(const char*, ...), const char* ini);
static void Log(const char* f, ...) { if (strstr(f, "lone held build ended")) return; va_list a; va_start(a, f); printf("   | "); vprintf(f, a); printf("\n"); va_end(a); }
static bool Patch(void** vt, int slot, void* fn, void** was)
{
    DWORD o; if (!VirtualProtect(&vt[slot], 8, PAGE_READWRITE, &o)) return false;
    *was = vt[slot]; vt[slot] = fn; VirtualProtect(&vt[slot], 8, o, &o); return true;
}
#define CHK(x) do { HRESULT h_ = (x); if (FAILED(h_)) { printf("FAILED 0x%08lX: %s\n", (unsigned long)h_, #x); return 1; } } while (0)
static ID3D12Device5* dev;
static ID3D12Resource* Buf(UINT64 n, D3D12_HEAP_TYPE h, D3D12_RESOURCE_STATES st, bool uav = false)
{
    D3D12_HEAP_PROPERTIES hp = { h }; D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = n; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1; d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* r = NULL;
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, NULL, IID_PPV_ARGS(&r));
    if (FAILED(hr)) { printf("buffer failed 0x%08lX\n", (unsigned long)hr); exit(1); }
    return r;
}
static D3D12_RESOURCE_BARRIER T(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER x = {}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r; x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; x.Transition.StateBefore = a; x.Transition.StateAfter = b; return x;
}
int main(int c, char** v)
{
    const int mode = c > 1 ? atoi(v[1]) : 0, pooled = c > 2 ? atoi(v[2]) : 0, N = c > 3 ? atoi(v[3]) : 160;
    ID3D12Debug* dbg = NULL; bool debug = false;
    if (c > 4 && SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) { dbg->EnableDebugLayer(); debug = true; }
    CHK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&dev)));
    ID3D12InfoQueue* iq = NULL; if (debug) dev->QueryInterface(IID_PPV_ARGS(&iq));
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5 = {}; dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5));
    if (o5.RaytracingTier < D3D12_RAYTRACING_TIER_1_0) { printf("no ray tracing here\n"); return 0; }
    char ini[MAX_PATH]; GetTempPathA(MAX_PATH, ini); strcat_s(ini, "asbatchtest.ini");
    char m[8]; _snprintf_s(m, sizeof(m), _TRUNCATE, "%d", mode); WritePrivateProfileStringA("Fix", "BatchAccelBuilds", m, ini);
    if (mode) AsBatchDevice(dev, Patch, Log, ini);

    D3D12_COMMAND_QUEUE_DESC qd = {}; ID3D12CommandQueue* q; CHK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)));
    ID3D12CommandAllocator* al; CHK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al)));
    ID3D12GraphicsCommandList4* l; CHK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, IID_PPV_ARGS(&l)));
    ID3D12QueryHeap* qh; D3D12_QUERY_HEAP_DESC qhd = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0 }; CHK(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qh)));
    ID3D12Resource* ts = Buf(16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

    struct Mesh { UINT verts, idx; UINT64 vo, io, res, scr; ID3D12Resource *vb, *ib, *as, *sc, *pb; D3D12_RAYTRACING_GEOMETRY_DESC g; };
    std::vector<Mesh> M(N); UINT64 up = 0; srand(7);
    for (auto& x : M)
    {
        const UINT w = 8 + rand() % 40, h = 8 + rand() % 40;
        x.verts = (w + 1) * (h + 1); x.idx = w * h * 6; x.vo = up; up += (UINT64)x.verts * 12; x.io = up; up += (UINT64)x.idx * 4;
        x.vb = Buf(x.verts * 12, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST); x.ib = Buf(x.idx * 4, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
        x.g = {}; x.g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES; x.g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        x.g.Triangles.VertexBuffer = { x.vb->GetGPUVirtualAddress(), 12 }; x.g.Triangles.VertexCount = x.verts; x.g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        x.g.Triangles.IndexBuffer = x.ib->GetGPUVirtualAddress(); x.g.Triangles.IndexCount = x.idx; x.g.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in = { D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL,
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION, 1, D3D12_ELEMENTS_LAYOUT_ARRAY };
        in.pGeometryDescs = &x.g; D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi; dev->GetRaytracingAccelerationStructurePrebuildInfo(&in, &pi);
        x.as = Buf(pi.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true);
        x.sc = Buf(pi.ScratchDataSizeInBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true);
        x.pb = pooled ? NULL : Buf(8, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true);
        x.scr = w; x.res = h;
    }
    ID3D12Resource* pool = pooled ? Buf(8 * N, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true) : NULL;
    ID3D12Resource* sizes = Buf(8 * N, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* upb = Buf(up + 65536 + 4096, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    BYTE* p; CHK(upb->Map(0, NULL, (void**)&p));
    for (auto& x : M)
    {
        float* f = (float*)(p + x.vo); UINT* ix = (UINT*)(p + x.io); const UINT w = (UINT)x.scr, h = (UINT)x.res;
        for (UINT j = 0; j <= h; ++j) for (UINT i = 0; i <= w; ++i) { *f++ = (float)i; *f++ = sinf(i * 0.3f) * cosf(j * 0.2f) * 3 + (rand() % 100) * 0.004f; *f++ = (float)j; }
        for (UINT j = 0; j < h; ++j) for (UINT i = 0; i < w; ++i) { UINT a = j * (w + 1) + i; *ix++ = a; *ix++ = a + 1; *ix++ = a + w + 1; *ix++ = a + 1; *ix++ = a + w + 2; *ix++ = a + w + 1; }
    }
    const UINT64 texAt = (up + 511) & ~511ull;
    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT }; D3D12_RESOURCE_DESC td = {}; td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = td.Height = 64; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; ID3D12Resource* tex;
    CHK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&tex)));

    const D3D12_RESOURCE_STATES CD = D3D12_RESOURCE_STATE_COPY_DEST, CS = D3D12_RESOURCE_STATE_COPY_SOURCE, UA = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, SR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    std::vector<D3D12_RESOURCE_BARRIER> b;
    for (auto& x : M) { b.push_back(T(x.sc, D3D12_RESOURCE_STATE_COMMON, UA)); if (x.pb) b.push_back(T(x.pb, D3D12_RESOURCE_STATE_COMMON, UA)); }
    if (pool) b.push_back(T(pool, D3D12_RESOURCE_STATE_COMMON, UA));
    l->ResourceBarrier((UINT)b.size(), b.data());
    l->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, 0);
    for (int i = 0; i < N; ++i)
    {
        Mesh& x = M[i];
        l->CopyBufferRegion(x.vb, 0, upb, x.vo, x.verts * 12); l->CopyBufferRegion(x.ib, 0, upb, x.io, x.idx * 4);
        D3D12_RESOURCE_BARRIER t[3] = { T(x.vb, CD, SR), T(x.ib, CD, SR) }; UINT n = 2;
        if (pool && i) t[n++] = T(pool, CS, UA);
        l->ResourceBarrier(n, t);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC d = {}; d.DestAccelerationStructureData = x.as->GetGPUVirtualAddress(); d.ScratchAccelerationStructureData = x.sc->GetGPUVirtualAddress();
        d.Inputs = { D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION, 1, D3D12_ELEMENTS_LAYOUT_ARRAY };
        d.Inputs.pGeometryDescs = &x.g;
        ID3D12Resource* pr = pool ? pool : x.pb; const UINT64 po = pool ? 8 * i : 0;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC pd = { pr->GetGPUVirtualAddress() + po, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE };
        l->BuildRaytracingAccelerationStructure(&d, 1, &pd);
        D3D12_RESOURCE_BARRIER s = T(pr, UA, CS); l->ResourceBarrier(1, &s);
        l->CopyBufferRegion(sizes, 8 * i, pr, po, 8);
        if (i % 3 == 0)
        {
            D3D12_TEXTURE_COPY_LOCATION td2 = { tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }, ts2 = { upb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
            ts2.PlacedFootprint.Offset = texAt; ts2.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 256 };
            l->CopyTextureRegion(&td2, 0, 0, 0, &ts2, NULL);
        }
    }
    D3D12_RESOURCE_BARRIER u = {}; u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; l->ResourceBarrier(1, &u);
    l->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, 1);
    // every structure's own description, read back from the finished structures
    ID3D12Resource* ser = Buf(32 * N, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true); ID3D12Resource* serR = Buf(32 * N, D3D12_HEAP_TYPE_READBACK, CD);
    D3D12_RESOURCE_BARRIER sb = T(ser, D3D12_RESOURCE_STATE_COMMON, UA); l->ResourceBarrier(1, &sb);
    for (int i = 0; i < N; ++i)
    {
        D3D12_GPU_VIRTUAL_ADDRESS a = M[i].as->GetGPUVirtualAddress(); D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC pd = { ser->GetGPUVirtualAddress() + 32 * i, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION };
        l->EmitRaytracingAccelerationStructurePostbuildInfo(&pd, 1, &a);
    }
    sb = T(ser, UA, CS); l->ResourceBarrier(1, &sb); l->CopyBufferRegion(serR, 0, ser, 0, 32 * N);
    l->ResolveQueryData(qh, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, ts, 0);
    CHK(l->Close());
    ID3D12CommandList* ls[] = { l }; q->ExecuteCommandLists(1, ls);
    ID3D12Fence* f; CHK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f))); q->Signal(f, 1); HANDLE e = CreateEventA(NULL, 0, 0, NULL); f->SetEventOnCompletion(1, e); WaitForSingleObject(e, 20000);
    CHK(dev->GetDeviceRemovedReason());
    UINT64 fr, *t, *z, *y; q->GetTimestampFrequency(&fr); ts->Map(0, NULL, (void**)&t); sizes->Map(0, NULL, (void**)&z); serR->Map(0, NULL, (void**)&y);
    UINT64 sum = 14695981039346656037ull; int zero = 0;
    for (int i = 0; i < N; ++i) { sum = (sum ^ z[i]) * 1099511628211ull; sum = (sum ^ y[i * 4]) * 1099511628211ull; zero += !z[i] || !y[i * 4]; }
    printf("mode %d %s: %d builds in %.2f ms on the GPU, checksum %016llX, %d empty\n", mode, pooled ? "shared size buffer" : "own size buffers", N, (t[1] - t[0]) * 1000.0 / fr, (unsigned long long)sum, zero);
    if (iq)
    {
        UINT64 k = iq->GetNumStoredMessages(); int shown = 0;
        for (UINT64 i = 0; i < k; ++i)
        {
            SIZE_T n = 0; iq->GetMessage(i, NULL, &n); std::vector<BYTE> mb(n); D3D12_MESSAGE* mm = (D3D12_MESSAGE*)mb.data(); iq->GetMessage(i, mm, &n);
            if (mm->Severity <= D3D12_MESSAGE_SEVERITY_WARNING && shown++ < 8) printf("   DEBUG LAYER: %.300s\n", mm->pDescription);
        }
        printf("   debug layer: %d errors or warnings\n", shown);
    }
    return zero ? 1 : 0;
}
