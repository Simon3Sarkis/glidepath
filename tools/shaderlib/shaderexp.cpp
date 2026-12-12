// ============================================================================
//  glidepath-precompile.exe - Standalone offline D3D12 shader pre-compiler
// ----------------------------------------------------------------------------
//  Reads a game's glidepath_pipelines.bin (GPPSO001) and compiles every
//  recorded pipeline into the GPU driver's persistent disk cache (NVIDIA
//  DXCache / AMD DxCache) BEFORE the game launches.
//
//  Because NVIDIA indexes DXCache per executable filename, pass
//    --stage-exe <GameExeName.exe>
//  and this tool copies itself to %TEMP%\GlidepathWarm\<GameExeName.exe>,
//  runs the compilation under that exact filename, and cleans up on exit.
//
//  Usage:
//    glidepath-precompile.exe --pipelines <path> [--threads N] [--stage-exe Name.exe]
//    glidepath-precompile.exe --gpu-info
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <atomic>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

static const char FILE_MAGIC[8] = { 'G', 'P', 'P', 'S', 'O', '0', '0', '1' };

struct Blob { const BYTE* p; UINT32 n; };

template <class T> struct alignas(void*) Sub { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; T inner; };
enum Kind { K_RAW, K_ROOTSIG, K_SHADER, K_INPUT, K_SO, K_CACHED, K_VIEWINST };
struct SubInfo { size_t off, size, innerSize; Kind kind; };
#define SI(T, k) SubInfo{ offsetof(Sub<T>, inner), sizeof(Sub<T>), sizeof(T), k }

static bool Info(UINT type, SubInfo& si)
{
    switch (type)
    {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:        si = SI(ID3D12RootSignature*, K_ROOTSIG); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:                    si = SI(D3D12_SHADER_BYTECODE, K_SHADER); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:         si = SI(D3D12_STREAM_OUTPUT_DESC, K_SO); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:                 si = SI(D3D12_BLEND_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:           si = SI(UINT, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:            si = SI(D3D12_RASTERIZER_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:         si = SI(D3D12_DEPTH_STENCIL_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:          si = SI(D3D12_INPUT_LAYOUT_DESC, K_INPUT); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:    si = SI(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:    si = SI(D3D12_PRIMITIVE_TOPOLOGY_TYPE, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: si = SI(D3D12_RT_FORMAT_ARRAY, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:  si = SI(DXGI_FORMAT, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:           si = SI(DXGI_SAMPLE_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:             si = SI(UINT, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:            si = SI(D3D12_CACHED_PIPELINE_STATE, K_CACHED); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:                 si = SI(D3D12_PIPELINE_STATE_FLAGS, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:        si = SI(D3D12_DEPTH_STENCIL_DESC1, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:       si = SI(D3D12_VIEW_INSTANCING_DESC, K_VIEWINST); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:        si = SI(D3D12_DEPTH_STENCIL_DESC2, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1:           si = SI(D3D12_RASTERIZER_DESC1, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2:           si = SI(D3D12_RASTERIZER_DESC2, K_RAW); return true;
    }
    return false;
}

static bool PickHardwareAdapter(IDXGIAdapter1** outAdapter, std::string& outName, std::string& outDriver, UINT64& outVramMB)
{
    IDXGIFactory4* fac = NULL;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) || !fac) return false;

    IDXGIAdapter1* best = NULL;
    SIZE_T bestMem = 0;
    DXGI_ADAPTER_DESC1 bestDesc = {};

    for (UINT i = 0; ; ++i)
    {
        IDXGIAdapter1* a = NULL;
        if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d = {};
        a->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
        {
            if (d.DedicatedVideoMemory > bestMem || !best)
            {
                if (best) best->Release();
                best = a;
                bestMem = d.DedicatedVideoMemory;
                bestDesc = d;
                continue;
            }
        }
        a->Release();
    }
    fac->Release();
    if (!best) return false;

    char nameBuf[256] = {};
    WideCharToMultiByte(CP_UTF8, 0, bestDesc.Description, -1, nameBuf, sizeof(nameBuf), NULL, NULL);
    outName = nameBuf;
    outVramMB = (UINT64)(bestDesc.DedicatedVideoMemory >> 20);

    LARGE_INTEGER drv = {};
    if (SUCCEEDED(best->CheckInterfaceSupport(__uuidof(IDXGIDevice), &drv)))
    {
        WORD a = HIWORD(drv.HighPart), b = LOWORD(drv.HighPart);
        WORD c = HIWORD(drv.LowPart),  d = LOWORD(drv.LowPart);
        char vbuf[64];
        snprintf(vbuf, sizeof(vbuf), "%u.%u.%u.%u", a, b, c, d);
        outDriver = vbuf;
    }
    else outDriver = "unknown";

    *outAdapter = best;
    return true;
}

struct WorkCtx
{
    ID3D12Device2* dev = NULL;
    std::unordered_map<std::string, Blob> shaders;
    std::unordered_map<UINT64, ID3D12RootSignature*> rsMade;
    std::vector<std::string> keys;
    std::atomic<size_t> next{ 0 };
    std::atomic<size_t> done{ 0 };
    std::atomic<size_t> built{ 0 };
    std::atomic<size_t> failed{ 0 };
    std::atomic<bool>   stop{ false };
};

static int g_mut = 0, g_seed = 1;
static ID3D12RootSignature* g_rsOverride = NULL;
struct Blob;
static std::unordered_map<UINT64, std::pair<const BYTE*, size_t>> g_rsBytes;
static thread_local bool t_applied;
static const DXGI_FORMAT kFmts[] = { DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM,
    DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R32G32B32A32_FLOAT };
static HRESULT BuildOne(WorkCtx& ctx, const std::string& key)
{
    t_applied = (g_mut == 0 || g_mut == 5);
    size_t total = 0;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q];
        UINT32 len = *(const UINT32*)&key[q + 4];
        SubInfo si;
        if (!Info(type, si)) return E_INVALIDARG;
        total += si.size;
        q += 8 + len;
    }
    std::vector<UINT64> stream((total + 7) / 8 + 1);
    BYTE* w = (BYTE*)stream.data();
    std::vector<std::vector<D3D12_INPUT_ELEMENT_DESC>> layouts;
    std::vector<std::string> names;
    std::vector<std::vector<D3D12_VIEW_INSTANCE_LOCATION>> views;
    names.reserve(64);
    size_t off = 0;

    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q];
        UINT32 len = *(const UINT32*)&key[q + 4];
        const char* pay = &key[q + 8];
        q += 8 + len;
        SubInfo si; Info(type, si);
        BYTE* sub = w + off;
        *(UINT*)sub = type;
        BYTE* in = sub + si.off;
        off += si.size;

        switch (si.kind)
        {
        case K_RAW: memcpy(in, pay, std::min<size_t>(len, si.innerSize)); break;
        case K_ROOTSIG:
        {
            UINT64 h = *(const UINT64*)pay;
            ID3D12RootSignature* rs = NULL;
            if (g_rsOverride) { *(ID3D12RootSignature**)in = g_rsOverride; break; }
            if (h)
            {
                auto it = ctx.rsMade.find(h);
                if (it == ctx.rsMade.end() || !it->second) return E_FAIL;
                rs = it->second;
            }
            *(ID3D12RootSignature**)in = rs;
            break;
        }
        case K_SHADER:
        {
            UINT32 n = *(const UINT32*)(pay + 16);
            D3D12_SHADER_BYTECODE sb = {};
            if (n)
            {
                std::string dg(pay, 16);
                auto it = ctx.shaders.find(dg);
                if (it == ctx.shaders.end() || !it->second.p || it->second.n != n) return E_FAIL;
                sb.pShaderBytecode = it->second.p;
                sb.BytecodeLength = n;
            }
            memcpy(in, &sb, sizeof(sb));
            break;
        }
        case K_INPUT:
        {
            const char* r = pay;
            UINT32 n = *(const UINT32*)r; r += 4;
            layouts.emplace_back(n);
            auto& els = layouts.back();
            for (UINT32 i = 0; i < n; ++i)
            {
                UINT32 ln = *(const UINT32*)r; r += 4;
                names.emplace_back(r, ln); r += ln;
                const UINT32* f = (const UINT32*)r; r += 24;
                els[i] = { NULL, f[0], (DXGI_FORMAT)f[1], f[2], f[3], (D3D12_INPUT_CLASSIFICATION)f[4], f[5] };
            }
            size_t first = names.size() - n;
            for (UINT32 i = 0; i < n; ++i) els[i].SemanticName = names[first + i].c_str();
            D3D12_INPUT_LAYOUT_DESC il = { n ? els.data() : NULL, n };
            memcpy(in, &il, sizeof(il));
            break;
        }
        case K_SO:
        {
            D3D12_STREAM_OUTPUT_DESC so = {};
            so.RasterizedStream = *(const UINT32*)pay;
            memcpy(in, &so, sizeof(so));
            break;
        }
        case K_CACHED: break;
        case K_VIEWINST:
        {
            const UINT32* f = (const UINT32*)pay;
            views.emplace_back(f[2]);
            if (f[2]) memcpy(views.back().data(), pay + 12, f[2] * sizeof(D3D12_VIEW_INSTANCE_LOCATION));
            D3D12_VIEW_INSTANCING_DESC vi = { f[0], f[2] ? views.back().data() : NULL, (D3D12_VIEW_INSTANCING_FLAGS)f[1] };
            memcpy(in, &vi, sizeof(vi));
            break;
        }
        }
    }

    // experiment: change one kind of state (g_mut) before creating
    {
        size_t o2 = 0; DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
        for (size_t q = 0; q + 8 <= key.size(); )
        {
            UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4]; q += 8 + len;
            SubInfo si; Info(type, si);
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) dsv = *(DXGI_FORMAT*)(w + o2 + si.off);
            o2 += si.size;
        }
        o2 = 0;
        for (size_t q = 0; q + 8 <= key.size(); )
        {
            UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4]; q += 8 + len;
            SubInfo si; Info(type, si);
            BYTE* in = w + o2 + si.off; o2 += si.size;
            if (g_mut == 1 && type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS)
            {
                D3D12_RT_FORMAT_ARRAY* a = (D3D12_RT_FORMAT_ARRAY*)in;
                if (a->NumRenderTargets >= 1)
                    for (int j = 0; j < 7; ++j) { DXGI_FORMAT f = kFmts[(g_seed * 3 + j) % 7]; if (f != a->RTFormats[0]) { a->RTFormats[0] = f; t_applied = true; break; } }
            }
            if (g_mut == 2 && type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND)
            {
                D3D12_BLEND_DESC* bd = (D3D12_BLEND_DESC*)in;
                D3D12_RENDER_TARGET_BLEND_DESC& r = bd->RenderTarget[0];
                D3D12_BLEND s1 = g_seed == 1 ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_ONE, d1 = g_seed == 1 ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ONE;
                if (r.BlendEnable && r.SrcBlend == s1 && r.DestBlend == d1) { s1 = D3D12_BLEND_DEST_COLOR; d1 = D3D12_BLEND_ZERO; }
                r.BlendEnable = TRUE; r.LogicOpEnable = FALSE; r.SrcBlend = s1; r.DestBlend = d1; r.BlendOp = D3D12_BLEND_OP_ADD;
                r.SrcBlendAlpha = D3D12_BLEND_ONE; r.DestBlendAlpha = D3D12_BLEND_ZERO; r.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                if (!r.RenderTargetWriteMask) r.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                t_applied = true;
            }
            if (g_mut == 4 && dsv != DXGI_FORMAT_UNKNOWN && (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL ||
                type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2))
            {
                BOOL* en = (BOOL*)in; D3D12_COMPARISON_FUNC* fn = (D3D12_COMPARISON_FUNC*)(in + 8);
                D3D12_COMPARISON_FUNC want = g_seed == 1 ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_LESS;
                if (*en && *fn == want) want = D3D12_COMPARISON_FUNC_EQUAL;
                *en = TRUE; *fn = want; t_applied = true;
            }
        }
        if (g_mut == 3 && !layouts.empty() && !layouts.back().empty())
        {
            auto& e = layouts.back().back();
            e.InputSlot = (e.InputSlot + 1 + g_seed) % 16; t_applied = true;
        }
    }
    if (!t_applied) return S_FALSE;
    D3D12_PIPELINE_STATE_STREAM_DESC sd = { total, w };
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = ctx.dev->CreatePipelineState(&sd, IID_PPV_ARGS(&pso));
    if (SUCCEEDED(hr) && pso) pso->Release();   // driver disk cache is now warm; free RAM immediately
    return hr;
}

static DWORD WINAPI WorkerProc(LPVOID param)
{
    WorkCtx& ctx = *(WorkCtx*)param;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;)
    {
        if (ctx.stop.load(std::memory_order_relaxed)) break;
        size_t i = ctx.next.fetch_add(1, std::memory_order_relaxed);
        if (i >= ctx.keys.size()) break;
        HRESULT hr = BuildOne(ctx, ctx.keys[i]);
        if (SUCCEEDED(hr)) ctx.built.fetch_add(1, std::memory_order_relaxed);
        else
        {
            ctx.failed.fetch_add(1, std::memory_order_relaxed);
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == E_OUTOFMEMORY)
                ctx.stop.store(true, std::memory_order_relaxed);
        }
        ctx.done.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

static int StageAndRun(const std::string& exeName, const std::string& pipelinesPath, int threads, int limit)
{
    // Validate exeName is a bare filename (no path traversal)
    if (exeName.empty() || exeName.find('\\') != std::string::npos || exeName.find('/') != std::string::npos ||
        exeName.find(':') != std::string::npos)
    {
        fprintf(stderr, "ERROR invalid --stage-exe name: %s\n", exeName.c_str());
        return 2;
    }

    char selfPath[MAX_PATH] = {};
    GetModuleFileNameA(NULL, selfPath, MAX_PATH);
    char tempDir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tempDir);
    std::string stageDir = std::string(tempDir) + "GlidepathWarm";
    CreateDirectoryA(stageDir.c_str(), NULL);
    std::string stagedExe = stageDir + "\\" + exeName;

    if (!CopyFileA(selfPath, stagedExe.c_str(), FALSE))
    {
        fprintf(stderr, "ERROR failed to stage %s (err %lu)\n", stagedExe.c_str(), GetLastError());
        return 3;
    }

    std::string cmd = "\"" + stagedExe + "\" --pipelines \"" + pipelinesPath + "\" --threads " + std::to_string(threads);
    if (limit > 0) cmd += " --limit " + std::to_string(limit);

    STARTUPINFOA si = {}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    std::vector<char> cmdBuf(cmd.begin(), cmd.end()); cmdBuf.push_back('\0');

    BOOL ok = CreateProcessA(stagedExe.c_str(), cmdBuf.data(), NULL, NULL, TRUE, 0, NULL, stageDir.c_str(), &si, &pi);
    DWORD exitCode = 4;
    if (ok)
    {
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    else
    {
        fprintf(stderr, "ERROR CreateProcess failed (err %lu)\n", GetLastError());
    }
    DeleteFileA(stagedExe.c_str());
    return (int)exitCode;
}

static bool Eligible(const std::string& key)
{
    bool vs = false, ps = false, rt = false, other = false;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4]; const char* pay = &key[q + 8]; q += 8 + len;
        UINT32 n = (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS ||
                    type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS ||
                    type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS) ? *(const UINT32*)(pay + 16) : 0;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS && n) vs = true;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS && n) ps = true;
        if ((type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS ||
             type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS) && n) other = true;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS && ((const D3D12_RT_FORMAT_ARRAY*)pay)->NumRenderTargets >= 1) rt = true;
    }
    return vs && ps && rt && !other;
}
static double QMs() { static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f); LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart * 1000.0 / f.QuadPart; }
static int RunExp(WorkCtx& ctx, int n, const char* out)
{
    std::vector<size_t> pick;
    std::vector<size_t> el;
    for (size_t i = 0; i < ctx.keys.size(); ++i) if (Eligible(ctx.keys[i])) el.push_back(i);
    size_t step = el.size() / (n ? n : 1); if (!step) step = 1;
    for (size_t i = 0; i < el.size() && (int)pick.size() < n; i += step) pick.push_back(el[i]);
    printf("EXP eligible %zu picked %zu seed %d\n", el.size(), pick.size(), g_seed); fflush(stdout);
    FILE* o = NULL; fopen_s(&o, out, "w");
    fprintf(o, "pipe,pos,mut,ms,hr\n");
    for (size_t k = 0; k < pick.size(); ++k)
    {
        const int evenOrder[] = { 0, 1, 2, 3, 4, 5 }, oddOrder[] = { 1, 0, 2, 3, 4, 5 };
        const int* ord = (k & 1) ? oddOrder : evenOrder;
        for (int pos = 0; pos < 6; ++pos)
        {
            g_mut = ord[pos];
            double t0 = QMs();
            HRESULT hr = BuildOne(ctx, ctx.keys[pick[k]]);
            double ms = QMs() - t0;
            fprintf(o, "%zu,%d,%d,%.3f,0x%08lX\n", pick[k], pos, g_mut, ms, (unsigned long)hr);
        }
        if (k % 10 == 9) { printf("EXP %zu of %zu\n", k + 1, pick.size()); fflush(stdout); fflush(o); }
    }
    fclose(o);
    printf("EXP done\n");
    return 0;
}

static bool Digests(const std::string& key, std::string& vs, std::string& ps)
{
    vs.clear(); ps.clear();
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4]; const char* pay = &key[q + 8]; q += 8 + len;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS && *(const UINT32*)(pay + 16)) vs.assign(pay, 16);
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS && *(const UINT32*)(pay + 16)) ps.assign(pay, 16);
    }
    return !vs.empty() && !ps.empty();
}
// A = (V1, P1), B = (V2, P2), C = (V1, P2): all three recorded pipelines, shaders unused by other triples
static int RunCross(WorkCtx& ctx, int n, const char* out)
{
    std::unordered_map<std::string, std::vector<size_t>> byVs, byPs;
    std::vector<std::pair<std::string, std::string>> d(ctx.keys.size());
    for (size_t i = 0; i < ctx.keys.size(); ++i)
        if (Eligible(ctx.keys[i]) && Digests(ctx.keys[i], d[i].first, d[i].second)) { byVs[d[i].first].push_back(i); byPs[d[i].second].push_back(i); }
    std::unordered_set<std::string> used;
    FILE* o = NULL; fopen_s(&o, out, "w");
    fprintf(o, "triple,which,ms,hr\n");
    int made = 0;
    for (size_t c = 0; c < ctx.keys.size() && made < n; c += 7)
    {
        if (d[c].first.empty()) continue;
        const std::string &v1 = d[c].first, &p2 = d[c].second;
        if (used.count(v1) || used.count(p2)) continue;
        size_t A = SIZE_MAX, B = SIZE_MAX;
        for (size_t a : byVs[v1]) if (d[a].second != p2 && !used.count(d[a].second)) { A = a; break; }
        if (A == SIZE_MAX) continue;
        for (size_t b : byPs[p2]) if (d[b].first != v1 && !used.count(d[b].first) && d[b].first != d[A].second && d[A].second != d[b].first) { B = b; break; }
        if (B == SIZE_MAX || d[B].first == d[A].first) continue;
        used.insert(v1); used.insert(p2); used.insert(d[A].second); used.insert(d[B].first);
        size_t order[4] = { A, B, c, c };
        const char* nm[4] = { "A", "B", "C", "C2" };
        for (int k = 0; k < 4; ++k)
        {
            g_mut = 0;
            double t0 = QMs();
            HRESULT hr = BuildOne(ctx, ctx.keys[order[k]]);
            fprintf(o, "%d,%s,%.3f,0x%08lX\n", made, nm[k], QMs() - t0, (unsigned long)hr);
        }
        ++made;
    }
    fclose(o);
    printf("CROSS %d triples\n", made);
    return 0;
}

// ---- generated root signature from the shaders' PSV0 resource bindings
struct Bind { UINT type, space, lo, hi; };
static bool Psv0(const Blob& b, std::vector<Bind>& out)
{
    if (b.n < 32 || memcmp(b.p, "DXBC", 4)) return false;
    UINT32 cnt = *(const UINT32*)(b.p + 28);
    for (UINT32 i = 0; i < cnt; ++i)
    {
        UINT32 off = *(const UINT32*)(b.p + 32 + 4 * i);
        if (off + 8 > b.n || memcmp(b.p + off, "PSV0", 4)) continue;
        const BYTE* d = b.p + off + 8; UINT32 sz = *(const UINT32*)(b.p + off + 4);
        UINT32 rti = *(const UINT32*)d; const BYTE* q = d + 4 + rti;
        if (q + 4 > d + sz) return true;
        UINT32 rc = *(const UINT32*)q; q += 4;
        if (!rc) return true;
        UINT32 es = *(const UINT32*)q; q += 4;
        for (UINT32 r = 0; r < rc && q + es <= d + sz; ++r, q += es)
        {
            const UINT32* f = (const UINT32*)q;
            out.push_back({ f[0], f[1], f[2], f[3] });
        }
        return true;
    }
    return false;
}
static std::unordered_map<std::string, ID3D12RootSignature*> g_genRs;
static ID3D12RootSignature* GenRs(ID3D12Device2* dev, const std::vector<Bind>& bs)
{
    std::vector<D3D12_DESCRIPTOR_RANGE1> res, smp, unb;
    for (auto& b : bs)
    {
        D3D12_DESCRIPTOR_RANGE_TYPE t;
        if (b.type == 1) t = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        else if (b.type == 2) t = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
        else if (b.type >= 3 && b.type <= 5) t = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        else if (b.type >= 6 && b.type <= 9) t = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        else continue;
        bool unbounded = b.hi == 0xFFFFFFFF;
        D3D12_DESCRIPTOR_RANGE1 r = { t, unbounded ? UINT_MAX : b.hi - b.lo + 1, b.lo, b.space,
            t == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER ? D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE
                : D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE,
            unbounded ? 0u : D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND };
        if (unbounded) unb.push_back(r); else (t == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER ? smp : res).push_back(r);
    }
    std::vector<D3D12_ROOT_PARAMETER1> ps;
    auto table = [&](D3D12_DESCRIPTOR_RANGE1* r, UINT n) { D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p.DescriptorTable = { n, r }; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; ps.push_back(p); };
    if (!res.empty()) table(res.data(), (UINT)res.size());
    if (!smp.empty()) table(smp.data(), (UINT)smp.size());
    for (auto& u : unb) table(&u, 1);
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd = {}; vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1 = { (UINT)ps.size(), ps.data(), 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
        D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED };
    ID3DBlob* blob = NULL; ID3DBlob* err = NULL;
    if (FAILED(D3D12SerializeVersionedRootSignature(&vd, &blob, &err))) { if (err) { printf("RS error %s\n", (char*)err->GetBufferPointer()); err->Release(); } return NULL; }
    std::string k((const char*)blob->GetBufferPointer(), blob->GetBufferSize());
    auto it = g_genRs.find(k);
    ID3D12RootSignature* rs = it != g_genRs.end() ? it->second : NULL;
    if (!rs && SUCCEEDED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs)))) g_genRs[k] = rs;
    blob->Release();
    return rs;
}
static void ShaderDigests(const std::string& key, std::vector<std::string>& out, bool& compute)
{
    compute = false;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4]; const char* pay = &key[q + 8]; q += 8 + len;
        SubInfo si; if (!Info(type, si) || si.kind != K_SHADER) continue;
        if (*(const UINT32*)(pay + 16)) out.push_back(std::string(pay, 16));
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) compute = true;
    }
}
// per pipeline: G = built with a generated root signature (empty driver cache), R = the recorded pipeline right after
static int RunRs(WorkCtx& ctx, int n, const char* out)
{
    FILE* o = NULL; fopen_s(&o, out, "w");
    fprintf(o, "pipe,kind,step,ms,hr\n");
    int made[2] = {}, rsFail = 0;
    std::unordered_set<std::string> used;
    for (size_t i = 0; i < ctx.keys.size() && (made[0] < n || made[1] < n); i += 13)
    {
        std::vector<std::string> dg; bool cs;
        ShaderDigests(ctx.keys[i], dg, cs);
        if (!cs && !Eligible(ctx.keys[i])) continue;
        if (made[cs] >= n) continue;
        bool fresh = true; for (auto& d : dg) if (used.count(d)) fresh = false;
        if (!fresh) continue;
        std::vector<Bind> bs;
        for (auto& d : dg) { auto it = ctx.shaders.find(d); if (it != ctx.shaders.end()) Psv0(it->second, bs); }
        ID3D12RootSignature* rs = GenRs(ctx.dev, bs);
        if (!rs) { ++rsFail; continue; }
        for (auto& d : dg) used.insert(d);
        g_mut = 0;
        g_rsOverride = rs;
        double t0 = QMs(); HRESULT hr = BuildOne(ctx, ctx.keys[i]); double t1 = QMs();
        g_rsOverride = NULL;
        HRESULT hr2 = BuildOne(ctx, ctx.keys[i]); double t2 = QMs();
        fprintf(o, "%zu,%s,G,%.3f,0x%08lX\n%zu,%s,R,%.3f,0x%08lX\n", i, cs ? "compute" : "graphics", t1 - t0, (unsigned long)hr, i, cs ? "compute" : "graphics", t2 - t1, (unsigned long)hr2);
        ++made[cs];
    }
    fclose(o);
    printf("RS %d graphics %d compute, %d root signatures failed to build\n", made[0], made[1], rsFail);
    return 0;
}

// ---- Unreal Engine 5 root signature rule, from the shaders' own PSV0 bindings
static std::vector<D3D12_STATIC_SAMPLER_DESC> g_ueStatics;
static bool UeStatics()
{
    for (auto& kv : g_rsBytes)
    {
        ID3D12VersionedRootSignatureDeserializer* ds = NULL;
        if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(kv.second.first, kv.second.second, IID_PPV_ARGS(&ds)))) continue;
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* d = NULL;
        if (SUCCEEDED(ds->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &d)) && d->Desc_1_1.NumStaticSamplers == 6)
        { g_ueStatics.assign(d->Desc_1_1.pStaticSamplers, d->Desc_1_1.pStaticSamplers + 6); ds->Release(); return true; }
        ds->Release();
    }
    return false;
}
struct StageUse { int srv = 0, smp = 0, uav = 0, cb = 0; bool rc = false, u999 = false; bool any() const { return srv || smp || uav || cb; } };
// returns serialized blob; stages: (subobject type, bytecode)
static std::string RuleRs(const std::vector<std::pair<UINT, Blob>>& stages)
{
    static const struct { UINT type; D3D12_SHADER_VISIBILITY vis; } order[] = {
        { 2, D3D12_SHADER_VISIBILITY_PIXEL }, { 1, D3D12_SHADER_VISIBILITY_VERTEX }, { 5, D3D12_SHADER_VISIBILITY_GEOMETRY },
        { 25, D3D12_SHADER_VISIBILITY_MESH }, { 24, D3D12_SHADER_VISIBILITY_AMPLIFICATION }, { 6, D3D12_SHADER_VISIBILITY_ALL } };
    StageUse use[6]; bool has[6] = {};
    for (auto& st : stages)
        for (int o = 0; o < 6; ++o) if (order[o].type == st.first)
        {
            has[o] = true; std::vector<Bind> bs; Psv0(st.second, bs);
            for (auto& b : bs)
            {
                if (b.type == 2 && b.space == 3) { use[o].rc = true; continue; }
                if (b.space == 999 && b.type >= 6 && b.type <= 9) { use[o].u999 = true; continue; }
                if (b.space != 0) continue;
                int top = (int)b.hi + 1;
                if (b.type == 1) use[o].smp = std::max(use[o].smp, top);
                else if (b.type == 2) use[o].cb = std::max(use[o].cb, top);
                else if (b.type >= 3 && b.type <= 5) use[o].srv = std::max(use[o].srv, top);
                else if (b.type >= 6 && b.type <= 9) use[o].uav = std::max(use[o].uav, top);
            }
        }
    std::vector<D3D12_DESCRIPTOR_RANGE1> rg; rg.reserve(32);
    std::vector<D3D12_ROOT_PARAMETER1> ps;
    auto table = [&](D3D12_SHADER_VISIBILITY v, D3D12_DESCRIPTOR_RANGE_TYPE t, UINT n, UINT base, D3D12_DESCRIPTOR_RANGE_FLAGS f) {
        rg.push_back({ t, n, base, 0, f, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND });
        D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p.ShaderVisibility = v;
        p.DescriptorTable = { 1, (const D3D12_DESCRIPTOR_RANGE1*)(UINT_PTR)(rg.size() - 1) }; ps.push_back(p); };
    for (int o = 0; o < 6; ++o)
    {
        if (!has[o]) continue; auto& u = use[o]; auto v = order[o].vis;
        if (u.srv) table(v, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 64, 0, (D3D12_DESCRIPTOR_RANGE_FLAGS)5);
        if (u.cb > 16) table(v, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, u.cb - 16, 16, (D3D12_DESCRIPTOR_RANGE_FLAGS)4);
        if (u.smp) table(v, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 32, 0, (D3D12_DESCRIPTOR_RANGE_FLAGS)1);
        if (u.uav) table(v, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 16, 0, (D3D12_DESCRIPTOR_RANGE_FLAGS)3);
    }
    bool rc = false, u999 = false;
    for (int o = 0; o < 6; ++o)
    {
        if (!has[o]) continue; rc |= use[o].rc; u999 |= use[o].u999;
        for (int r = 0; r < std::min(use[o].cb, 16); ++r)
        { D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p.ShaderVisibility = order[o].vis; p.Descriptor = { (UINT)r, 0, (D3D12_ROOT_DESCRIPTOR_FLAGS)8 }; ps.push_back(p); }
    }
    if (rc) { D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; p.Constants = { 0, 3, 4 }; ps.push_back(p); }
    if (u999) { D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; p.Descriptor = { 0, 999, (D3D12_ROOT_DESCRIPTOR_FLAGS)2 }; ps.push_back(p); }
    for (auto& p : ps) if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) p.DescriptorTable.pDescriptorRanges = &rg[(UINT_PTR)p.DescriptorTable.pDescriptorRanges];
    UINT flags = has[1] ? 1 : 0;
    if (!(has[1] && use[1].any())) flags |= 0x2;
    if (!(has[0] && use[0].any())) flags |= 0x20;
    if (!(has[2] && use[2].any())) flags |= 0x10;
    if (!(has[4] && use[4].any())) flags |= 0x100;
    if (!(has[3] && use[3].any())) flags |= 0x200;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd = {}; vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1 = { (UINT)ps.size(), ps.data(), (UINT)g_ueStatics.size(), g_ueStatics.data(), (D3D12_ROOT_SIGNATURE_FLAGS)flags };
    ID3DBlob* blob = NULL; ID3DBlob* err = NULL;
    if (FAILED(D3D12SerializeVersionedRootSignature(&vd, &blob, &err))) { if (err) err->Release(); return std::string(); }
    std::string out((const char*)blob->GetBufferPointer(), blob->GetBufferSize()); blob->Release();
    return out;
}
static void Stages(WorkCtx& ctx, const std::string& key, std::vector<std::pair<UINT, Blob>>& st, UINT64& rsHash, bool& cs)
{
    cs = false; rsHash = 0;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4]; const char* pay = &key[q + 8]; q += 8 + len;
        if (type == 0) rsHash = *(const UINT64*)pay;
        SubInfo si; if (!Info(type, si) || si.kind != K_SHADER || !*(const UINT32*)(pay + 16)) continue;
        auto it = ctx.shaders.find(std::string(pay, 16)); if (it != ctx.shaders.end()) st.push_back({ type, it->second });
        if (type == 6) cs = true;
    }
}
// W group: warm with the rule's root signature (graphics: different render-target format), then the real pipeline. C group: real pipeline only.
static int RunRule(WorkCtx& ctx, int n, const char* out)
{
    if (!UeStatics()) { printf("no UE static samplers\n"); return 1; }
    int eq = 0, ne = 0, ue = 0;
    for (size_t i = 0; i < ctx.keys.size(); ++i)
    {
        std::vector<std::pair<UINT, Blob>> st; UINT64 h; bool cs; Stages(ctx, ctx.keys[i], st, h, cs);
        auto it = g_rsBytes.find(h); if (it == g_rsBytes.end()) continue;
        std::string mine = RuleRs(st);
        bool same = mine.size() == it->second.second && !memcmp(mine.data(), it->second.first, mine.size());
        (same ? eq : ne)++;
    }
    printf("RULE byte-identical root signatures: %d of %d pipelines\n", eq, eq + ne);
    FILE* o = NULL; fopen_s(&o, out, "w");
    fprintf(o, "pipe,kind,group,step,ms,hr\n");
    int made[2][2] = {}; std::unordered_set<std::string> used; int flip = 0;
    for (size_t i = 7; i < ctx.keys.size() && (made[0][0] < n || made[0][1] < n || made[1][0] < n || made[1][1] < n); i += 17)
    {
        std::vector<std::pair<UINT, Blob>> st; UINT64 h; bool cs; Stages(ctx, ctx.keys[i], st, h, cs);
        if (!cs && !Eligible(ctx.keys[i])) continue;
        std::vector<std::string> dg; bool c2; ShaderDigests(ctx.keys[i], dg, c2);
        bool fresh = true; for (auto& d : dg) if (used.count(d)) fresh = false;
        if (!fresh) continue;
        int grp = flip & 1;
        if (made[cs][grp] >= n) { grp ^= 1; if (made[cs][grp] >= n) continue; }
        std::string blob = RuleRs(st); if (blob.empty()) continue;
        ID3D12RootSignature* rs = NULL; if (FAILED(ctx.dev->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&rs)))) continue;
        for (auto& d : dg) used.insert(d);
        const char* kind = cs ? "compute" : "graphics";
        if (grp == 0)
        {
            g_mut = cs ? 0 : 1; g_rsOverride = rs;
            double t0 = QMs(); HRESULT hr = BuildOne(ctx, ctx.keys[i]); double t1 = QMs();
            g_rsOverride = NULL; g_mut = 0;
            fprintf(o, "%zu,%s,W,warm,%.3f,0x%08lX\n", i, kind, t1 - t0, (unsigned long)hr);
        }
        double t0 = QMs(); HRESULT hr = BuildOne(ctx, ctx.keys[i]); double t1 = QMs();
        fprintf(o, "%zu,%s,%s,real,%.3f,0x%08lX\n", i, kind, grp ? "C" : "W", t1 - t0, (unsigned long)hr);
        ++made[cs][grp]; ++flip;
    }
    fclose(o);
    return 0;
}

// ---- state made from the shaders alone (no recording)
struct SigEl { std::string name; UINT index, sysval, ctype, reg; BYTE mask; };
static bool Sig(const Blob& b, const char tag[4], std::vector<SigEl>& out)
{
    if (b.n < 32 || memcmp(b.p, "DXBC", 4)) return false;
    UINT32 cnt = *(const UINT32*)(b.p + 28);
    for (UINT32 i = 0; i < cnt; ++i)
    {
        UINT32 off = *(const UINT32*)(b.p + 32 + 4 * i);
        if (off + 8 > b.n || memcmp(b.p + off, tag, 4)) continue;
        const BYTE* d = b.p + off + 8; UINT32 sz = *(const UINT32*)(b.p + off + 4);
        UINT32 n = *(const UINT32*)d, eo = *(const UINT32*)(d + 4);
        for (UINT32 e = 0; e < n && eo + 32 * (e + 1) <= sz; ++e)
        {
            const BYTE* x = d + eo + 32 * e;
            UINT32 no = *(const UINT32*)(x + 4);
            SigEl el; el.name = no < sz ? std::string((const char*)d + no) : std::string();
            el.index = *(const UINT32*)(x + 8); el.sysval = *(const UINT32*)(x + 12); el.ctype = *(const UINT32*)(x + 16);
            el.reg = *(const UINT32*)(x + 20); el.mask = x[24];
            out.push_back(el);
        }
        return true;
    }
    return false;
}
static DXGI_FORMAT VecFmt(UINT ctype, BYTE mask)
{
    int n = 0; for (int k = 0; k < 4; ++k) if (mask & (1 << k)) n = k + 1;
    static const DXGI_FORMAT f[3][4] = {
        { DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32A32_UINT },
        { DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32B32_SINT, DXGI_FORMAT_R32G32B32A32_SINT },
        { DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT } };
    int t = ctype == 1 ? 0 : ctype == 2 ? 1 : 2;
    return f[t][std::max(n, 1) - 1];
}
static HRESULT BuildOffline(ID3D12Device2* dev, ID3D12RootSignature* rs, const std::vector<std::pair<UINT, Blob>>& st, bool cs, int variant)
{
    ID3D12PipelineState* pso = NULL; HRESULT hr;
    if (cs)
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {}; d.pRootSignature = rs;
        for (auto& x : st) if (x.first == 6) d.CS = { x.second.p, x.second.n };
        hr = dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
        if (pso) pso->Release();
        return hr;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {}; d.pRootSignature = rs;
    const Blob* vs = NULL; const Blob* ps = NULL;
    for (auto& x : st) { if (x.first == 1) { d.VS = { x.second.p, x.second.n }; vs = &x.second; } else if (x.first == 2) { d.PS = { x.second.p, x.second.n }; ps = &x.second; } else return E_NOTIMPL; }
    std::vector<SigEl> in, outs; std::vector<D3D12_INPUT_ELEMENT_DESC> il;
    if (vs) Sig(*vs, "ISG1", in);
    for (auto& e : in)
    {
        if (e.sysval) continue;
        il.push_back({ e.name.c_str(), e.index, VecFmt(e.ctype, e.mask), variant ? e.reg : 0u, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
    }
    d.InputLayout = { il.data(), (UINT)il.size() };
    if (ps) Sig(*ps, "OSG1", outs);
    UINT nrt = 0;
    for (auto& e : outs) if (e.sysval == 64 /* SV_Target */ && e.reg < 8)
    {
        nrt = std::max(nrt, e.reg + 1);
        d.RTVFormats[e.reg] = e.ctype == 1 ? DXGI_FORMAT_R32G32B32A32_UINT : e.ctype == 2 ? DXGI_FORMAT_R32G32B32A32_SINT
            : (variant ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT);
    }
    for (UINT k = 0; k < nrt; ++k) if (!d.RTVFormats[k]) d.RTVFormats[k] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.NumRenderTargets = nrt;
    d.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    d.DepthStencilState.DepthEnable = TRUE; d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL; d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_BACK; d.RasterizerState.DepthClipEnable = TRUE;
    for (int k = 0; k < 8; ++k) d.BlendState.RenderTarget[k].RenderTargetWriteMask = 0xF;
    d.SampleMask = 0xFFFFFFFF; d.SampleDesc.Count = 1; d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    hr = dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    if (pso) pso->Release();
    return hr;
}
static int RunOffline(WorkCtx& ctx, int n, const char* out)
{
    if (!UeStatics()) { printf("no UE static samplers\n"); return 1; }
    FILE* o = NULL; fopen_s(&o, out, "w");
    fprintf(o, "pipe,kind,group,step,ms,hr\n");
    int made[2][2] = {}; std::unordered_set<std::string> used; int flip = 0;
    { // driver start-up outside the measurement
        for (size_t i = 0; i < ctx.keys.size(); ++i) { std::vector<std::pair<UINT, Blob>> st; UINT64 h; bool cs; Stages(ctx, ctx.keys[i], st, h, cs);
            if (cs) { std::vector<std::string> dg; bool c2; ShaderDigests(ctx.keys[i], dg, c2); for (auto& d : dg) used.insert(d); BuildOne(ctx, ctx.keys[i]); break; } }
    }
    for (size_t i = 11; i < ctx.keys.size() && (made[0][0] < n || made[0][1] < n || made[1][0] < n || made[1][1] < n); i += 19)
    {
        std::vector<std::pair<UINT, Blob>> st; UINT64 h; bool cs; Stages(ctx, ctx.keys[i], st, h, cs);
        if (!cs && !Eligible(ctx.keys[i])) continue;
        bool vsps = true; for (auto& x : st) if (x.first != 1 && x.first != 2 && x.first != 6) vsps = false;
        if (!vsps) continue;
        std::vector<std::string> dg; bool c2; ShaderDigests(ctx.keys[i], dg, c2);
        bool fresh = true; for (auto& d : dg) if (used.count(d)) fresh = false;
        if (!fresh) continue;
        int grp = flip & 1;
        if (made[cs][grp] >= n) { grp ^= 1; if (made[cs][grp] >= n) continue; }
        std::string blob = RuleRs(st); if (blob.empty()) continue;
        ID3D12RootSignature* rs = NULL; if (FAILED(ctx.dev->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&rs)))) continue;
        for (auto& d : dg) used.insert(d);
        const char* kind = cs ? "compute" : "graphics";
        if (grp == 0)
        {
            double t0 = QMs(); HRESULT hr = BuildOffline(ctx.dev, rs, st, cs, 0); double t1 = QMs();
            fprintf(o, "%zu,%s,W,warm,%.3f,0x%08lX\n", i, kind, t1 - t0, (unsigned long)hr);
        }
        double t0 = QMs(); HRESULT hr = BuildOne(ctx, ctx.keys[i]); double t1 = QMs();
        fprintf(o, "%zu,%s,%s,real,%.3f,0x%08lX\n", i, kind, grp ? "C" : "W", t1 - t0, (unsigned long)hr);
        ++made[cs][grp]; ++flip;
    }
    fclose(o);
    return 0;
}

static int RunRepeat(WorkCtx& ctx, const char* list)
{
    for (const char* p = list; *p; )
    {
        size_t i = strtoul(p, (char**)&p, 10); if (*p == ',') ++p;
        if (i >= ctx.keys.size()) continue;
        std::vector<std::pair<UINT, Blob>> st; UINT64 h; bool cs; Stages(ctx, ctx.keys[i], st, h, cs);
        printf("pipe %zu %s shaders", i, cs ? "compute" : "graphics");
        if (g_ueStatics.empty()) UeStatics();
        {
            std::string mine = RuleRs(st);
            auto dump = [](const char* tag, const void* p, size_t n) {
                ID3D12VersionedRootSignatureDeserializer* ds = NULL; const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* d = NULL;
                if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(p, n, IID_PPV_ARGS(&ds))) || FAILED(ds->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &d))) { printf(" %s ?", tag); return; }
                printf("\n  %s flags 0x%X statics %u:", tag, d->Desc_1_1.Flags, d->Desc_1_1.NumStaticSamplers);
                for (UINT k = 0; k < d->Desc_1_1.NumParameters; ++k) { auto& q = d->Desc_1_1.pParameters[k];
                    printf(" [t%d v%d", q.ParameterType, q.ShaderVisibility);
                    if (q.ParameterType == 0) for (UINT r = 0; r < q.DescriptorTable.NumDescriptorRanges; ++r) { auto& g = q.DescriptorTable.pDescriptorRanges[r]; printf(" r%d n%u b%u s%u f%u o%u", g.RangeType, g.NumDescriptors, g.BaseShaderRegister, g.RegisterSpace, g.Flags, g.OffsetInDescriptorsFromTableStart); }
                    else if (q.ParameterType == 1) printf(" c%u s%u n%u", q.Constants.ShaderRegister, q.Constants.RegisterSpace, q.Constants.Num32BitValues);
                    else printf(" r%u s%u f%u", q.Descriptor.ShaderRegister, q.Descriptor.RegisterSpace, q.Descriptor.Flags);
                    printf("]"); }
                ds->Release(); };
            auto it = g_rsBytes.find(h);
            if (it != g_rsBytes.end()) dump("real", it->second.first, it->second.second);
            dump("rule", mine.data(), mine.size());
            printf("\n ");
        }
        for (auto& x : st) printf(" %u:%uB", x.first, x.second.n);
        for (int k = 0; k < 4; ++k) { double t0 = QMs(); HRESULT hr = BuildOne(ctx, ctx.keys[i]); printf(" | %.1f ms 0x%lX", QMs() - t0, (unsigned long)hr); }
        printf("\n");
    }
    return 0;
}
int main(int argc, char** argv)
{
    int crossN = 0, rsN = 0, ruleN = 0, offN = 0;
    const char* repeat = NULL;
    for (int i = 1; i + 1 < argc; ++i) if (!strcmp(argv[i], "--repeat")) repeat = argv[i + 1];
    for (int i = 1; i + 1 < argc; ++i) if (!strcmp(argv[i], "--offline")) offN = atoi(argv[i + 1]);
    for (int i = 1; i + 1 < argc; ++i) if (!strcmp(argv[i], "--rule")) ruleN = atoi(argv[i + 1]);
    for (int i = 1; i + 1 < argc; ++i) if (!strcmp(argv[i], "--rs")) rsN = atoi(argv[i + 1]);
    for (int i = 1; i + 1 < argc; ++i) if (!strcmp(argv[i], "--cross")) crossN = atoi(argv[i + 1]);
    int expN = 0; const char* expOut = NULL;
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (!strcmp(argv[i], "--exp")) expN = atoi(argv[i + 1]);
        if (!strcmp(argv[i], "--seed")) g_seed = atoi(argv[i + 1]);
        if (!strcmp(argv[i], "--out")) expOut = argv[i + 1];
    }
    std::string pipelinesPath, stageExe;
    int threads = 0, limit = 0;
    bool gpuInfoOnly = false, infoOnly = false;

    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--pipelines") == 0 && i + 1 < argc) pipelinesPath = argv[++i];
        else if (strcmp(argv[i], "--stage-exe") == 0 && i + 1 < argc) stageExe = argv[++i];
        else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc) threads = atoi(argv[++i]);
        else if (strcmp(argv[i], "--limit") == 0 && i + 1 < argc) limit = atoi(argv[++i]);
        else if (strcmp(argv[i], "--gpu-info") == 0) gpuInfoOnly = true;
        else if (strcmp(argv[i], "--info") == 0) infoOnly = true;
    }

    if (threads <= 0)
    {
        SYSTEM_INFO si = {}; GetSystemInfo(&si);
        threads = (int)si.dwNumberOfProcessors - 2;
        if (threads < 4) threads = 4;
        if (threads > 24) threads = 24;
    }

    if (!stageExe.empty())
    {
        if (pipelinesPath.empty()) { fprintf(stderr, "ERROR --pipelines required\n"); return 1; }
        return StageAndRun(stageExe, pipelinesPath, threads, limit);
    }

    IDXGIAdapter1* adapter = NULL;
    std::string gpuName, drvVer;
    UINT64 vramMB = 0;
    if (!PickHardwareAdapter(&adapter, gpuName, drvVer, vramMB))
    {
        fprintf(stderr, "ERROR no hardware DXGI adapter found\n");
        return 10;
    }
    printf("GPU %s | %s | %llu MB\n", gpuName.c_str(), drvVer.c_str(), (unsigned long long)vramMB);
    fflush(stdout);

    if (gpuInfoOnly) { adapter->Release(); return 0; }
    if (pipelinesPath.empty()) { fprintf(stderr, "ERROR --pipelines required\n"); adapter->Release(); return 1; }

    FILE* f = NULL;
    if (fopen_s(&f, pipelinesPath.c_str(), "rb") || !f)
    {
        fprintf(stderr, "ERROR cannot open %s\n", pipelinesPath.c_str());
        adapter->Release();
        return 11;
    }
    _fseeki64(f, 0, SEEK_END);
    long long fsize = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    if (fsize < 16 || fsize > (4ll << 30))
    {
        fclose(f); adapter->Release();
        fprintf(stderr, "ERROR invalid file size %lld\n", fsize);
        return 12;
    }
    std::vector<BYTE> fileBuf((size_t)fsize);
    size_t got = fread(fileBuf.data(), 1, (size_t)fsize, f);
    fclose(f);
    if (got != (size_t)fsize || memcmp(fileBuf.data(), FILE_MAGIC, 8) != 0)
    {
        adapter->Release();
        fprintf(stderr, "ERROR not a GPPSO001 pipeline file\n");
        return 13;
    }

    WorkCtx ctx;
    std::unordered_map<UINT64, Blob> rsBytes;
    std::unordered_set<std::string> knownPso;
    const BYTE* b = fileBuf.data();
    size_t q = 16;
    while (q + 5 <= (size_t)fsize)
    {
        char kind = (char)b[q];
        UINT32 len = *(const UINT32*)(b + q + 1);
        if (q + 5 + len > (size_t)fsize) break;
        const BYTE* pay = b + q + 5;
        if (kind == 'S' && len >= 16)
        {
            std::string dg((const char*)pay, 16);
            ctx.shaders.emplace(std::move(dg), Blob{ pay + 16, len - 16 });
        }
        else if (kind == 'R' && len >= 8)
        {
            UINT64 h = *(const UINT64*)pay;
            rsBytes.emplace(h, Blob{ pay + 8, len - 8 });
            g_rsBytes[h] = { pay + 8, (size_t)(len - 8) };
        }
        else if (kind == 'P' && len >= 4)
        {
            std::string key((const char*)pay + 4, len - 4);
            if (knownPso.insert(key).second) ctx.keys.push_back(std::move(key));
        }
        else break;
        q += 5 + len;
    }

    printf("LOADED %zu %zu %zu %.1f\n", ctx.keys.size(), ctx.shaders.size(), rsBytes.size(), (double)fsize / (1024.0 * 1024.0));
    fflush(stdout);
    if (infoOnly || ctx.keys.empty())
    {
        printf("DONE 0 0 %zu 0\n", ctx.keys.size());
        fflush(stdout);
        adapter->Release();
        return 0;
    }

    if (limit > 0 && (size_t)limit < ctx.keys.size()) ctx.keys.resize((size_t)limit);

    ID3D12Device2* dev = NULL;
    HRESULT hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev));
    adapter->Release();
    if (FAILED(hr) || !dev)
    {
        fprintf(stderr, "ERROR D3D12CreateDevice failed (0x%08lX)\n", (unsigned long)hr);
        return 14;
    }
    ctx.dev = dev;

    for (auto& kv : rsBytes)
    {
        ID3D12RootSignature* rs = NULL;
        if (SUCCEEDED(dev->CreateRootSignature(0, kv.second.p, kv.second.n, IID_PPV_ARGS(&rs))) && rs)
            ctx.rsMade.emplace(kv.first, rs);
    }

    LARGE_INTEGER freq, t0, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    if (repeat) return RunRepeat(ctx, repeat);
    if (offN && expOut) return RunOffline(ctx, offN, expOut);
    if (ruleN && expOut) return RunRule(ctx, ruleN, expOut);
    if (rsN && expOut) return RunRs(ctx, rsN, expOut);
    if (crossN && expOut) return RunCross(ctx, crossN, expOut);
    if (expN && expOut) return RunExp(ctx, expN, expOut);
    std::vector<HANDLE> ths;
    ths.reserve(threads);
    for (int i = 0; i < threads; ++i)
    {
        HANDLE h = CreateThread(NULL, 0, WorkerProc, &ctx, 0, NULL);
        if (h) ths.push_back(h);
    }

    for (;;)
    {
        DWORD w = WaitForMultipleObjects((DWORD)ths.size(), ths.data(), TRUE, 250);
        QueryPerformanceCounter(&now);
        long long ms = (long long)((now.QuadPart - t0.QuadPart) * 1000 / freq.QuadPart);
        printf("PROGRESS %zu %zu %zu %zu %lld\n",
               ctx.done.load(), ctx.keys.size(), ctx.built.load(), ctx.failed.load(), ms);
        fflush(stdout);
        if (w != WAIT_TIMEOUT) break;
    }

    for (HANDLE h : ths) CloseHandle(h);
    for (auto& kv : ctx.rsMade) if (kv.second) kv.second->Release();
    dev->Release();

    QueryPerformanceCounter(&now);
    long long ms = (long long)((now.QuadPart - t0.QuadPart) * 1000 / freq.QuadPart);
    printf("DONE %zu %zu %zu %lld\n", ctx.built.load(), ctx.failed.load(), ctx.keys.size(), ms);
    fflush(stdout);
    return ctx.stop.load() ? 15 : 0;
}
