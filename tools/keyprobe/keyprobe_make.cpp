// keyprobe_make.cpp - the test shaders for [Diagnostics] CacheKeyLog (keyprobe.cpp)
//
//   <copy named like the game's exe> make  <glidepath_keyprobe.bin> [count]   writes new shaders and builds each once
//   <copy named like the game's exe> check <glidepath_keyprobe.bin> [from n]  builds them again and times them (found?)
//   ... check with GP_SLOT=slot:space sets NVAPI's shader extension slot first (changes the driver's key)
//
// The driver files its cache by the program's file name: copy this exe under the game's exe name first.
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
static LARGE_INTEGER F;
static double Build(ID3D12Device* d, ID3D12RootSignature* rs, const void* p, size_t n, HRESULT& hr)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC c = {}; c.pRootSignature = rs; c.CS = { p, n }; ID3D12PipelineState* o = NULL;
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a); hr = d->CreateComputePipelineState(&c, IID_PPV_ARGS(&o)); QueryPerformanceCounter(&b);
    if (o) o->Release(); return (b.QuadPart - a.QuadPart) * 1000.0 / F.QuadPart;
}
// long enough that a compile takes tens of ms and a cache hit a few at most
static std::string Source(unsigned long long seed)
{
    std::string s = "RWByteAddressBuffer b : register(u0);\n[numthreads(8,8,1)] void main(uint3 t : SV_DispatchThreadID) {\n float4 v = float4(t, 1); uint4 q = t.xyzx;\n";
    char l[400];
    for (int i = 0; i < 18; ++i)
    {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull; unsigned r = (unsigned)(seed >> 33);
        snprintf(l, sizeof(l), " v = sin(v.yzwx * %u.%03u + %u) + sqrt(abs(v.wxyz)) * %u.5; q = (q.yzwx * %uu) ^ (q >> %u); if (q.x > %uu) { v += exp2(frac(v * 0.%03u)); q.y += b.Load((q.z & 1023) * 4); }\n",
                 r % 7 + 1, r % 997, r % 61, r % 5, r | 1, r % 13 + 1, r, r % 899 + 100);
        s += l;
    }
    return s + " b.Store4((t.x & 1023) * 16, asuint(v) + q);\n}\n";
}
int main(int c, char** v)
{
    if (c < 3) { printf("make|check <file> [n]\n"); return 1; }
    QueryPerformanceFrequency(&F);
    ID3D12Device* d = NULL; if (FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d)))) { printf("no device\n"); return 2; }
    std::vector<std::vector<BYTE>> bl;
    if (!strcmp(v[1], "make"))
    {
        int n = c > 3 ? atoi(v[3]) : 72;
        D3D12_ROOT_PARAMETER rp = {}; rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; D3D12_ROOT_SIGNATURE_DESC rd = { 1, &rp, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ID3DBlob* b = NULL; if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &b, NULL))) return 3;
        bl.emplace_back((BYTE*)b->GetBufferPointer(), (BYTE*)b->GetBufferPointer() + b->GetBufferSize());
        LARGE_INTEGER q; QueryPerformanceCounter(&q);
        for (int i = 0; i < n; ++i)
        {
            std::string s = Source(q.QuadPart + i * 7919ull); ID3DBlob* e = NULL; b = NULL;
            if (i % 4 >= 2)   // two of every four as DXIL, the format Unreal 5's shaders are in (the Windows SDK's dxc.exe, GP_DXC)
            {
                FILE* t = fopen("kp_tmp.hlsl", "wb"); fwrite(s.data(), 1, s.size(), t); fclose(t); remove("kp_tmp.cso");
                const char* x = getenv("GP_DXC"); std::string cmd = std::string("\"\"") + (x ? x : "dxc.exe") + "\" -nologo -T cs_6_6 -E main -Fo kp_tmp.cso kp_tmp.hlsl\"";
                if (system(cmd.c_str()) || !(t = fopen("kp_tmp.cso", "rb"))) { printf("dxc failed\n"); return 4; }
                std::vector<BYTE> y(1 << 20); y.resize(fread(y.data(), 1, y.size(), t)); fclose(t); bl.push_back(y); continue;
            }
            if (FAILED(D3DCompile(s.data(), s.size(), NULL, NULL, NULL, "main", "cs_5_0", 0, 0, &b, &e))) { printf("%s\n", e ? (char*)e->GetBufferPointer() : "compile failed"); return 4; }
            bl.emplace_back((BYTE*)b->GetBufferPointer(), (BYTE*)b->GetBufferPointer() + b->GetBufferSize()); b->Release();
        }
        FILE* f = fopen(v[2], "wb"); if (!f) return 5; fwrite("GPKEYPB2", 1, 8, f);
        remove("kp_tmp.hlsl"); remove("kp_tmp.cso");
        for (auto& x : bl) { UINT m = (UINT)x.size(); fwrite(&m, 4, 1, f); std::vector<BYTE> y = x; for (BYTE& b : y) b ^= 0xA7; fwrite(y.data(), 1, m, f); }   // scrambled: keyprobe.cpp says why
        fclose(f);
    }
    else
    {
        FILE* f = fopen(v[2], "rb"); char h[8]; UINT m; if (!f || fread(h, 1, 8, f) != 8) return 6;
        while (fread(&m, 4, 1, f) == 1) { std::vector<BYTE> x(m); if (fread(x.data(), 1, m, f) != m) break; for (BYTE& b : x) b ^= 0xA7; bl.push_back(x); } fclose(f);
    }
    ID3D12RootSignature* rs = NULL; if (bl.empty() || FAILED(d->CreateRootSignature(0, bl[0].data(), bl[0].size(), IID_PPV_ARGS(&rs)))) return 7;
    if (const char* sl = getenv("GP_SLOT"))
    {
        HMODULE nv = LoadLibraryA("nvapi64.dll"); typedef void* (*QI)(unsigned); QI qi = nv ? (QI)GetProcAddress(nv, "nvapi_QueryInterface") : NULL;
        if (qi) { ((int (*)())qi(0x0150E828))(); int rc = ((int (*)(void*, unsigned, unsigned))qi(0x43D867C0))(d, strtoul(sl, NULL, 0), strtoul(strchr(sl, ':') + 1, NULL, 0)); printf("slot %s = %d\n", sl, rc); }
    }
    size_t from = 1, to = bl.size(); if (!strcmp(v[1], "check") && c > 4) { from = 1 + atoi(v[3]); to = min(to, from + atoi(v[4])); }
    double mn = 1e9, mx = 0, sum = 0; int quick = 0, bad = 0, k = 0;
    for (size_t i = from; i < to; ++i) { HRESULT hr; double t = Build(d, rs, bl[i].data(), bl[i].size(), hr); if (FAILED(hr)) { ++bad; continue; } ++k; if (t < 30) ++quick; sum += t; mn = min(mn, t); mx = max(mx, t); }
    printf("%s: %d shaders, %d failed | %.1f to %.1f ms, avg %.1f | under 30 ms: %d\n", v[1], k, bad, mn, mx, k ? sum / k : 0, quick);
    return 0;
}
