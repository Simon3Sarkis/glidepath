// ============================================================================
//  nvexttest - NVIDIA's shader extensions in pipelines Glidepath builds itself
//  (nvext.cpp, with the real pso.cpp and rtpso.cpp)
// ----------------------------------------------------------------------------
//  Plays a game twice, in two processes. The first launch makes a few pipelines
//  the way a game does (slot set, create, slot cleared) and Glidepath records
//  them; the second gets them from the preload. Every pipeline Glidepath builds
//  is built twice more here, with and without the extension, to see which one it
//  is. No window; nothing is drawn or dispatched.
//
//    nvexttest                      own shaders (needs an NVIDIA card)
//    nvexttest rec <dir> <space>    the preload of a game's own recording, which
//                                   uses the extension at u0, space<space>. The
//                                   exe size in the files' header must be this
//                                   exe's. Local use only: recordings hold the
//                                   game's shaders.
// ============================================================================
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <dxcapi.h>
#include <stdio.h>
#include <string>
#include <vector>
#include "nvext.h"
#include "third_party/minhook/include/MinHook.h"

typedef HRESULT (STDMETHODCALLTYPE* PFN_CSO)(ID3D12Device*, const D3D12_STATE_OBJECT_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_ATSO)(ID3D12Device*, const D3D12_STATE_OBJECT_DESC*, ID3D12StateObject*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CPS)(ID3D12Device*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CRS)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
void PsoSetLog(void (*fn)(const char*, ...));
void PsoInit(const char* ini, const char* dir);
void PsoDeviceReady(ID3D12Device* dev, PFN_CPS oCPS, PFN_CRS oCRS);
void PsoGameQueueReady();
HRESULT PsoCreateStream(ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** pp, PFN_CPS orig);
HRESULT PsoCreateRootSignature(ID3D12Device* d, UINT node, const void* blob, SIZE_T len, REFIID riid, void** pp, PFN_CRS orig);
bool PsoIsProxy(const void* p);
int  PsoStreamShaders(const D3D12_PIPELINE_STATE_STREAM_DESC* d, D3D12_SHADER_BYTECODE* out, int max);
void RtPsoInit(const char* ini, const char* dir, void (*log)(const char*, ...));
void RtDeviceReady(ID3D12Device* dev, PFN_CSO oCSO, PFN_ATSO oATSO);
HRESULT RtCreate(ID3D12Device* d, const D3D12_STATE_OBJECT_DESC* desc, ID3D12StateObject* parent, REFIID riid, void** pp, PFN_CSO, PFN_ATSO);
void RtExit();

// what pso.cpp takes from glidepath.cpp. Nothing here uses command lists: the stand-ins' hooks are only said to be in.
bool GpPatchSlot(void** vt, int i, void*, void** orig) { *orig = vt[i]; return true; }
bool GpHookCode(void* t, void*, void** orig) { *orig = t; return true; }
LONGLONG GpQpc0() { return 0; }
bool GpUseSpareCores() { return false; }
bool GpRunOnSpareCores(int) { return false; }
int  GpPreloadSpareCores() { return 0; }

static void Log(const char* f, ...) { static SRWLOCK l = SRWLOCK_INIT; AcquireSRWLockExclusive(&l); va_list a; va_start(a, f); printf("    log: "); vprintf(f, a); printf("\n"); va_end(a); ReleaseSRWLockExclusive(&l); }
static int g_bad;
static void Check(bool ok, const char* what) { printf("%s  %s\n", ok ? "ok  " : "FAIL", what); if (!ok) ++g_bad; }

typedef int (*PFN_Slot)(IUnknown*, UINT, UINT);
static PFN_Slot g_slot, g_set;   // the driver's own, and the one everybody calls
static thread_local UINT t_slot = ~0u, t_space = 0;   // what this thread last told the driver
static int HookedSlot(IUnknown* d, UINT slot, UINT space) { int r = g_slot(d, slot, space); if (!r) { t_slot = slot; t_space = space; } return r; }
static ID3D12Device5* g_dev;
static UINT g_space = 1001;
static PFN_CSO g_cso; static PFN_ATSO g_atso; static PFN_CPS g_cps; static PFN_CRS g_crs;

// ---------------------------------------------------------------- what was built?
static UINT32 U32(const BYTE* p) { UINT32 v; memcpy(&v, p, 4); return v; }
// the functions of a library (RDAT), for shaders whose description names none
static void LibNames(const D3D12_SHADER_BYTECODE& c, std::vector<std::wstring>& out)
{
    const BYTE* b = (const BYTE*)c.pShaderBytecode;
    for (UINT i = 0; i < U32(b + 28); ++i)
    {
        const BYTE* q = b + U32(b + 32 + i * 4); if (memcmp(q, "RDAT", 4)) continue;
        const BYTE *d = q + 8, *str = 0, *fn = 0;
        for (UINT p = 0; p < U32(d + 4); ++p) { const BYTE* r = d + U32(d + 8 + p * 4); if (U32(r) == 1) str = r + 8; if (U32(r) == 4) fn = r + 8; }
        if (str && fn) for (UINT f = 0; f < U32(fn); ++f) { const char* s = (const char*)str + U32(fn + 8 + f * U32(fn + 4) + 4); out.emplace_back(s, s + strlen(s)); }
    }
}
// The stack a state object's own shaders need. The driver gives each export's; it depends on the code it made.
static std::string StackOf(ID3D12StateObject* o, const D3D12_STATE_OBJECT_DESC* d)
{
    std::vector<std::wstring> names; D3D12_STATE_SUBOBJECT cfg[4] = {}; UINT n = 1;
    for (UINT i = 0; i < d->NumSubobjects; ++i)
    {
        auto& s = d->pSubobjects[i];
        if (s.Type == D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY)
        { auto l = (const D3D12_DXIL_LIBRARY_DESC*)s.pDesc; for (UINT e = 0; e < l->NumExports; ++e) names.push_back(l->pExports[e].Name); if (!l->NumExports) LibNames(l->DXILLibrary, names); }
        if ((s.Type == D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG || s.Type == D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG || s.Type == D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG) && n < 4) cfg[n++] = s;
    }
    ID3D12StateObject* p = o; p->AddRef();
    if (d->Type == D3D12_STATE_OBJECT_TYPE_COLLECTION)
    {
        p->Release(); p = NULL;
        D3D12_EXISTING_COLLECTION_DESC ec = { o, 0, NULL }; cfg[0] = { D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION, &ec };
        D3D12_STATE_OBJECT_DESC pd = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, n, cfg };
        if (FAILED(g_cso(g_dev, &pd, IID_PPV_ARGS(&p)))) return "";
    }
    std::string r; ID3D12StateObjectProperties* pr = NULL;
    if (SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&pr)))) { for (auto& w : names) { UINT64 s = pr->GetShaderStackSize(w.c_str()); if (s != ~0ull) r += std::to_string(s) + " "; } pr->Release(); }
    p->Release();
    return r;
}

static SRWLOCK g_one = SRWLOCK_INIT;
static bool g_watch;                                   // judge what the driver is asked to build
static volatile LONG g_calls, g_ext, g_right, g_wrong, g_differs, g_plain;
static void Judge(const char* what, bool ext, bool on_, const std::string& got, const std::string& off, const std::string& on)
{
    if (!ext) { InterlockedIncrement(&g_plain); return; }
    InterlockedIncrement(&g_ext);
    if (off != on) InterlockedIncrement(&g_differs);    // the driver itself shows which of the two it built
    if (on_ && got == on) InterlockedIncrement(&g_right);
    else { InterlockedIncrement(&g_wrong); printf("    WRONG %s: the switch was %s\n", what, on_ ? "on" : "off"); }
}
static HRESULT STDMETHODCALLTYPE D_CSO(ID3D12Device* d, const D3D12_STATE_OBJECT_DESC* sd, REFIID riid, void** pp)
{
    InterlockedIncrement(&g_calls);
    const bool was = t_slot == 0 && t_space == g_space;
    HRESULT hr = g_cso(d, sd, riid, pp);
    if (!g_watch || FAILED(hr)) return hr;
    NvExt e;
    for (UINT i = 0; i < sd->NumSubobjects; ++i) if (sd->pSubobjects[i].Type == D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION) return hr;   // linked from collections judged already
    for (UINT i = 0; i < sd->NumSubobjects; ++i) if (sd->pSubobjects[i].Type == D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY)
    { auto& c = ((const D3D12_DXIL_LIBRARY_DESC*)sd->pSubobjects[i].pDesc)->DXILLibrary; NvExtAdd(e, c.pShaderBytecode, c.BytecodeLength); }
    if (!e.state) { Judge("", false, was, "", "", ""); if (was) { printf("    the switch was on for an ordinary shader\n"); InterlockedIncrement(&g_wrong); } return hr; }
    AcquireSRWLockExclusive(&g_one);
    ID3D12StateObject *a = NULL, *b = NULL;
    std::string got = StackOf((ID3D12StateObject*)*pp, sd);
    g_set(d, ~0u, 0); g_cso(d, sd, IID_PPV_ARGS(&a)); g_set(d, 0, g_space); g_cso(d, sd, IID_PPV_ARGS(&b)); g_set(d, ~0u, 0);
    std::string off = a ? StackOf(a, sd) : "", on = b ? StackOf(b, sd) : "";
    if (off != on) printf("    ray tracing: stack %s| without the extension %s| with it %s\n", got.c_str(), off.c_str(), on.c_str());
    Judge("ray tracing shader", true, was, got, off, on);
    if (a) a->Release(); if (b) b->Release();
    ReleaseSRWLockExclusive(&g_one);
    return hr;
}
static HRESULT STDMETHODCALLTYPE D_CPS(ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* sd, REFIID riid, void** pp)
{
    InterlockedIncrement(&g_calls);
    const bool was = t_slot == 0 && t_space == g_space;
    HRESULT hr = g_cps(d, sd, riid, pp);
    if (!g_watch || FAILED(hr)) return hr;
    D3D12_SHADER_BYTECODE c[8]; NvExt e; int n = PsoStreamShaders(sd, c, 8);
    for (int i = 0; i < n; ++i) NvExtAdd(e, c[i].pShaderBytecode, c[i].BytecodeLength);
    if (!e.state) { Judge("", false, was, "", "", ""); if (was) { printf("    the switch was on for an ordinary shader\n"); InterlockedIncrement(&g_wrong); } return hr; }
    Judge("pipeline", true, was, "", "", "");
    return hr;
}
static HRESULT STDMETHODCALLTYPE D_ATSO(ID3D12Device* d, const D3D12_STATE_OBJECT_DESC* sd, ID3D12StateObject* p, REFIID riid, void** pp) { InterlockedIncrement(&g_calls); return g_atso(d, sd, p, riid, pp); }

// ---------------------------------------------------------------- own shaders
static const char* HLSL = R"(
struct NvShaderExtnStruct { uint op, phase, sid; uint4 d1, s3, s4, s5, s0, s1, s2, d0; uint ref, count; float pad[27]; };
#ifdef EXT
RWStructuredBuffer<NvShaderExtnStruct> g_NvidiaExt : register(u0, space1001);
#ifdef LIB   // NvReorderThread
uint Nv() { uint i = g_NvidiaExt.IncrementCounter(); g_NvidiaExt[i].op = 71; g_NvidiaExt[i].s0.x = 0; g_NvidiaExt[i].s0.y = 0; g_NvidiaExt[i].s0.z = 8; g_NvidiaExt[i].s0.w = 1; g_NvidiaExt.IncrementCounter(); return 1; }
#else        // NvAll(true): all ones
uint Nv() { uint i = g_NvidiaExt.IncrementCounter(); g_NvidiaExt[i].op = 5; g_NvidiaExt[i].s0.x = 1; return g_NvidiaExt.IncrementCounter(); }
#endif
#elif defined(COUNTER)
RWStructuredBuffer<NvShaderExtnStruct> mine : register(u0, space0);
uint Nv() { return mine.IncrementCounter(); }
#elif defined(NONAME)
RWStructuredBuffer<NvShaderExtnStruct> other : register(u0, space7);
uint Nv() { return other.IncrementCounter(); }
#else
uint Nv() { return 5; }
#endif
#ifdef LIB
RWTexture2D<float4> img : register(u1);
RaytracingAccelerationStructure tlas : register(t0);
struct P { float4 c; };
[shader("raygeneration")] void Gen()
{
    uint2 p = DispatchRaysIndex().xy; uint t0 = Nv(); P a = { float4(0,0,0,0) }; float4 s = img[p];
    RayDesc r = { float3(p, 0), 0, float3(0,0,1), 1000 };
    TraceRay(tlas, 0, 255, 0, 1, 0, r, a); s += a.c * (Nv() - t0);
    r.Origin = s.xyz; TraceRay(tlas, 0, 255, 0, 1, 0, r, a); img[p] = s + a.c * Nv();
}
[shader("miss")] void Miss(inout P a) { a.c += 1; }
#else
RWStructuredBuffer<uint> result : register(u1);
[numthreads(1,1,1)] void main() { result[0] = Nv(); result[AT] = 7; }
#endif
)";
static std::vector<BYTE> Compile(std::vector<LPCWSTR> args)
{
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH); *strrchr(exe, '\\') = 0;
    static HMODULE m = LoadLibraryExA((std::string(exe) + "\\obj\\nvexttest\\dxcompiler.dll").c_str(), NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    auto mk = (DxcCreateInstanceProc)GetProcAddress(m, "DxcCreateInstance");
    IDxcCompiler3* c; mk(CLSID_DxcCompiler, IID_PPV_ARGS(&c));
    DxcBuffer src = { HLSL, strlen(HLSL), CP_UTF8 }; IDxcResult* r = NULL; IDxcBlob* o = NULL; IDxcBlobUtf8* e = NULL;
    c->Compile(&src, args.data(), (UINT32)args.size(), NULL, IID_PPV_ARGS(&r));
    r->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&e), NULL); if (e && e->GetStringLength()) printf("%s\n", e->GetStringPointer());
    r->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&o), NULL);
    if (!o || !o->GetBufferSize()) { printf("FAIL  shader doesn't compile\n"); exit(1); }
    return std::vector<BYTE>((BYTE*)o->GetBufferPointer(), (BYTE*)o->GetBufferPointer() + o->GetBufferSize());
}
static NvExt Find(const std::vector<BYTE>& c) { NvExt e; NvExtAdd(e, c.data(), c.size()); return e; }

static bool Device()
{
    IDXGIFactory4* f; IDXGIAdapter1* a; DXGI_ADAPTER_DESC1 d = {}; CreateDXGIFactory1(IID_PPV_ARGS(&f));
    for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; ++i) { a->GetDesc1(&d); if (d.VendorId == 0x10DE) break; a = NULL; }
    if (!a || FAILED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&g_dev)))) { printf("skipped: no NVIDIA card\n"); return false; }
    HMODULE nv = LoadLibraryExW(L"nvapi64.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32); auto qi = (void* (*)(unsigned))GetProcAddress(nv, "nvapi_QueryInterface");
    ((int (*)())qi(0x0150E828))(); g_slot = (PFN_Slot)qi(0x43D867C0);
    ID3D12Device7* d7; g_dev->QueryInterface(IID_PPV_ARGS(&d7)); void** vt = *(void***)d7;
    MH_Initialize(); void* real = (void*)g_slot; MH_CreateHook(real, (void*)HookedSlot, (void**)&g_slot); MH_EnableHook(real); g_set = (PFN_Slot)real;
    g_crs = (PFN_CRS)vt[16]; g_cps = (PFN_CPS)vt[47]; g_cso = (PFN_CSO)vt[62]; g_atso = (PFN_ATSO)vt[66];
    return true;
}
struct CpsStream { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t0 = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE; ID3D12RootSignature* rs = NULL;
                   D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t1 = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS; D3D12_SHADER_BYTECODE cs = {}; };
// The compute shader writes all ones; whatever is in the counter if it was built without the extension.
static UINT Run(ID3D12RootSignature* rs, ID3D12PipelineState* p)
{
    ID3D12CommandQueue* q; ID3D12CommandAllocator* al; ID3D12GraphicsCommandList* cl; ID3D12Fence* f; ID3D12Resource *buf, *rb; ID3D12DescriptorHeap* dh; UINT v = 0, *m;
    D3D12_COMMAND_QUEUE_DESC qd = {}; g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)); g_dev->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&al)); g_dev->CreateCommandList(0, qd.Type, al, p, IID_PPV_ARGS(&cl)); g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f));
    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT }; D3D12_RESOURCE_DESC rd = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
    g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&buf)); hp.Type = D3D12_HEAP_TYPE_READBACK; rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&rb));
    D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE }; g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dh));
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {}; ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = 1; ud.Buffer.StructureByteStride = 256;
    g_dev->CreateUnorderedAccessView(NULL, NULL, &ud, dh->GetCPUDescriptorHandleForHeapStart());   // nothing bound there, but safely so
    cl->SetDescriptorHeaps(1, &dh); cl->SetComputeRootSignature(rs); cl->SetComputeRootDescriptorTable(0, dh->GetGPUDescriptorHandleForHeapStart()); cl->SetComputeRootUnorderedAccessView(1, buf->GetGPUVirtualAddress()); cl->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER b = {}; b.Transition = { buf, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE }; cl->ResourceBarrier(1, &b); cl->CopyResource(rb, buf); cl->Close();
    ID3D12CommandList* l = cl; q->ExecuteCommandLists(1, &l); q->Signal(f, 1); for (int i = 0; i < 5000 && f->GetCompletedValue() < 1; ++i) Sleep(1);
    if (SUCCEEDED(rb->Map(0, NULL, (void**)&m)) && m) { v = *m; rb->Unmap(0, NULL); }
    return v;
}
static ID3DBlob* ComputeRoot()
{
    D3D12_DESCRIPTOR_RANGE rg = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 1001, 0 }; D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].DescriptorTable = { 1, &rg }; rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp[1].Descriptor = { 1, 0 };
    D3D12_ROOT_SIGNATURE_DESC rd = { 2, rp, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_NONE }; ID3DBlob *rb = NULL, *er; D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &rb, &er); return rb;
}
static std::string g_dir;
static void StartGlidepath(const char* dir)
{
    g_dir = dir; if (g_dir.back() != '\\') g_dir += '\\';
    std::string ini = g_dir + "glidepath.ini";
    PsoSetLog(Log); PsoInit(ini.c_str(), g_dir.c_str()); RtPsoInit(ini.c_str(), g_dir.c_str(), Log);
    PsoDeviceReady(g_dev, D_CPS, g_crs); RtDeviceReady(g_dev, D_CSO, D_ATSO); PsoGameQueueReady();
}

// One launch of a game that uses the extension
static int Launch(const char* dir, bool second)
{
    if (!Device()) return 2;
    auto lib = Compile({ L"-T", L"lib_6_3", L"-D", L"LIB", L"-D", L"EXT" }), cs = Compile({ L"-T", L"cs_6_5", L"-D", L"EXT", L"-D", L"AT=1", L"-E", L"main" });
    StartGlidepath(dir);
    if (second) { g_watch = true; Sleep(9000); g_watch = false; }
    LONG before = g_calls;
    D3D12_DESCRIPTOR_RANGE rg[3] = { { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0 }, { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 2 }, { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 1001, 3 } };
    D3D12_ROOT_PARAMETER rp = {}; rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp.DescriptorTable = { 3, rg };
    D3D12_ROOT_SIGNATURE_DESC rd = { 1, &rp, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_NONE }; ID3DBlob *rb, *er; ID3D12RootSignature* rs = NULL;
    D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &rb, &er);
    PsoCreateRootSignature(g_dev, 0, rb->GetBufferPointer(), rb->GetBufferSize(), IID_PPV_ARGS(&rs), g_crs);
    // a collection, then the pipeline made from it
    D3D12_EXPORT_DESC ed[2] = { { L"Gen_1", L"Gen" }, { L"Miss_1", L"Miss" } }; D3D12_DXIL_LIBRARY_DESC ld = { { lib.data(), lib.size() }, 2, ed };
    D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 }; D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 }; D3D12_GLOBAL_ROOT_SIGNATURE gs = { rs };
    D3D12_STATE_SUBOBJECT s1[4] = { { D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &ld }, { D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc }, { D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc }, { D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &gs } };
    D3D12_STATE_OBJECT_DESC d1 = { D3D12_STATE_OBJECT_TYPE_COLLECTION, 4, s1 }; ID3D12StateObject *col = NULL, *pipe = NULL; ID3D12PipelineState* pso = NULL;
    g_set(g_dev, 0, 1001); HRESULT h1 = RtCreate(g_dev, &d1, NULL, IID_PPV_ARGS(&col), D_CSO, D_ATSO); g_set(g_dev, ~0u, 0);
    D3D12_EXISTING_COLLECTION_DESC ec = { col, 0, NULL }; D3D12_STATE_SUBOBJECT s2[3] = { { D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION, &ec }, s1[1], s1[2] };
    D3D12_STATE_OBJECT_DESC d2 = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 3, s2 };
    g_set(g_dev, 0, 1001); HRESULT h2 = col ? RtCreate(g_dev, &d2, NULL, IID_PPV_ARGS(&pipe), D_CSO, D_ATSO) : E_FAIL; g_set(g_dev, ~0u, 0);
    ID3D12RootSignature* crs = NULL; ID3DBlob* cb = ComputeRoot(); PsoCreateRootSignature(g_dev, 0, cb->GetBufferPointer(), cb->GetBufferSize(), IID_PPV_ARGS(&crs), g_crs);
    CpsStream st; st.rs = crs; st.cs = { cs.data(), cs.size() }; D3D12_PIPELINE_STATE_STREAM_DESC sd = { sizeof(st), &st };
    g_set(g_dev, 0, 1001); HRESULT h3 = PsoCreateStream(g_dev, &sd, IID_PPV_ARGS(&pso), D_CPS); g_set(g_dev, ~0u, 0);
    Check(SUCCEEDED(h1) && SUCCEEDED(h2) && SUCCEEDED(h3), "the game gets its three pipelines");
    if (!col || !pipe || !pso) return 1;
    std::string now = StackOf(col, &d1); UINT ones = Run(crs, pso);
    Check(ones == ~0u, "the compute shader gives the extension's answer");
    char p[MAX_PATH]; sprintf_s(p, "%sseen.txt", g_dir.c_str()); char was[256] = ""; FILE* f = NULL;
    if (!second) { fopen_s(&f, p, "w"); fputs(now.c_str(), f); fclose(f); Sleep(3000); RtExit(); }
    else
    {
        fopen_s(&f, p, "r"); fgets(was, sizeof(was), f); fclose(f);
        Check(g_calls == before, "all three come from the preload");
        Check(g_wrong == 0 && g_right >= 2, "each is built with the extension on");
        Check(now == was, "the ray tracing shaders are the same as the ones the game made itself on the first launch");
        printf("    built by Glidepath: %ld with the extension's shaders (%ld right, %ld wrong), %ld others\n", g_ext, g_right, g_wrong, g_plain);
        // Glidepath's switch must not stay on for the thread's next pipeline
        ID3D12PipelineState* off = NULL; NvExt e = Find(cs); { NvExtScope x(g_dev, e); Check(x.ok && t_slot == 0 && t_space == 1001, "the switch is on during a build"); }
        Check(t_slot == ~0u, "and off again after it");
        // another shader: for one it has built already the driver returns that build, whatever the switch says
        auto cs2 = Compile({ L"-T", L"cs_6_5", L"-D", L"EXT", L"-D", L"AT=2", L"-E", L"main" }); st.cs = { cs2.data(), cs2.size() };
        g_cps(g_dev, &sd, IID_PPV_ARGS(&off)); Check(off && Run(crs, off) != ~0u, "built without it, the way Glidepath did until now, the answer is wrong");
        off = NULL; g_set(g_dev, 0, 1001); g_cps(g_dev, &sd, IID_PPV_ARGS(&off)); g_set(g_dev, ~0u, 0);
        printf("    the game's own correct request after that wrong build: %s\n", off && Run(crs, off) == ~0u ? "right" : "gets the wrong one too");
    }
    Check(g_dev->GetDeviceRemovedReason() == S_OK, "the device is fine");
    return g_bad ? 1 : 0;
}

// A stand-in: the game's call returns at once and a worker builds the pipeline
static int StandIn(const char* dir)
{
    if (!Device()) return 2;
    auto cs = Compile({ L"-T", L"cs_6_5", L"-D", L"EXT", L"-D", L"AT=3", L"-E", L"main" });
    std::string ini = std::string(dir) + "\\glidepath.ini"; for (const char* k : { "Async", "AsyncCompute" }) WritePrivateProfileStringA("Shaders", k, "1", ini.c_str());
    WritePrivateProfileStringA("Shaders", "AsyncAfterLoadMs", "0", ini.c_str());
    StartGlidepath(dir); g_watch = true;
    ID3D12RootSignature* crs = NULL; ID3DBlob* cb = ComputeRoot(); PsoCreateRootSignature(g_dev, 0, cb->GetBufferPointer(), cb->GetBufferSize(), IID_PPV_ARGS(&crs), g_crs);
    CpsStream st; st.rs = crs; st.cs = { cs.data(), cs.size() }; D3D12_PIPELINE_STATE_STREAM_DESC sd = { sizeof(st), &st }; ID3D12PipelineState *pso = NULL, *real = NULL;
    g_set(g_dev, 0, 1001); HRESULT h = PsoCreateStream(g_dev, &sd, IID_PPV_ARGS(&pso), D_CPS);
    Check(SUCCEEDED(h) && PsoIsProxy(pso), "the game gets a stand-in");
    Check(t_slot == 0 && t_space == 1001, "the game's own switch is left alone"); g_set(g_dev, ~0u, 0);
    Sleep(2000); Check(g_right == 1 && g_wrong == 0, "the worker builds it with the extension on");
    h = PsoCreateStream(g_dev, &sd, IID_PPV_ARGS(&real), D_CPS);   // held by now
    Check(SUCCEEDED(h) && !PsoIsProxy(real) && Run(crs, real) == ~0u, "and it gives the extension's answer");
    DeleteFileA(ini.c_str());
    return g_bad ? 1 : 0;
}

static int Recording(const char* dir, UINT space)
{
    g_space = space; if (!Device()) return 2;
    g_watch = true; StartGlidepath(dir);
    for (LONG last = -1; last != g_calls || g_calls == 0; ) { last = g_calls; Sleep(12000); }
    printf("built by Glidepath: %ld | with the extension's shaders %ld: %ld right, %ld wrong (the driver itself shows it for %ld) | others %ld | device 0x%08lX\n", g_calls, g_ext, g_right, g_wrong, g_differs, g_plain, (long)g_dev->GetDeviceRemovedReason());
    return g_wrong || !g_right;
}

static LONG WINAPI Crashed(EXCEPTION_POINTERS* x)
{
    HMODULE m = NULL; char n[MAX_PATH] = ""; void* a = x->ExceptionRecord->ExceptionAddress;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m); GetModuleFileNameA(m, n, MAX_PATH);
    printf("FAIL  crashed: 0x%08lX at %s+0x%llX\n", x->ExceptionRecord->ExceptionCode, n, (unsigned long long)((BYTE*)a - (BYTE*)m));
    ExitProcess(3);
}

// Older shaders (SM 5.0 / 5.1, built by fxc) name their bindings in another place (RDEF): built here with Windows' own compiler.
#include <d3dcompiler.h>
static NvExt Old(const char* target, const char* reg)
{
    std::string src = "struct S { uint op; uint4 s0; uint pad[59]; }; RWStructuredBuffer<S> g_NvidiaExt : register(" + std::string(reg) + "); RWBuffer<uint> o : register(u1);\n"
                      "[numthreads(1,1,1)] void main() { uint i = g_NvidiaExt.IncrementCounter(); g_NvidiaExt[i].op = 71; o[0] = i; }";
    static auto compile = (pD3DCompile)GetProcAddress(LoadLibraryA("d3dcompiler_47.dll"), "D3DCompile");
    ID3DBlob* b = NULL; ID3DBlob* err = NULL; NvExt e;
    if (compile && SUCCEEDED(compile(src.data(), src.size(), NULL, NULL, NULL, "main", target, 0, 0, &b, &err)) && b) NvExtAdd(e, b->GetBufferPointer(), b->GetBufferSize());
    else printf("  %s %s: not compiled: %s\n", target, reg, err ? (const char*)err->GetBufferPointer() : "no d3dcompiler_47.dll");
    if (b) b->Release(); if (err) err->Release();
    return e;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    SetUnhandledExceptionFilter(Crashed);
    if (argc == 4 && !strcmp(argv[1], "rec")) ExitProcess(Recording(argv[2], atoi(argv[3])));
    if (argc == 3 && !strcmp(argv[1], "stand-in")) ExitProcess(StandIn(argv[2]));
    if (argc == 3) ExitProcess(Launch(argv[2], !strcmp(argv[1], "second")));
    // finding the register
    NvExt e = Find(Compile({ L"-T", L"lib_6_3", L"-D", L"LIB", L"-D", L"EXT" })); Check(e.state == 1 && e.slot == 0 && e.space == 1001, "ray tracing library: u0, space1001");
    e = Find(Compile({ L"-T", L"cs_6_5", L"-D", L"EXT", L"-D", L"AT=1", L"-E", L"main" }));       Check(e.state == 1 && e.slot == 0 && e.space == 1001, "compute shader: u0, space1001");
    e = Find(Compile({ L"-T", L"lib_6_3", L"-D", L"LIB" }));                      Check(e.state == 0, "ordinary library: nothing");
    e = Find(Compile({ L"-T", L"cs_6_5", L"-D", L"AT=1", L"-E", L"main" }));                      Check(e.state == 0, "ordinary compute shader: nothing");
    e = Find(Compile({ L"-T", L"cs_6_5", L"-D", L"COUNTER", L"-D", L"AT=1", L"-E", L"main" }));   Check(e.state == 0, "a game's own buffer with a counter: nothing");
    e = Find(Compile({ L"-T", L"cs_6_5", L"-D", L"NONAME", L"-D", L"AT=1", L"-E", L"main" }));    Check(e.state == -1 && !NvExtKnown(e), "a counter in another space without the name: left to the game");
    e = Old("cs_5_0", "u3");         Check(e.state == 1 && e.slot == 3 && e.space == 0, "SM 5.0 compute shader: u3");
    e = Old("cs_5_1", "u3, space7"); Check(e.state == 1 && e.slot == 3 && e.space == 7, "SM 5.1 compute shader: u3, space7");
    auto cut = Compile({ L"-T", L"lib_6_3", L"-D", L"LIB", L"-D", L"EXT" }); int tried = 0;
    for (size_t n = 0; n < cut.size(); n += 7, ++tried) { std::vector<BYTE> c(cut.begin(), cut.begin() + n); Find(c); }
    for (size_t i = 24; i < cut.size() && i < 6000; ++i, ++tried) { auto c = cut; c[i] ^= 0xFF; Find(c); }
    Check(true, (std::to_string(tried) + " damaged shaders read without a crash").c_str());
    char exe[MAX_PATH], tmp[MAX_PATH], dir[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH); GetTempPathA(MAX_PATH, tmp);
    sprintf_s(dir, "%snvexttest_%lu", tmp, GetCurrentProcessId()); CreateDirectoryA(dir, NULL);
    for (const char* run : { "first", "second", "stand-in" })
    {
        printf("--- %s\n", run);
        std::string cl = std::string("\"") + exe + "\" " + run + " \"" + dir + "\""; STARTUPINFOA si = { sizeof(si) }; PROCESS_INFORMATION pi; DWORD code = 1;
        if (CreateProcessA(NULL, &cl[0], NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) { WaitForSingleObject(pi.hProcess, 120000); GetExitCodeProcess(pi.hProcess, &code); }
        if (code == 2) return 0;
        if (code) ++g_bad;
    }
    for (const char* f : { "glidepath_pipelines.bin", "glidepath_rtpipelines.bin", "seen.txt" }) DeleteFileA((std::string(dir) + "\\" + f).c_str());
    RemoveDirectoryA(dir);
    printf(g_bad ? "\n%d FAILED\n" : "\nall good\n", g_bad);
    return g_bad != 0;
}
