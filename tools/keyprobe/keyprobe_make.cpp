// keyprobe_make.cpp - the test shaders for [Diagnostics] CacheKeyLog (keyprobe.cpp), in five groups that differ only
// in the root signature they're built with:
//   0 plain      one root UAV (u0)
//   1 samplers   the same + the static samplers of the game's most used compute root signature
//   2 slot       the same + that root signature's root UAV in space 999 (the NVIDIA extension slot Unreal declares)
//   3 game RS    the game's most used compute root signature itself, as an object Glidepath makes
//   4 game obj   the same root signature, built in the game with the GAME's own object
//
//   <copy named like the game's exe> make <out.bin> <glidepath_pipelines.bin> [shaders per group]
//        picks the root signature from the game's recording, compiles new DXIL shaders (GP_DXC = the SDK's
//        dxc.exe) and builds each once, so the driver's cache holds every one under the outside key
//   <copy named like the game's exe> check <file.bin> <group> [first count]   builds them again and times them
//
// The driver files its cache by the program's file name: copy this exe under the game's exe name first.
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <map>
#include <algorithm>

static const int NG = 5;
static const char* GNAME[NG] = { "plain", "samplers", "slot", "game RS", "game obj" };
static const BYTE SCRAMBLE = 0xA7;   // keyprobe.cpp says why
static LARGE_INTEGER F;

static UINT64 Fnv(const void* p, size_t n)   // the hash pso.cpp gives each root signature (^ its size)
{
    const BYTE* b = (const BYTE*)p; UINT64 h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    return h ^ (UINT64)n;
}
static std::string Source(unsigned long long seed, int lines)   // tens of ms to compile, a few when found
{
    std::string s = "RWByteAddressBuffer b : register(u0);\n[numthreads(8,8,1)] void main(uint3 t : SV_DispatchThreadID) {\n float4 v = float4(t, 1); uint4 q = t.xyzx;\n";
    char l[400];
    for (int i = 0; i < lines; ++i)
    {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull; unsigned r = (unsigned)(seed >> 33);
        snprintf(l, sizeof(l), " v = sin(v.yzwx * %u.%03u + %u) + sqrt(abs(v.wxyz)) * %u.5; q = (q.yzwx * %uu) ^ (q >> %u); if (q.x > %uu) { v += exp2(frac(v * 0.%03u)); q.y += b.Load((q.z & 1023) * 4); }\n",
                 r % 7 + 1, r % 997, r % 61, r % 5, r | 1, r % 13 + 1, r, r % 899 + 100);
        s += l;
    }
    return s + " b.Store4((t.x & 1023) * 16, asuint(v) + q);\n}\n";
}
static bool Dxc(const std::string& src, std::vector<BYTE>& out)
{
    FILE* t = NULL; if (fopen_s(&t, "kp_tmp.hlsl", "wb") || !t) return false; fwrite(src.data(), 1, src.size(), t); fclose(t); remove("kp_tmp.cso");
    char x[MAX_PATH] = "dxc.exe"; GetEnvironmentVariableA("GP_DXC", x, sizeof(x));
    std::string cmd = std::string("\"\"") + x + "\" -nologo -T cs_6_6 -E main -Fo kp_tmp.cso kp_tmp.hlsl\"";
    if (system(cmd.c_str()) || fopen_s(&t, "kp_tmp.cso", "rb") || !t) return false;
    out.resize(1 << 20); out.resize(fread(out.data(), 1, out.size(), t)); fclose(t);
    return !out.empty();
}
static std::vector<BYTE> Serialize(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& d)
{
    ID3DBlob* b = NULL; ID3DBlob* e = NULL;
    if (FAILED(D3D12SerializeVersionedRootSignature(&d, &b, &e))) { printf("serialize: %s\n", e ? (char*)e->GetBufferPointer() : "failed"); exit(5); }
    std::vector<BYTE> v((BYTE*)b->GetBufferPointer(), (BYTE*)b->GetBufferPointer() + b->GetBufferSize()); b->Release(); return v;
}
static bool HasU0(const D3D12_ROOT_SIGNATURE_DESC1& d)   // u0 in space 0, visible to compute
{
    for (UINT i = 0; i < d.NumParameters; ++i)
    {
        const D3D12_ROOT_PARAMETER1& p = d.pParameters[i];
        if (p.ShaderVisibility != D3D12_SHADER_VISIBILITY_ALL) continue;
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV && p.Descriptor.ShaderRegister == 0 && p.Descriptor.RegisterSpace == 0) return true;
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
            for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r)
            {
                const D3D12_DESCRIPTOR_RANGE1& g = p.DescriptorTable.pDescriptorRanges[r];
                if (g.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && g.RegisterSpace == 0 && g.BaseShaderRegister == 0) return true;
            }
    }
    return false;
}
static double Build(ID3D12Device* d, ID3D12RootSignature* rs, const std::vector<BYTE>& code, HRESULT& hr)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC c = {}; c.pRootSignature = rs; c.CS = { code.data(), code.size() }; ID3D12PipelineState* o = NULL;
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a); hr = d->CreateComputePipelineState(&c, IID_PPV_ARGS(&o)); QueryPerformanceCounter(&b);
    if (o) o->Release(); return (b.QuadPart - a.QuadPart) * 1000.0 / F.QuadPart;
}
struct Group { UINT kind; UINT64 hash; std::vector<BYTE> rs; std::vector<std::vector<BYTE>> sh; };

int main(int c, char** v)
{
    if (c < 4) { printf("make <out.bin> <glidepath_pipelines.bin> [n] | check <file.bin> <group> [first count]\n"); return 1; }
    QueryPerformanceFrequency(&F);
    ID3D12Device* dev = NULL; if (FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)))) { printf("no device\n"); return 2; }
    std::vector<Group> gs;
    if (!strcmp(v[1], "make"))
    {
        // the game's most used compute root signature that offers u0
        HANDLE f = CreateFileA(v[3], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) { printf("can't open %s\n", v[3]); return 3; }
        HANDLE mp = CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL); const BYTE* m = (const BYTE*)MapViewOfFile(mp, FILE_MAP_READ, 0, 0, 0);
        LARGE_INTEGER sz; GetFileSizeEx(f, &sz); size_t n = (size_t)sz.QuadPart;
        std::map<UINT64, std::vector<BYTE>> rs; std::map<UINT64, int> uses;
        for (size_t q = 16; q + 5 <= n;)
        {
            char k = m[q]; UINT L; memcpy(&L, m + q + 1, 4); const BYTE* p = m + q + 5; q += 5 + L;
            if (k == 'R') { UINT64 h; memcpy(&h, p, 8); rs[h].assign(p + 8, p + L); }
            else if (k == 'P')
            {
                const BYTE* key = p + 4; UINT kl = L - 4, x = 0; UINT64 r = 0; bool cs = false, other = false;
                while (x + 8 <= kl) { UINT t, l; memcpy(&t, key + x, 4); memcpy(&l, key + x + 4, 4); if (t == 0) memcpy(&r, key + x + 8, 8); else if (t == 6) cs = true; else if (t != 18 && t != 19 && t != 20) other = true; x += 8 + l; }
                if (cs && !other) ++uses[r];
            }
        }
        std::vector<std::pair<int, UINT64>> order; for (auto& u : uses) order.push_back({ -u.second, u.first }); std::sort(order.begin(), order.end());
        UINT64 pick = 0; ID3D12VersionedRootSignatureDeserializer* ds = NULL; const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vd = NULL;
        for (auto& o : order)
        {
            auto it = rs.find(o.second); if (it == rs.end()) continue;
            if (ds) { ds->Release(); ds = NULL; }
            if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(it->second.data(), it->second.size(), IID_PPV_ARGS(&ds)))) continue;
            if (FAILED(ds->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &vd)) || !HasU0(vd->Desc_1_1)) continue;
            pick = o.second; printf("game RS %016llX: used by %d compute pipelines, %u parameters, %u static samplers, flags 0x%X\n",
                                    (unsigned long long)pick, -o.first, vd->Desc_1_1.NumParameters, vd->Desc_1_1.NumStaticSamplers, vd->Desc_1_1.Flags);
            break;
        }
        if (!pick) { printf("no game compute root signature with u0\n"); return 4; }
        const D3D12_ROOT_SIGNATURE_DESC1& ue = vd->Desc_1_1;
        D3D12_ROOT_PARAMETER1 u0 = {}; u0.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; u0.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_PARAMETER1 slot = u0; slot.Descriptor.RegisterSpace = 999;
        for (UINT i = 0; i < ue.NumParameters; ++i)
            if (ue.pParameters[i].ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV && ue.pParameters[i].Descriptor.RegisterSpace == 999)
            {
                slot = ue.pParameters[i];
                printf("game RS has the slot UAV u%u space999 (flags 0x%X)\n", slot.Descriptor.ShaderRegister, slot.Descriptor.Flags);
            }
        D3D12_ROOT_PARAMETER1 two[2] = { u0, slot };
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {}; d.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        gs.resize(NG);
        d.Desc_1_1 = { 1, &u0, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_NONE };                                 gs[0].rs = Serialize(d);
        d.Desc_1_1 = { 1, &u0, ue.NumStaticSamplers, ue.pStaticSamplers, D3D12_ROOT_SIGNATURE_FLAG_NONE }; gs[1].rs = Serialize(d);
        d.Desc_1_1 = { 2, two, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_NONE };                                 gs[2].rs = Serialize(d);
        gs[3].rs = gs[4].rs = rs[pick];
        for (int g = 0; g < NG; ++g) { gs[g].kind = g; gs[g].hash = Fnv(gs[g].rs.data(), gs[g].rs.size()); }
        if (gs[3].hash != pick) { printf("hash mismatch\n"); return 6; }
        ds->Release();
        int per = c > 4 ? atoi(v[4]) : 36, lines3 = c > 5 ? atoi(v[5]) : 140; LARGE_INTEGER q; QueryPerformanceCounter(&q);
        for (int g = 0; g < NG; ++g)
            for (int i = 0; i < per; ++i)
            {
                std::vector<BYTE> x; if (!Dxc(Source(q.QuadPart + g * 100003ull + i * 7919ull, g >= 3 ? lines3 : 18), x)) { printf("dxc failed (GP_DXC)\n"); return 7; }
                gs[g].sh.push_back(x);
            }
        remove("kp_tmp.hlsl"); remove("kp_tmp.cso");
        FILE* o = NULL; if (fopen_s(&o, v[2], "wb") || !o) return 8;
        fwrite("GPKEYPB3", 1, 8, o); UINT ng = NG; fwrite(&ng, 4, 1, o);
        for (auto& g : gs)
        {
            UINT l = (UINT)g.rs.size(), ns = (UINT)g.sh.size();
            fwrite(&g.kind, 4, 1, o); fwrite(&g.hash, 8, 1, o); fwrite(&l, 4, 1, o); fwrite(g.rs.data(), 1, l, o); fwrite(&ns, 4, 1, o);
            for (auto& s : g.sh) { UINT m2 = (UINT)s.size(); std::vector<BYTE> y = s; for (BYTE& b : y) b ^= SCRAMBLE; fwrite(&m2, 4, 1, o); fwrite(y.data(), 1, m2, o); }
        }
        fclose(o);
    }
    else
    {
        FILE* o = NULL; char h[8]; UINT ng = 0;
        if (fopen_s(&o, v[2], "rb") || !o || fread(h, 1, 8, o) != 8 || memcmp(h, "GPKEYPB3", 8) || fread(&ng, 4, 1, o) != 1) { printf("not a GPKEYPB3 file\n"); return 9; }
        gs.resize(ng);
        for (auto& g : gs)
        {
            UINT l = 0, ns = 0; fread(&g.kind, 4, 1, o); fread(&g.hash, 8, 1, o); fread(&l, 4, 1, o); g.rs.resize(l); fread(g.rs.data(), 1, l, o); fread(&ns, 4, 1, o);
            for (UINT i = 0; i < ns; ++i) { UINT m2 = 0; fread(&m2, 4, 1, o); std::vector<BYTE> y(m2); fread(y.data(), 1, m2, o); for (BYTE& b : y) b ^= SCRAMBLE; g.sh.push_back(y); }
        }
        fclose(o);
    }
    // make: every shader once (stored under the outside key) | check: the asked ones again
    int g0 = 0, g1 = (int)gs.size(), from = 0, cnt = 1 << 30;
    if (!strcmp(v[1], "check")) { g0 = atoi(v[3]); g1 = g0 + 1; if (c > 5) { from = atoi(v[4]); cnt = atoi(v[5]); } }
    for (int g = g0; g < g1 && g < (int)gs.size(); ++g)
    {
        ID3D12RootSignature* r = NULL;
        if (FAILED(dev->CreateRootSignature(0, gs[g].rs.data(), gs[g].rs.size(), IID_PPV_ARGS(&r)))) { printf("group %d: root signature failed\n", g); return 10; }
        double mn = 1e9, mx = 0, sum = 0; int quick = 0, bad = 0, k = 0;
        for (int i = from; i < (int)gs[g].sh.size() && i < from + cnt; ++i)
        {
            HRESULT hr; double t = Build(dev, r, gs[g].sh[i], hr);
            if (FAILED(hr)) { ++bad; continue; }
            ++k; if (t < 30) ++quick; sum += t; mn = min(mn, t); mx = max(mx, t);
        }
        printf("%s group %d (%s, RS %016llX): %d shaders, %d failed | %.1f to %.1f ms, avg %.1f | under 30 ms: %d\n",
               v[1], g, GNAME[gs[g].kind % NG], (unsigned long long)gs[g].hash, k, bad, mn, mx, k ? sum / k : 0, quick);
        r->Release();
    }
    return 0;
}
