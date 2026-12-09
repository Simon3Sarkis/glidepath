// ============================================================================
//  allocinfo.cpp - GLIDEPATH 0.7.5: [Fix] CacheAllocationInfo
// ----------------------------------------------------------------------------
//  Unreal Engine 4's texture streaming asks the driver, on the game thread,
//  how big each texture it may stream in would be
//  (ID3D12Device::GetResourceAllocationInfo, through RHICalcTexture2DPlatformSize).
//  In Stellar Blade (2026-12-09) a 47 ms hitch right after a save loaded was
//  29 of 36 busy game-thread samples inside the NVIDIA driver for that call.
//
//  The answer depends only on the device and the resource description, so it
//  is kept: one description (NumResourceDescs = 1) is answered from memory the
//  second time it's asked. Calls with several descriptions go to the driver.
//
//  1 = on, 2 = measure only (calls counted and timed, nothing kept), 0 = off.
//  An ALLOCINFO line every 30 s says how many calls there were, how many the
//  cache answered and how long the driver took for the rest.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <string.h>
#include <unordered_map>

typedef void (*PFN_Log)(const char*, ...);
extern "C" const int VT_GetResourceAllocationInfo;

// The C layout of the call: the 16-byte result comes back through a pointer after `this`.
typedef D3D12_RESOURCE_ALLOCATION_INFO* (STDMETHODCALLTYPE* PFN_GRAI)(ID3D12Device*, D3D12_RESOURCE_ALLOCATION_INFO*,
                                                                       UINT, UINT, const D3D12_RESOURCE_DESC*);
static PFN_GRAI o_grai;
static PFN_Log s_log;
static int s_mode;
static double s_freq = 1;

struct Key
{
    UINT64 width, alignment;
    UINT height, format, sampleCount, sampleQuality, layout, flags, mask, dim;
    UINT16 depth, mips;
    bool operator==(const Key& o) const { return memcmp(this, &o, sizeof(Key)) == 0; }
};
struct KeyHash
{
    size_t operator()(const Key& k) const
    {
        const BYTE* p = (const BYTE*)&k; UINT64 h = 1469598103934665603ull;
        for (size_t i = 0; i < sizeof(Key); ++i) { h ^= p[i]; h *= 1099511628211ull; }
        return (size_t)h;
    }
};
static std::unordered_map<Key, D3D12_RESOURCE_ALLOCATION_INFO, KeyHash> s_cache;
static SRWLOCK s_lock = SRWLOCK_INIT;
static volatile LONG s_calls, s_hits, s_multi;
static volatile LONG64 s_driverTicks, s_longestTicks;

static Key MakeKey(UINT mask, const D3D12_RESOURCE_DESC& d)
{
    Key k; memset(&k, 0, sizeof(k));   // no padding left uninitialised: the key is compared byte by byte
    k.width = d.Width; k.alignment = d.Alignment; k.height = d.Height; k.format = (UINT)d.Format;
    k.sampleCount = d.SampleDesc.Count; k.sampleQuality = d.SampleDesc.Quality; k.layout = (UINT)d.Layout;
    k.flags = (UINT)d.Flags; k.mask = mask; k.dim = (UINT)d.Dimension; k.depth = d.DepthOrArraySize; k.mips = d.MipLevels;
    return k;
}

static D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE h_grai(ID3D12Device* dev, D3D12_RESOURCE_ALLOCATION_INFO* ret,
                                                                UINT mask, UINT n, const D3D12_RESOURCE_DESC* descs)
{
    InterlockedIncrement(&s_calls);
    Key k;
    bool one = n == 1 && descs && ret;
    if (!one) InterlockedIncrement(&s_multi);
    if (one && s_mode == 1)
    {
        k = MakeKey(mask, descs[0]);
        AcquireSRWLockShared(&s_lock);
        auto it = s_cache.find(k);
        bool hit = it != s_cache.end();
        if (hit) *ret = it->second;
        ReleaseSRWLockShared(&s_lock);
        if (hit) { InterlockedIncrement(&s_hits); return ret; }
    }
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    D3D12_RESOURCE_ALLOCATION_INFO* r = o_grai(dev, ret, mask, n, descs);
    QueryPerformanceCounter(&b);
    LONG64 t = b.QuadPart - a.QuadPart;
    InterlockedAdd64(&s_driverTicks, t);
    for (LONG64 cur = s_longestTicks; t > cur; cur = s_longestTicks)
        if (InterlockedCompareExchange64(&s_longestTicks, t, cur) == cur) break;
    // UINT64_MAX size = the driver turned the description down: not kept
    if (one && s_mode == 1 && r && r->SizeInBytes != UINT64_MAX)
    {
        AcquireSRWLockExclusive(&s_lock);
        if (s_cache.size() >= 200000) s_cache.clear();   // ~16 MB at most
        s_cache[k] = *r;
        ReleaseSRWLockExclusive(&s_lock);
    }
    return r;
}

static DWORD WINAPI Reporter(LPVOID)
{
    LONG last = 0;
    for (;;)
    {
        Sleep(30000);
        LONG c = s_calls;
        if (c == last) continue;
        last = c;
        LONG64 lt = InterlockedExchange64(&s_longestTicks, 0);
        s_log("ALLOCINFO 30 s: the game asked %ld times so far (%ld with several resources) | %ld answered from memory | %.1f ms in the driver in all (longest %.2f ms in the last 30 s)",
              c, s_multi, s_hits, s_driverTicks * 1000.0 / s_freq, lt * 1000.0 / s_freq);
    }
}

void AllocInfoDevice(ID3D12Device* dev, bool (*patch)(void**, int, void*, void**), PFN_Log log, const char* ini)
{
    s_mode = GetPrivateProfileIntA("Fix", "CacheAllocationInfo", 0, ini);
    if (s_mode != 1 && s_mode != 2) return;
    if (o_grai) return;   // one device per session
    s_log = log;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = (double)f.QuadPart;
    if (!patch(*(void***)dev, VT_GetResourceAllocationInfo, (void*)h_grai, (void**)&o_grai))
    {
        log("ALLOCINFO: hooking GetResourceAllocationInfo failed - nothing done");
        return;
    }
    log("ALLOCINFO: CacheAllocationInfo = %d (%s)", s_mode, s_mode == 1 ? "texture size answers kept in memory" : "measure only");
    HANDLE t = CreateThread(NULL, 0, Reporter, NULL, 0, NULL);
    if (t) CloseHandle(t);
}
