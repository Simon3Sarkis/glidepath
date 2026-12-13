// GLIDEPATH 0.7.8: [Fix] DirectStreamViews - the RE Engine's small streaming copies past a mod's stand-in device.
//
// Resident Evil 4 (a Windows trace, 2026-12-13): the RE Engine copies every piece of streamed buffer data with its own
// small compute dispatch, and makes two descriptors for each on the thread that draws the frame (CreateUnordered-
// AccessView + CreateShaderResourceView, raw buffer views). With a mod that gives the game a stand-in ID3D12Device
// (RE4RS), each of those goes through the mod, which takes a lock and records the descriptor: 57% of the time in that
// routine, which is 0.5 ms of a normal frame and up to 8.5 ms of a 19 ms one when the game streams.
//
// The mod's records are for picking out images; these are plain buffers. So for the two calls in that one routine,
// told by their return addresses, the real device is called directly. Everything else goes through the mod as before.
// Nothing in the game's or the mod's code or files is changed: the stand-in device object gets a copy of its own
// function table with these two entries replaced. Off when anything isn't as expected; the log says what.
#include <windows.h>
#include <d3d12.h>
#include <intrin.h>
#include <string.h>
#include "readable.h"
#include "directviews.h"

#define VT_SRV 18   // ID3D12Device::CreateShaderResourceView
#define VT_UAV 19   // ID3D12Device::CreateUnorderedAccessView

typedef void (STDMETHODCALLTYPE* PFN_Srv)(ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (STDMETHODCALLTYPE* PFN_Uav)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);

static void (*s_log)(const char*, ...) = NULL;
static int s_mode = 0;                        // 0 off, 1 direct, 2 count only (through the mod, for comparing)
static ID3D12Device* volatile s_real = NULL;  // the device Windows gave the mod
static ID3D12Device* s_outer = NULL;          // the mod's, which the game holds
static PFN_Srv s_outSrv = NULL, s_realSrv = NULL;
static PFN_Uav s_outUav = NULL, s_realUav = NULL;
static void* volatile s_siteUav[2] = {};       // return addresses of the two calls; the engine has the routine twice (two kinds of command list)
static void* volatile s_siteSrv[2] = {};
static void* volatile s_resVt = NULL;         // Direct3D's own ID3D12Resource table: a resource with another one goes through the mod
// counted without locked instructions: one thread makes nearly all of these calls, a lost count doesn't matter
static LONG64 s_direct = 0, s_kept = 0, s_seen = 0;
static void* s_table[160];

static bool ModuleIs(const void* p, const wchar_t* want)
{
    HMODULE m = NULL;
    wchar_t f[MAX_PATH];
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)p, &m) ||
        !GetModuleFileNameW(m, f, MAX_PATH)) return false;
    const wchar_t* n = wcsrchr(f, L'\\');
    return _wcsicmp(n ? n + 1 : f, want) == 0;
}

// Direct3D's own resource? Its table is learned from the first one seen; a different one is checked every time (rare)
static __forceinline bool Plain(ID3D12Resource* r)
{
    if (!r) return false;
    void* vt = *(void**)r;
    if (vt == s_resVt) return true;
    if (!ModuleIs(vt, L"D3D12Core.dll")) return false;
    if (!s_resVt) InterlockedCompareExchangePointer(&s_resVt, vt, NULL);
    return true;
}

static __forceinline bool At(void* a, void* volatile* site) { return a == site[0] || a == site[1]; }

static void STDMETHODCALLTYPE h_Uav(ID3D12Device* self, ID3D12Resource* r, ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    if (!At(_ReturnAddress(), s_siteUav) || self != s_outer) { s_outUav(self, r, counter, d, h); return; }
    bool direct = s_mode == 1 && !counter && d && d->ViewDimension == D3D12_UAV_DIMENSION_BUFFER && Plain(r);
    if (direct) { ++s_direct; s_realUav(s_real, r, NULL, d, h); }
    else { ++s_kept; s_outUav(self, r, counter, d, h); }
}

static void STDMETHODCALLTYPE h_Srv(ID3D12Device* self, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    if (!At(_ReturnAddress(), s_siteSrv) || self != s_outer) { s_outSrv(self, r, d, h); return; }
    bool direct = s_mode == 1 && d && d->ViewDimension == D3D12_SRV_DIMENSION_BUFFER && Plain(r);
    if (direct) { ++s_direct; s_realSrv(s_real, r, d, h); }
    else { ++s_kept; s_outSrv(self, r, d, h); }
}

// The routine, by the two calls and what follows them (the registers and structure the next step uses). One or two
// matches, the second call at its known distance from the first in each, or nothing is done.
static const BYTE P_UAV[] = { 0xFF, 0x90, 0x98, 0, 0, 0, 0x48, 0x8B, 0x06, 0x4C, 0x8B, 0xC7, 0x33, 0xD2, 0x8B, 0x88 };
static const BYTE P_SRV[] = { 0xFF, 0x90, 0x90, 0, 0, 0, 0x48, 0x8B, 0x06, 0x44, 0x8B, 0x80 };
static const BYTE P_SRV2[] = { 0x48, 0x8B, 0x46, 0x10 };   // 4 bytes (an offset) after P_SRV

static DWORD WINAPI FindThread(LPVOID)
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    BYTE* uav[2] = {}; BYTE* srv[2] = {};
    int nu = 0, ns = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    {
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        GpForReadable(base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, [&](BYTE* p, size_t n) {
            if (n < 32) return;
            BYTE* end = p + n - 32;
            while (p < end && (p = (BYTE*)memchr(p, 0xFF, end - p)) != NULL)
            {
                if (p[1] == 0x90)
                {
                    if (!memcmp(p, P_UAV, sizeof(P_UAV))) { if (nu < 2) uav[nu] = p; ++nu; }
                    else if (!memcmp(p, P_SRV, sizeof(P_SRV)) && !memcmp(p + sizeof(P_SRV) + 4, P_SRV2, sizeof(P_SRV2))) { if (ns < 2) srv[ns] = p; ++ns; }
                }
                ++p;
            }
        });
    }
    bool ok = nu >= 1 && nu <= 2 && ns == nu;
    for (int i = 0; ok && i < nu; ++i) ok = srv[i] - uav[i] == 0xA1;   // both found in address order
    if (!ok)
    {
        s_log("STREAM VIEWS: the game's streaming copy isn't in this exe as expected (%d + %d places) - off", nu, ns);
        return 0;
    }
    for (int i = 0; i < nu; ++i) { s_siteSrv[i] = srv[i] + 6; s_siteUav[i] = uav[i] + 6; }
    s_log("STREAM VIEWS: the game's streaming copy is at exe+0x%llX%s - its descriptors %s", (unsigned long long)(uav[0] - base),
          nu > 1 ? " (and a second one)" : "", s_mode == 1 ? "go straight to Direct3D" : "are only counted");
    return 0;
}

void DirectViewsInit(const char* ini, void (*log)(const char*, ...))
{
    s_log = log;
    s_mode = GetPrivateProfileIntA("Fix", "DirectStreamViews", 0, ini);
    if (s_mode < 0 || s_mode > 2) s_mode = 1;
    if (s_mode) log("config: [Fix] DirectStreamViews = %d", s_mode);
}

bool DirectViewsOn() { return s_mode != 0; }

void DirectViewsReal(ID3D12Device* dev)
{
    if (s_mode && dev && !s_real && ModuleIs(*(void**)dev, L"D3D12Core.dll"))
    {
        dev->AddRef();   // kept for the process's life
        if (InterlockedCompareExchangePointer((void* volatile*)&s_real, dev, NULL)) dev->Release();
    }
}

void DirectViewsOuter(void* made)
{
    if (!s_mode || !made || s_outer) return;
    ID3D12Device* out = NULL;
    if (FAILED(((IUnknown*)made)->QueryInterface(IID_PPV_ARGS(&out))) || !out) return;
    void** vt = *(void***)out;
    LUID a = out->GetAdapterLuid(), b = a;
    if (s_real) b = s_real->GetAdapterLuid();
    if (!s_real) s_log("STREAM VIEWS: the real device wasn't seen - off");
    else if (a.LowPart != b.LowPart || a.HighPart != b.HighPart) s_log("STREAM VIEWS: the game's device is on another graphics card than the one seen - off");
    else if (ModuleIs(vt, L"D3D12Core.dll")) s_log("STREAM VIEWS: the game has Direct3D's own device, no mod in between - not needed");
    else
    {
        // the table's length isn't stored anywhere: entries that point at code, up to the first that doesn't
        int n = 0;
        MEMORY_BASIC_INFORMATION f;
        bool front = VirtualQuery(vt - 1, &f, sizeof(f)) && f.State == MEM_COMMIT && GpPageReadable(f.Protect);
        for (; front && n < (int)(sizeof(s_table) / sizeof(s_table[0])) - 1; ++n)
        {
            MEMORY_BASIC_INFORMATION a, b;
            if (!VirtualQuery(vt + n, &a, sizeof(a)) || a.State != MEM_COMMIT || !GpPageReadable(a.Protect)) break;
            if (!vt[n] || !VirtualQuery(vt[n], &b, sizeof(b)) || b.State != MEM_COMMIT ||
                !(b.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) break;
        }
        if (n <= VT_UAV || n >= (int)(sizeof(s_table) / sizeof(s_table[0])) - 1)
            s_log("STREAM VIEWS: the mod's device isn't as expected (%d functions) - off", n);
        else
        {
            void** real = *(void***)s_real;
            s_realSrv = (PFN_Srv)real[VT_SRV]; s_realUav = (PFN_Uav)real[VT_UAV];
            s_outSrv = (PFN_Srv)vt[VT_SRV];    s_outUav = (PFN_Uav)vt[VT_UAV];
            memcpy(s_table, vt - 1, (n + 1) * sizeof(void*));   // [0]: the type information in front of the table
            s_table[1 + VT_SRV] = (void*)h_Srv;
            s_table[1 + VT_UAV] = (void*)h_Uav;
            s_outer = out;
            InterlockedExchangePointer((void* volatile*)out, &s_table[1]);
            s_log("STREAM VIEWS: the game draws through a mod's device (%d functions) - looking for the game's streaming copy", n);
            HANDLE t = CreateThread(NULL, 0, FindThread, NULL, 0, NULL);
            if (t) CloseHandle(t);
        }
    }
    out->Release();
}

LONG DirectViewsFrame()
{
    LONG64 now = s_direct + s_kept, was = s_seen;
    s_seen = now;
    return (LONG)((now - was) / 2);
}

void DirectViewsEnd()
{
    static LONG once = 0;   // Windows ends a process in two steps, and the log is gone by the second
    if (s_siteUav[0] && !InterlockedExchange(&once, 1)) s_log("STREAM VIEWS: %lld descriptors went straight to Direct3D, %lld through the mod", s_direct, s_kept);
}
