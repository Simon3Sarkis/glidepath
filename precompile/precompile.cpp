// ============================================================================
//  glidepath-precompile.exe - Standalone offline D3D12 shader pre-compiler
// ----------------------------------------------------------------------------
//  Reads a game's glidepath_pipelines.bin (GPPSO001) and compiles every
//  recorded pipeline into the GPU driver's persistent disk cache (NVIDIA
//  DXCache / AMD DxCache) BEFORE the game launches.
//
//  Because NVIDIA indexes DXCache per executable filename, pass
//    --stage-exe <GameExeName.exe>
//  and this tool copies itself to %LOCALAPPDATA%\GlidepathManager\warm\<GameExeName.exe>,
//  runs the compilation under that exact filename, and cleans up on exit.
//
//  Usage:
//    glidepath-precompile.exe --pipelines <path> [--threads N] [--stage-exe Name.exe]
//    glidepath-precompile.exe --library <game exe> [--done <file>] [--threads N] [--stage-exe Name.exe]
//        (0.7.7, shaderlib.cpp: the game's own Unreal shader library, no recording needed)
//    glidepath-precompile.exe --rule-check <glidepath_pipelines.bin>
//    glidepath-precompile.exe --gpu-info
//    glidepath-precompile.exe --cache-probe --stage-exe Name.exe   (prints "NVCACHE <id> <files>": that program's NVIDIA cache pair)
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <shellapi.h>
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
#include "nvext.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "shell32.lib")

#ifdef GP_DEV   // GLIDEPATH 0.8.1: reading a game's own shader files (--library, --rule-check) is research so far: only in "build_precompile.bat dev"
namespace shaderlib {
int RunLibrary(const std::wstring& exe, ID3D12Device2* dev, int threads, int limit, const std::wstring& donePath, const std::string& driver);
int RuleCheck(const std::wstring& path);
}
#endif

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

static HRESULT BuildOne(WorkCtx& ctx, const std::string& key)
{
    size_t total = 0;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q];
        UINT32 len = *(const UINT32*)&key[q + 4];
        SubInfo si;
        if (!Info(type, si)) return E_INVALIDARG;
        if (len > key.size() - q - 8) return E_INVALIDARG;
        size_t need = si.kind == K_ROOTSIG ? 8 : si.kind == K_SHADER ? 20 : si.kind == K_INPUT || si.kind == K_SO ? 4 : si.kind == K_VIEWINST ? 12 : 0;
        if (len < need) return E_INVALIDARG;
        if (si.kind == K_INPUT)
        {
            const char* r = &key[q + 8]; const char* e = r + len;
            UINT32 n = *(const UINT32*)r; r += 4;
            if (n > 64) return E_INVALIDARG;
            for (UINT32 i = 0; i < n; ++i)
            {
                if (e - r < 4) return E_INVALIDARG;
                UINT32 ln = *(const UINT32*)r; r += 4;
                if ((size_t)(e - r) < (size_t)ln + 24) return E_INVALIDARG;
                r += ln + 24;
            }
        }
        if (si.kind == K_VIEWINST && (*(const UINT32*)&key[q + 16] > 4 || len < 12 + *(const UINT32*)&key[q + 16] * sizeof(D3D12_VIEW_INSTANCE_LOCATION))) return E_INVALIDARG;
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
    NvExt nv;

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
                NvExtAdd(nv, sb.pShaderBytecode, sb.BytecodeLength);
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

    D3D12_PIPELINE_STATE_STREAM_DESC sd = { total, w };
    ID3D12PipelineState* pso = NULL;
    NvExtScope ext(ctx.dev, nv);
    if (!ext.ok) return E_INVALIDARG;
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

// ---------------------------------------------------------------------------
// --cache-probe: which NVIDIA DXCache files belong to a program name?
// The driver names each program's cache pair "<kind 8 hex><program id 8 hex>.nvph" and the id is not the exe name
// in readable form, so: run under the game's exe name (--stage-exe), compile one never-seen shader, and see which
// pair changed. Prints "NVCACHE <id> <file> <file>" per match.
// ---------------------------------------------------------------------------
typedef HRESULT (WINAPI* PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
static int ProbeCompile()
{
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    PFN_D3DCompile comp = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!comp) { fprintf(stderr, "ERROR d3dcompiler_47.dll not found\n"); return 30; }
    IDXGIAdapter1* ad = NULL; std::string n, v; UINT64 mb = 0;
    if (!PickHardwareAdapter(&ad, n, v, mb)) return 10;
    ID3D12Device* dev = NULL;
    HRESULT hr = D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
    ad->Release();
    if (FAILED(hr) || !dev) return 14;
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    char src[256];   // a constant nobody compiled before: the driver must store a new entry
    snprintf(src, sizeof(src), "RWByteAddressBuffer b : register(u0); [numthreads(1,1,1)] void main() { b.Store(0, %lluu); b.Store(4, %luu); }",
             (unsigned long long)(q.QuadPart & 0xFFFFFFF), GetCurrentProcessId());
    ID3DBlob* cs = NULL; ID3DBlob* err = NULL;
    hr = comp(src, strlen(src), "probe", NULL, NULL, "main", "cs_5_0", 0, 0, &cs, &err);
    if (err) err->Release();
    if (FAILED(hr) || !cs) { dev->Release(); return 31; }
    D3D12_ROOT_PARAMETER rp = {}; rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd = { 1, &rp, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ID3DBlob* rsb = NULL; ID3D12RootSignature* rs = NULL; ID3D12PipelineState* pso = NULL;
    if (SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, NULL)) && rsb &&
        SUCCEEDED(dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&rs))))
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {}; pd.pRootSignature = rs; pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
    }
    else hr = E_FAIL;
    if (pso) pso->Release(); if (rs) rs->Release(); if (rsb) rsb->Release(); cs->Release(); dev->Release();
    return SUCCEEDED(hr) ? 0 : 32;
}
struct CacheFile { UINT64 size, time; };
static std::unordered_map<std::wstring, CacheFile> CacheSnapshot(const std::wstring& dir)
{
    std::unordered_map<std::wstring, CacheFile> m;
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((dir + L"\\*.nvph").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return m;
    do m[fd.cFileName] = { ((UINT64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow, ((UINT64)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime };
    while (FindNextFileW(h, &fd));
    FindClose(h);
    return m;
}
static int StageAndRun(const std::string& exeName, const std::wstring& passArgs);
static int CacheProbe(const std::string& exeName, const std::wstring& passArgs)
{
    wchar_t la[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH)) return 33;
    std::wstring dir = std::wstring(la) + L"\\NVIDIA\\DXCache";
    std::unordered_set<std::wstring> ids; bool first = true;
    for (int round = 0; round < 3; ++round)   // another program may write its own pair at the same moment: keep what changes every time
    {
        auto before = CacheSnapshot(dir);
        int rc = StageAndRun(exeName, passArgs);
        if (rc) { fprintf(stderr, "ERROR probe run failed (%d)\n", rc); return rc; }
        auto after = CacheSnapshot(dir);
        std::unordered_set<std::wstring> now;
        for (auto& kv : after)
        {
            auto it = before.find(kv.first);
            if (it != before.end() && it->second.size == kv.second.size && it->second.time == kv.second.time) continue;
            if (kv.first.size() == 21) now.insert(kv.first.substr(8, 8));   // "<8 hex kind><8 hex id>.nvph"
        }
        if (first) { ids = now; first = false; }
        else { std::unordered_set<std::wstring> keep; for (auto& i : ids) if (now.count(i)) keep.insert(i); ids.swap(keep); }
        if (ids.size() <= 1) break;
    }
    if (ids.empty()) { printf("NVCACHE none\n"); return 0; }
    auto files = CacheSnapshot(dir);
    for (auto& id : ids)
    {
        std::string line = "NVCACHE " + std::string(id.begin(), id.end());
        for (auto& kv : files) if (kv.first.size() == 21 && kv.first.compare(8, 8, id) == 0) line += " " + std::string(kv.first.begin(), kv.first.end());
        printf("%s\n", line.c_str());
    }
    return 0;
}

static int StageAndRun(const std::string& exeName, const std::wstring& passArgs)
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
    // The driver files its cache under the program's name, so this runs as a copy named like the game - in the app's own
    // folder (until 0.8.0 in %TEMP%, where a program copying itself looks like malware).
    char base[MAX_PATH] = {};
    std::string stageDir;
    DWORD la = GetEnvironmentVariableA("LOCALAPPDATA", base, MAX_PATH);
    if (la && la < MAX_PATH - 64)
    {
        stageDir = std::string(base) + "\\GlidepathManager";
        CreateDirectoryA(stageDir.c_str(), NULL);
        stageDir += "\\warm";
    }
    else { GetTempPathA(MAX_PATH, base); stageDir = std::string(base) + "GlidepathWarm"; }
    CreateDirectoryA(stageDir.c_str(), NULL);
    std::string stagedExe = stageDir + "\\" + exeName;

    if (!CopyFileA(selfPath, stagedExe.c_str(), FALSE))
    {
        fprintf(stderr, "ERROR failed to stage %s (err %lu)\n", stagedExe.c_str(), GetLastError());
        return 3;
    }

    wchar_t stagedW[MAX_PATH] = {}, dirW[MAX_PATH] = {};
    MultiByteToWideChar(CP_ACP, 0, stagedExe.c_str(), -1, stagedW, MAX_PATH);
    MultiByteToWideChar(CP_ACP, 0, stageDir.c_str(), -1, dirW, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(stagedW) + L"\"" + passArgs;

    STARTUPINFOW si = {}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end()); cmdBuf.push_back(L'\0');

    BOOL ok = CreateProcessW(stagedW, cmdBuf.data(), NULL, NULL, TRUE, 0, NULL, dirW, &si, &pi);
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

int main(int argc, char** argv)
{
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);   // the driver's own compile threads too: the player may be using the PC meanwhile
    std::string pipelinesPath, stageExe;
    int threads = 0, limit = 0;
    bool gpuInfoOnly = false, infoOnly = false;
    // paths in wide form (game folders can have any characters); everything but --stage-exe is passed on when staging
    std::wstring libraryExe, donePath, ruleCheck, passArgs;
    {
        int wc = 0; LPWSTR* wv = CommandLineToArgvW(GetCommandLineW(), &wc);
        for (int i = 1; wv && i < wc; ++i)
        {
            if (!wcscmp(wv[i], L"--stage-exe") && i + 1 < wc) { ++i; continue; }
            if (!wcscmp(wv[i], L"--library") && i + 1 < wc) libraryExe = wv[i + 1];
            else if (!wcscmp(wv[i], L"--done") && i + 1 < wc) donePath = wv[i + 1];
            else if (!wcscmp(wv[i], L"--rule-check") && i + 1 < wc) ruleCheck = wv[i + 1];
            passArgs += L" \""; passArgs += wv[i]; passArgs += L"\"";
        }
        if (wv) LocalFree(wv);
    }
#ifdef GP_DEV
    if (!ruleCheck.empty()) return shaderlib::RuleCheck(ruleCheck);
#else
    if (!ruleCheck.empty() || !libraryExe.empty()) { fprintf(stderr, "ERROR --library and --rule-check need the development build (build_precompile.bat dev)\n"); return 2; }
#endif
    bool cacheProbe = false;
    for (int i = 1; i < argc; ++i) if (!strcmp(argv[i], "--cache-probe")) cacheProbe = true;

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
    if (threads > MAXIMUM_WAIT_OBJECTS) threads = MAXIMUM_WAIT_OBJECTS;   // the progress wait below takes at most 64 thread handles

    if (cacheProbe)
    {
        if (stageExe.empty()) return ProbeCompile();             // the staged copy, under the game's name
        return CacheProbe(stageExe, passArgs);                    // the app's call: --cache-probe --stage-exe <Game.exe>
    }
    if (!stageExe.empty())
    {
        if (pipelinesPath.empty() && libraryExe.empty()) { fprintf(stderr, "ERROR --pipelines or --library required\n"); return 1; }
        passArgs += L" --threads " + std::to_wstring(threads);
        return StageAndRun(stageExe, passArgs);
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
#ifdef GP_DEV
    if (!libraryExe.empty())
    {
        if (getenv("GP_D3D_DEBUG")) { ID3D12Debug* dbg = NULL; if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) { dbg->EnableDebugLayer(); dbg->Release(); printf("NOTE debug layer on\n"); } }
        ID3D12Device2* ldev = NULL;
        HRESULT lhr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&ldev));
        adapter->Release();
        if (FAILED(lhr) || !ldev) { fprintf(stderr, "ERROR D3D12CreateDevice failed (0x%08lX)\n", (unsigned long)lhr); return 14; }
        int rc = shaderlib::RunLibrary(libraryExe, ldev, threads, limit, donePath, gpuName + " " + drvVer);
        ldev->Release();
        return rc;
    }
#endif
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
