// ============================================================================
//  keyprobe.cpp - GLIDEPATH 0.7.7: [Diagnostics] CacheKeyLog (off by default)
// ----------------------------------------------------------------------------
//  Finds out why the graphics driver's disk cache doesn't give the game the
//  shaders another program compiled ahead of time under the game's name.
//
//  S.T.A.L.K.E.R. 2 run 15 (2026-12-11, RTX 4090, driver 610.88): 74,259
//  pipelines were built outside the game; the game then built 40,786 again. The
//  compiled code is byte for byte the same, only the driver's 128-bit lookup key
//  differs. Offline, one thing changes the key and not the code: NVAPI's shader
//  extension slot (NvAPI_D3D12_SetNvShaderExtnSlotSpace / ...LocalThread). Which
//  call the game's process makes, with what, and when, is what this names:
//
//  1. every NVAPI function anything in the process asks for and calls (the game,
//     Streamline, DLSS...): the first calls with their arguments, the caller and
//     the result; for the slot functions every new slot / space
//  2. test shaders that tools\keyprobe built under the game's name beforehand
//     (glidepath_keyprobe.bin, next to the DLL). A few are built on the game's
//     own device at set moments. Quick = the driver found the entry, so the key
//     is still the outside one; slow = the key has changed by then. Every shader is
//     used once: building it stores it under the new key as well.
//  3. the game's first pipeline requests on the main device, as raw bytes
//
//  Everything goes on unchanged. The test shaders are never run.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <intrin.h>
#include <stdio.h>
#include <string.h>
#include <utility>
#include <vector>
#include "third_party/minhook/include/MinHook.h"

typedef void (*PFN_Log)(const char*, ...);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCPS)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
static PFN_Log s_log = NULL;
static bool s_on = false;
static LARGE_INTEGER s_freq;

static double MsSince(const LARGE_INTEGER& a) { LARGE_INTEGER b; QueryPerformanceCounter(&b); return (b.QuadPart - a.QuadPart) * 1000.0 / s_freq.QuadPart; }

static void Where(char* out, size_t n, void* a)
{
    HMODULE m = NULL;
    if (a && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)a, &m) && m)
    {
        char path[MAX_PATH]; DWORD l = GetModuleFileNameA(m, path, MAX_PATH);
        if (l && l < MAX_PATH) { const char* b = strrchr(path, '\\'); _snprintf_s(out, n, _TRUNCATE, "%s+0x%llX", b ? b + 1 : path, (unsigned long long)((char*)a - (char*)m)); return; }
    }
    _snprintf_s(out, n, _TRUNCATE, "code outside any module");
}
static bool CopyGuarded(void* to, const void* from, size_t n)
{
    __try { memcpy(to, from, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ---------------------------------------------------------------------------
// 1. NVAPI: nvapi_QueryInterface(id) hands out every function. Each one asked for comes back as a small
// function of ours that writes the call down and passes it on (12 pointer-sized arguments: NVAPI functions
// take integers and pointers and return an int).
// ---------------------------------------------------------------------------
typedef void* (*PFN_QI)(unsigned);
typedef INT64 (*PFN12)(void*, void*, void*, void*, void*, void*, void*, void*, void*, void*, void*, void*);
static PFN_QI o_QI = NULL;
static const int NFN = 256;
struct Fn { unsigned id; PFN12 orig; volatile LONG calls; };
static Fn s_fn[NFN];
static volatile LONG s_nFn = 0;
static SRWLOCK s_fnLock = SRWLOCK_INIT;

static const unsigned ID_SLOT = 0xAC2DFEB5, ID_SLOT_THREAD = 0x43D867C0;
static const char* Name(unsigned id)
{
    switch (id)
    {
    case ID_SLOT:        return "D3D12_SetNvShaderExtnSlotSpace";
    case ID_SLOT_THREAD: return "D3D12_SetNvShaderExtnSlotSpaceLocalThread";
    case 0x3DFACEC8:     return "D3D12_IsNvShaderExtnOpCodeSupported";
    case 0x8E90BB9F:     return "D3D11_SetNvShaderExtnSlot";
    case 0x0150E828:     return "Initialize";
    case 0xD22BDD7E:     return "Unload";
    case 0xAC1CA9E0:     return "D3D_SetSleepMode";
    case 0x852CD1D2:     return "D3D_Sleep";
    case 0xD9984C05:     return "D3D_SetLatencyMarker";
    case 0xAEF96CA1:     return "D3D_GetSleepStatus";
    case 0x1A587F9C:     return "D3D_GetLatency";
    }
    return "";
}

// the slot functions: each new (function, slot, space) is written, with a count of the rest
struct SlotSeen { unsigned id, slot, space; };
static SlotSeen s_slots[256];
static int s_nSlots = 0;
static bool NewSlot(unsigned id, unsigned slot, unsigned space)
{
    bool fresh = true;
    AcquireSRWLockExclusive(&s_fnLock);
    for (int i = 0; i < s_nSlots && fresh; ++i) fresh = !(s_slots[i].id == id && s_slots[i].slot == slot && s_slots[i].space == space);
    if (fresh && s_nSlots < 256) s_slots[s_nSlots++] = { id, slot, space };
    else fresh = false;
    ReleaseSRWLockExclusive(&s_fnLock);
    return fresh;
}
static void Probe(const char* when);
static volatile LONG s_slotProbes = 0;

static void DumpArg(char* s, size_t n, void* v)
{
    BYTE b[24];
    if ((UINT_PTR)v > 0x100000 && CopyGuarded(b, v, sizeof(b)))
    {
        const unsigned* w = (const unsigned*)b;
        _snprintf_s(s, n, _TRUNCATE, "-> %08X %08X %08X %08X %08X %08X", w[0], w[1], w[2], w[3], w[4], w[5]);
    }
    else _snprintf_s(s, n, _TRUNCATE, "0x%llX", (unsigned long long)(UINT_PTR)v);
}

template <int I> static INT64 Thunk(void* a, void* b, void* c, void* d, void* e, void* f, void* g, void* h, void* i, void* j, void* k, void* l)
{
    Fn& q = s_fn[I];
    void* caller = _ReturnAddress();
    INT64 r = q.orig(a, b, c, d, e, f, g, h, i, j, k, l);
    DWORD err = GetLastError();
    LONG n = InterlockedIncrement(&q.calls);
    if (q.id == ID_SLOT || q.id == ID_SLOT_THREAD)
    {
        unsigned slot = (unsigned)(UINT_PTR)b, space = (unsigned)(UINT_PTR)c;
        if (NewSlot(q.id, slot, space))
        {
            char w[160]; Where(w, sizeof(w), caller);
            s_log("KEYLOG: NVAPI %s(device %p, slot 0x%X, space 0x%X) = %d | call %ld | thread %lu | from %s", Name(q.id), a, slot, space, (int)r, n, GetCurrentThreadId(), w);
            if (InterlockedIncrement(&s_slotProbes) <= 3)
            {
                char t[96]; _snprintf_s(t, sizeof(t), _TRUNCATE, "on this thread right after slot 0x%X, space 0x%X", slot, space);
                Probe(t);
            }
        }
    }
    else if (n <= 4)
    {
        char w[160], x[3][96]; Where(w, sizeof(w), caller);
        DumpArg(x[0], sizeof(x[0]), b); DumpArg(x[1], sizeof(x[1]), c); DumpArg(x[2], sizeof(x[2]), d);
        s_log("KEYLOG: NVAPI %08X %s(%p | %s | %s | %s) = %d | call %ld | thread %lu | from %s", q.id, Name(q.id), a, x[0], x[1], x[2], (int)r, n, GetCurrentThreadId(), w);
    }
    else if (n == 100 || n == 10000 || n == 1000000) s_log("KEYLOG: NVAPI %08X %s called %ld times so far", q.id, Name(q.id), n);
    SetLastError(err);
    return r;
}
template <int... I> static void* ThunkAt(int n, std::integer_sequence<int, I...>)
{
    static void* const t[] = { (void*)Thunk<I>... };
    return t[n];
}

static void* h_QI(unsigned id)
{
    void* p = o_QI(id);
    // NVAPI's own start / end-of-call notes: called around every other call and not ours to change
    if (!p || id == 0x33C7358C || id == 0x593E8644) return p;
    int at = -1; bool fresh = false;
    AcquireSRWLockExclusive(&s_fnLock);
    for (int i = 0; i < s_nFn && at < 0; ++i) if (s_fn[i].id == id && s_fn[i].orig == (PFN12)p) at = i;
    if (at < 0 && s_nFn < NFN) { at = s_nFn; s_fn[at].id = id; s_fn[at].orig = (PFN12)p; s_nFn = at + 1; fresh = true; }
    ReleaseSRWLockExclusive(&s_fnLock);
    if (fresh) { char w[160]; Where(w, sizeof(w), _ReturnAddress()); s_log("KEYLOG: NVAPI %08X %s asked for by %s", id, Name(id), w); }
    return at < 0 ? p : ThunkAt(at, std::make_integer_sequence<int, NFN>());
}

// ---------------------------------------------------------------------------
// 2. the test shaders
// ---------------------------------------------------------------------------
static std::vector<BYTE> s_file;
static struct Blob { const BYTE* p; UINT n; } s_rsBlob, s_sh[256];
static int s_nSh = 0;
static volatile LONG s_next = 0;
static ID3D12Device* s_dev = NULL;
static PFN_CCPS s_ccps = NULL;
static ID3D12RootSignature* s_rs = NULL;
static const int PER_PROBE = 4;       // two shaders in the old format (DXBC), then two in the one Unreal 5 uses (DXIL)
static const double QUICK_MS = 30.0;   // found: 4-10 ms, compiled: 100 ms and more (RTX 4090, offline)
// The shaders stay scrambled in memory until they are built: [Shaders] AheadCompute looks for compute shaders in the
// process's memory and would build these before their test (seen in the offline dry run).
static const BYTE SCRAMBLE = 0xA7;

static bool LoadShaders(const char* dir)
{
    char path[MAX_PATH]; _snprintf_s(path, sizeof(path), _TRUNCATE, "%sglidepath_keyprobe.bin", dir);
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {}; GetFileSizeEx(f, &sz); DWORD got = 0;
    bool ok = sz.QuadPart > 16 && sz.QuadPart < (16 << 20);
    if (ok) { s_file.resize((size_t)sz.QuadPart); ok = ReadFile(f, s_file.data(), (DWORD)s_file.size(), &got, NULL) && got == s_file.size() && !memcmp(s_file.data(), "GPKEYPB2", 8); }
    CloseHandle(f);
    if (!ok) return false;
    size_t o = 8;   // blobs: UINT32 size, scrambled bytes; the root signature first
    for (int i = 0; o + 4 <= s_file.size() && s_nSh < 256; ++i)
    {
        UINT n = *(const UINT*)&s_file[o]; o += 4;
        if (n > s_file.size() - o) break;
        if (i == 0) s_rsBlob = { &s_file[o], n }; else s_sh[s_nSh++] = { &s_file[o], n };
        o += n;
    }
    if (s_rsBlob.p) for (UINT k = 0; k < s_rsBlob.n; ++k) ((BYTE*)s_rsBlob.p)[k] ^= SCRAMBLE;   // the root signature is no shader: plain from here on
    return s_nSh > 0;
}

static void Probe(const char* when)
{
    static thread_local bool inside = false;
    if (inside || !s_dev || !s_ccps || !s_rs || !s_nSh) return;
    inside = true;
    char ms[160] = ""; int quick = 0, done = 0, first = InterlockedAdd(&s_next, PER_PROBE) - PER_PROBE;
    for (int k = 0; k < PER_PROBE; ++k)
    {
        int at = first + k;
        if (at >= s_nSh) break;
        std::vector<BYTE> code(s_sh[at].p, s_sh[at].p + s_sh[at].n); for (BYTE& b : code) b ^= SCRAMBLE;
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {}; d.pRootSignature = s_rs; d.CS = { code.data(), code.size() };
        ID3D12PipelineState* p = NULL; LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
        HRESULT hr = s_ccps(s_dev, &d, IID_PPV_ARGS(&p));
        double t = MsSince(t0); if (p) p->Release();
        SecureZeroMemory(code.data(), code.size());
        size_t l = strlen(ms);
        if (FAILED(hr)) { _snprintf_s(ms + l, sizeof(ms) - l, _TRUNCATE, " failed 0x%08lX", (unsigned long)hr); continue; }
        ++done; if (t < QUICK_MS) ++quick;
        _snprintf_s(ms + l, sizeof(ms) - l, _TRUNCATE, "%s %.1f", k == 0 ? " DXBC" : k == PER_PROBE / 2 ? " DXIL" : "", t);
    }
    if (done) s_log("KEYLOG: TEST %s | %s (%d of %d quick) | ms%s | shaders from %d | thread %lu", when,
                    quick == done ? "FOUND in the cache: same key as outside the game" : quick == 0 ? "NOT FOUND: the key has changed" : "MIXED (see DXBC / DXIL)",
                    quick, done, ms, first, GetCurrentThreadId());
    inside = false;
}

static DWORD WINAPI OwnThread(LPVOID p)
{
    char w[128]; _snprintf_s(w, sizeof(w), _TRUNCATE, "on a thread of Glidepath's, %s", (const char*)p);
    Probe(w);
    return 0;
}
static void ProbeOwn(const char* when) { HANDLE h = CreateThread(NULL, 0, OwnThread, (LPVOID)when, 0, NULL); if (h) CloseHandle(h); }

// glidepath.cpp, PatchDevice: the game's main device was just made (on the thread that made it)
void KeyProbeDevice(ID3D12Device* dev, PFN_CCPS ccps)
{
    if (!s_on || s_dev) return;
    if (s_nSh && SUCCEEDED(dev->CreateRootSignature(0, s_rsBlob.p, s_rsBlob.n, IID_PPV_ARGS(&s_rs))) && s_rs) s_ccps = ccps;
    // no reference on the device: the game's lives as long as the process does here, and the probes stop after 3,000 pipelines
    s_dev = dev;
    s_log("KEYLOG: main device %p", dev);
    Probe("as the game's device is made");
    ProbeOwn("as the game's device is made");
}

// ---------------------------------------------------------------------------
// 3. the game's own requests (glidepath.cpp: before every pipeline the game asks for)
// ---------------------------------------------------------------------------
static volatile LONG s_asked = 0;
static void Request(ID3D12Device* d, const void* stream, size_t size, LONG n)
{
    BYTE b[1024]; size_t m = size < sizeof(b) ? size : sizeof(b);
    if (!stream || !CopyGuarded(b, stream, m)) return;
    char hex[2 * 1024 + 300]; size_t o = 0;
    for (size_t i = 0; i < m && o + 10 < sizeof(hex); ++i) o += _snprintf_s(hex + o, sizeof(hex) - o, _TRUNCATE, "%02X%s", b[i], i % 8 == 7 ? " " : "");
    s_log("KEYLOG: REQUEST %ld on device %p%s, %zu bytes: %s", n, d, d == s_dev ? " (main)" : "", size, hex);
    // each shader's container hash (DXBC / DXIL header, bytes 4-19), to find it in the recording
    for (size_t q = 0; q + 24 <= m; q += 8)
    {
        const BYTE* code; SIZE_T len; memcpy(&code, b + q, 8); memcpy(&len, b + q + 8, 8);
        BYTE h[20];
        if ((UINT_PTR)code > 0x100000 && len > 64 && len < (64 << 20) && CopyGuarded(h, code, 20) && !memcmp(h, "DXBC", 4))
        {
            char s[40]; for (int i = 0; i < 16; ++i) _snprintf_s(s + i * 2, sizeof(s) - i * 2, _TRUNCATE, "%02X", h[4 + i]);
            s_log("KEYLOG:   request %ld shader at +%zu: %zu bytes, hash %s", n, q, (size_t)len, s);
        }
    }
}
void KeyProbeRequest(ID3D12Device* d, const void* stream, size_t size)
{
    if (!s_on) return;
    LONG n = InterlockedIncrement(&s_asked);
    if (n > 3000) return;
    if (n <= 4 || (n >= 300 && n < 304) || (n >= 2000 && n < 2004)) Request(d, stream, size, n);
    static const struct { LONG n; const char* t; } AT[] = { { 1, "before the game's 1st pipeline" }, { 20, "before its 20th pipeline" }, { 300, "before its 300th pipeline" }, { 2000, "before its 2,000th pipeline" } };
    for (auto& a : AT) if (n == a.n)
    {
        char w[96]; _snprintf_s(w, sizeof(w), _TRUNCATE, "on the game's own thread, %s", a.t);
        Probe(w); ProbeOwn(a.t);
    }
}

// ---------------------------------------------------------------------------
void KeyProbeInit(const char* ini, const char* dir, PFN_Log log)
{
    if (!GetPrivateProfileIntA("Diagnostics", "CacheKeyLog", 0, ini)) return;
    s_log = log; QueryPerformanceFrequency(&s_freq);
    bool have = LoadShaders(dir);
    bool already = GetModuleHandleW(L"nvapi64.dll") != NULL, hooked = false;
    HMODULE nv = LoadLibraryExW(L"nvapi64.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);   // kept: the game loads the same one
    void* qi = nv ? (void*)GetProcAddress(nv, "nvapi_QueryInterface") : NULL;
    if (qi) hooked = MH_CreateHook(qi, (void*)h_QI, (void**)&o_QI) == MH_OK && MH_EnableHook(qi) == MH_OK;
    s_on = true;
    log("KEYLOG: on ([Diagnostics] CacheKeyLog) | NVAPI %s | %d test shaders%s",
        !nv ? "not on this PC" : !hooked ? "NOT watched (hook failed)" : already ? "watched (it was loaded before Glidepath: earlier calls are missing)" : "watched from its first call",
        s_nSh, have ? "" : " - glidepath_keyprobe.bin is missing or unreadable, only the calls are logged");
}
