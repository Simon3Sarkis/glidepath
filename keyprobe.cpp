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
//     (glidepath_keyprobe.bin, next to the DLL), in five groups that differ only
//     in their root signature: plain / + Unreal's static samplers / + the NVIDIA
//     slot UAV (u0 space999) / the game's most used compute root signature as an
//     object Glidepath makes / the same root signature through the GAME's own
//     object (taken from the game's first request that uses it). Two of each are
//     built on the game's device at set moments, on the game's thread and on one
//     of Glidepath's. Quick = the driver found the entry, so the key is still the
//     outside one; slow = the key changed. A group that turns slow names what
//     changes the key (run 15: the same pipelines got other keys in the game than
//     outside, while plain test shaders kept theirs). Every shader is used once.
//  3. the game's first pipeline requests on the main device, as raw bytes
//  4. every shader the game sends, byte for byte against the copy recorded under
//     its digest (glidepath_pipelines.bin)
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
#include <algorithm>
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
// 2. the test shaders, in groups (tools\keyprobe\keyprobe_make.cpp writes them)
// ---------------------------------------------------------------------------
// pso.cpp: the root signature a pipeline request names, and the hash Glidepath gave it when it was made
ID3D12RootSignature* PsoStreamRootSig(const D3D12_PIPELINE_STATE_STREAM_DESC* d);
bool PsoRootSigHashOf(ID3D12RootSignature* rs, UINT64* h);

static const int NG = 5, G_GAMEOBJ = 4;
static const char* GNAME[NG] = { "plain", "+samplers", "+slot u0 space999", "game root sig (Glidepath's object)", "game root sig (the GAME's object)" };
// The shaders stay scrambled in memory until they are built: [Shaders] AheadCompute looks for compute shaders in the
// process's memory and would build these before their test (seen in the offline dry run).
static const BYTE SCRAMBLE = 0xA7;
static const int PER_PROBE = 2;
static const double QUICK_MS = 30.0;   // found: 1-14 ms, compiled: 150 ms and more (RTX 4090, offline)
struct Blob { const BYTE* p; UINT n; };
struct Group { Blob rs; UINT64 hash; std::vector<Blob> sh; ID3D12RootSignature* volatile obj; volatile LONG next; };
static std::vector<BYTE> s_file;
static Group s_g[NG];
static int s_ng = 0, s_nSh = 0;
static ID3D12Device* s_dev = NULL;
static PFN_CCPS s_ccps = NULL;

static bool LoadShaders(const char* dir)
{
    char path[MAX_PATH]; _snprintf_s(path, sizeof(path), _TRUNCATE, "%sglidepath_keyprobe.bin", dir);
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {}; GetFileSizeEx(f, &sz); DWORD got = 0;
    bool ok = sz.QuadPart > 16 && sz.QuadPart < (64 << 20);
    if (ok) { s_file.resize((size_t)sz.QuadPart); ok = ReadFile(f, s_file.data(), (DWORD)s_file.size(), &got, NULL) && got == s_file.size() && !memcmp(s_file.data(), "GPKEYPB3", 8); }
    CloseHandle(f);
    if (!ok) return false;
    // UINT32 groups; each: UINT32 kind, UINT64 root signature hash, UINT32 size + root signature, UINT32 count,
    // then (UINT32 size + scrambled shader) per shader
    size_t o = 8; const size_t n = s_file.size();
    auto u32 = [&](UINT& v) { if (o + 4 > n) return false; memcpy(&v, &s_file[o], 4); o += 4; return true; };
    UINT ng = 0; if (!u32(ng)) return false;
    for (UINT g = 0; g < ng; ++g)
    {
        UINT kind = 0, len = 0, cnt = 0; UINT64 h = 0;
        if (!u32(kind) || o + 8 > n) return false;
        memcpy(&h, &s_file[o], 8); o += 8;
        if (!u32(len) || len > n - o) return false;
        Blob rs = { &s_file[o], len }; o += len;
        if (!u32(cnt) || kind >= (UINT)NG) return false;
        Group& G = s_g[kind]; G.rs = rs; G.hash = h; G.obj = NULL; G.next = 0;
        for (UINT i = 0; i < cnt; ++i) { UINT m = 0; if (!u32(m) || m > n - o) return false; G.sh.push_back({ &s_file[o], m }); o += m; ++s_nSh; }
        if ((int)kind + 1 > s_ng) s_ng = kind + 1;
    }
    return s_ng > 0;
}

static void Probe(const char* when)
{
    static thread_local bool inside = false;
    if (inside || !s_dev || !s_ccps || !s_ng) return;
    inside = true;
    char out[900] = ""; size_t ol = 0; int groups = 0;
    for (int g = 0; g < s_ng; ++g)
    {
        Group& G = s_g[g];
        ID3D12RootSignature* rs = G.obj;
        if (!rs) continue;
        int first = InterlockedAdd(&G.next, PER_PROBE) - PER_PROBE;
        char ms[80] = ""; int quick = 0, done = 0, failed = 0;
        for (int k = 0; k < PER_PROBE && first + k < (int)G.sh.size(); ++k)
        {
            const Blob& b = G.sh[first + k];
            std::vector<BYTE> code(b.p, b.p + b.n); for (BYTE& x : code) x ^= SCRAMBLE;
            D3D12_COMPUTE_PIPELINE_STATE_DESC d = {}; d.pRootSignature = rs; d.CS = { code.data(), code.size() };
            ID3D12PipelineState* p = NULL; LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
            HRESULT hr = s_ccps(s_dev, &d, IID_PPV_ARGS(&p));
            double t = MsSince(t0); if (p) p->Release();
            SecureZeroMemory(code.data(), code.size());
            size_t l = strlen(ms);
            if (FAILED(hr)) { ++failed; _snprintf_s(ms + l, sizeof(ms) - l, _TRUNCATE, "%sfailed 0x%08lX", l ? " " : "", (unsigned long)hr); continue; }
            ++done; if (t < QUICK_MS) ++quick;
            _snprintf_s(ms + l, sizeof(ms) - l, _TRUNCATE, "%s%.1f", l ? " " : "", t);
        }
        if (!done && !failed) continue;   // this group's shaders are used up
        ++groups;
        ol += _snprintf_s(out + ol, sizeof(out) - ol, _TRUNCATE, " | %s: %s (%s ms)", GNAME[g],
                          !done ? "FAILED" : quick == done ? "FOUND" : quick == 0 ? "NOT FOUND" : "MIXED", ms);
    }
    if (groups) s_log("KEYLOG: TEST %s | thread %lu%s", when, GetCurrentThreadId(), out);
    inside = false;
}

static DWORD WINAPI OwnThread(LPVOID p)
{
    char w[160]; _snprintf_s(w, sizeof(w), _TRUNCATE, "on a thread of Glidepath's, %s", (const char*)p);
    Probe(w);
    return 0;
}
// when: a string literal (the thread reads it later)
static void ProbeOwn(const char* when) { HANDLE h = CreateThread(NULL, 0, OwnThread, (LPVOID)when, 0, NULL); if (h) CloseHandle(h); }

// glidepath.cpp, PatchDevice: the game's main device was just made (on the thread that made it)
void KeyProbeDevice(ID3D12Device* dev, PFN_CCPS ccps)
{
    if (!s_on || s_dev) return;
    char made[300] = "";
    for (int g = 0; g < s_ng; ++g)
    {
        if (g == G_GAMEOBJ || !s_g[g].rs.n) continue;   // the game's own object is taken from its requests
        ID3D12RootSignature* r = NULL;   // made the game's way: through the device (and Glidepath's hook, which tags it)
        HRESULT hr = dev->CreateRootSignature(0, s_g[g].rs.p, s_g[g].rs.n, IID_PPV_ARGS(&r));
        if (SUCCEEDED(hr) && r) s_g[g].obj = r;
        size_t l = strlen(made);
        _snprintf_s(made + l, sizeof(made) - l, _TRUNCATE, "%s%s %s", l ? ", " : "", GNAME[g], SUCCEEDED(hr) ? "ok" : "FAILED");
    }
    s_ccps = ccps;
    // no reference on the device: the game's lives as long as the process does here
    s_dev = dev;
    s_log("KEYLOG: main device %p | test root signatures: %s | waiting for the game's own object for root signature %016llX",
          dev, made, (unsigned long long)s_g[G_GAMEOBJ].hash);
    Probe("as the game's device is made");
    ProbeOwn("as the game's device is made");
}

// ---------------------------------------------------------------------------
// 4. byte check: is every shader the game sends byte for byte the one recorded under its digest?
// ---------------------------------------------------------------------------
// Stalker 2, 2026-12-11: Glidepath's preload rebuilds recorded pipelines in the game and gets the driver's outside
// key; the game's own builds of the same pipelines (same compiled code) got other keys in run 15. The recording keeps
// each shader's bytes once, filed under the container's own hash (pso.cpp Digest), so bytes the container hash
// doesn't cover - or a container whose hash wasn't redone - would differ unseen. This compares every byte.
void PsoShaderDigest(const void* code, size_t n, char out[16]);
int PsoStreamShaders(const D3D12_PIPELINE_STATE_STREAM_DESC* d, D3D12_SHADER_BYTECODE* out, int max);
bool PsoDxbcOk(const BYTE* code, size_t size);

#include <string>
#include <unordered_map>
struct RecShader { const BYTE* p; UINT n; };
static std::unordered_map<std::string, RecShader> s_recSh;   // digest -> recorded bytes (mapped file)
struct SeenShader { UINT64 full; UINT n; };
static std::unordered_map<std::string, SeenShader> s_seenSh;  // digest -> the game's first bytes this launch
static SRWLOCK s_bcLock = SRWLOCK_INIT;
static LONG s_bcUnique, s_bcNotRec, s_bcSame, s_bcDiff, s_bcSize, s_bcVaries, s_bcBadSum, s_bcDumped;
static char s_bcDir[MAX_PATH];

static void MapRecording(const char* dir)
{
    char path[MAX_PATH]; _snprintf_s(path, sizeof(path), _TRUNCATE, "%sglidepath_pipelines.bin", dir);
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz = {}; GetFileSizeEx(f, &sz);
    HANDLE mp = sz.QuadPart > 16 ? CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
    const BYTE* m = mp ? (const BYTE*)MapViewOfFile(mp, FILE_MAP_READ, 0, 0, (SIZE_T)sz.QuadPart) : NULL;   // kept for the process's life
    CloseHandle(f);
    if (!m) return;
    const size_t n = (size_t)sz.QuadPart;
    for (size_t q = 16; q + 5 <= n;)
    {
        UINT L; memcpy(&L, m + q + 1, 4);
        if (L > n - q - 5) break;
        if (m[q] == 'S' && L > 16) s_recSh.emplace(std::string((const char*)m + q + 5, 16), RecShader{ m + q + 5 + 16, L - 16 });
        q += 5 + L;
    }
}

static UINT64 FullHash(const BYTE* b, size_t n) { UINT64 h = 1469598103934665603ull; for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; } return h ^ n; }

// the container part (fourcc) that holds byte offset 'at'
static void PartAt(const BYTE* b, size_t n, size_t at, char out[8])
{
    strcpy_s(out, 8, "header");
    if (n < 32 || memcmp(b, "DXBC", 4)) { strcpy_s(out, 8, "?"); return; }
    UINT parts; memcpy(&parts, b + 28, 4);
    for (UINT i = 0; i < parts && 32 + i * 4 + 4 <= n; ++i)
    {
        UINT off; memcpy(&off, b + 32 + i * 4, 4);
        if (off + 8 > n) break;
        UINT len; memcpy(&len, b + off + 4, 4);
        if (at >= off && at < (size_t)off + 8 + len) { memcpy(out, b + off, 4); out[4] = 0; return; }
    }
}
static void PartList(const BYTE* b, size_t n, char* out, size_t cap)
{
    out[0] = 0; if (n < 32 || memcmp(b, "DXBC", 4)) return;
    UINT parts; memcpy(&parts, b + 28, 4);
    for (UINT i = 0; i < parts && i < 24 && 32 + i * 4 + 4 <= n; ++i)
    {
        UINT off; memcpy(&off, b + 32 + i * 4, 4); if (off + 8 > n) break;
        UINT len; memcpy(&len, b + off + 4, 4); size_t l = strlen(out);
        _snprintf_s(out + l, cap - l, _TRUNCATE, "%s%.4s %u", l ? ", " : "", (const char*)b + off, len);
    }
}
static void DumpPair(int k, const char* dg, const BYTE* game, size_t gn, const RecShader& r)
{
    char p[MAX_PATH]; FILE* f = NULL;
    _snprintf_s(p, sizeof(p), _TRUNCATE, "%sglidepath_keyprobe_diff%d_game.bin", s_bcDir, k);
    if (!fopen_s(&f, p, "wb") && f) { fwrite(game, 1, gn, f); fclose(f); }
    _snprintf_s(p, sizeof(p), _TRUNCATE, "%sglidepath_keyprobe_diff%d_recorded.bin", s_bcDir, k);
    if (!fopen_s(&f, p, "wb") && f) { fwrite(r.p, 1, r.n, f); fclose(f); }
    (void)dg;
}
static void BcSummary(const char* why)
{
    s_log("KEYLOG: BYTES %s | %ld different shaders sent | not in the recording %ld | same bytes as recorded %ld | DIFFERENT bytes, same size %ld | different size %ld | changed within this launch %ld | own hash not matching the bytes %ld",
          why, s_bcUnique, s_bcNotRec, s_bcSame, s_bcDiff, s_bcSize, s_bcVaries, s_bcBadSum);
}
static void CheckShader(const D3D12_SHADER_BYTECODE& sb)
{
    if (!sb.pShaderBytecode || sb.BytecodeLength < 32 || sb.BytecodeLength > (64u << 20)) return;
    const BYTE* b = (const BYTE*)sb.pShaderBytecode; const size_t n = sb.BytecodeLength;
    char dg[16]; PsoShaderDigest(b, n, dg);
    std::string key(dg, 16);
    UINT64 full = FullHash(b, n);
    AcquireSRWLockExclusive(&s_bcLock);
    auto seen = s_seenSh.find(key);
    if (seen != s_seenSh.end())
    {
        bool varies = seen->second.full != full || seen->second.n != n;
        if (varies) { seen->second.full = full; seen->second.n = (UINT)n; }
        ReleaseSRWLockExclusive(&s_bcLock);
        if (varies && InterlockedIncrement(&s_bcVaries) <= 10)
        {
            char hx[33]; for (int i = 0; i < 16; ++i) _snprintf_s(hx + i * 2, 3, _TRUNCATE, "%02X", (BYTE)dg[i]);
            s_log("KEYLOG: BYTES shader %s came again with other bytes in this launch (%zu bytes)", hx, n);
        }
        return;
    }
    s_seenSh.emplace(key, SeenShader{ full, (UINT)n });
    ReleaseSRWLockExclusive(&s_bcLock);
    LONG u = InterlockedIncrement(&s_bcUnique);
    if (!PsoDxbcOk(b, n)) InterlockedIncrement(&s_bcBadSum);
    auto r = s_recSh.find(key);
    if (r == s_recSh.end()) InterlockedIncrement(&s_bcNotRec);
    else if (r->second.n == n && !memcmp(r->second.p, b, n)) InterlockedIncrement(&s_bcSame);
    else
    {
        bool sameSize = r->second.n == n;
        LONG k = InterlockedIncrement(sameSize ? &s_bcDiff : &s_bcSize) + (sameSize ? 0 : 1000);
        LONG shown = InterlockedIncrement(&s_bcDumped);
        if (shown <= 25)
        {
            size_t first = 0, cnt = 0, m = n < r->second.n ? n : r->second.n;
            for (size_t i = 0; i < m; ++i) if (b[i] != r->second.p[i]) { if (!cnt) first = i; ++cnt; }
            char part[8]; PartAt(b, n, first, part);
            char pg[300], pr[300]; PartList(b, n, pg, sizeof(pg)); PartList(r->second.p, r->second.n, pr, sizeof(pr));
            char hx[33]; for (int i = 0; i < 16; ++i) _snprintf_s(hx + i * 2, 3, _TRUNCATE, "%02X", (BYTE)dg[i]);
            s_log("KEYLOG: BYTES shader %s: game %zu bytes (own hash %s), recorded %u bytes (own hash %s) | %zu bytes differ, the first at +%zu in part %s | game parts: %s | recorded parts: %s",
                  hx, n, PsoDxbcOk(b, n) ? "ok" : "NOT matching", r->second.n, PsoDxbcOk(r->second.p, r->second.n) ? "ok" : "NOT matching",
                  cnt, first, part, pg, pr);
            if (shown <= 4) DumpPair((int)shown, hx, b, n, r->second);
        }
        (void)k;
    }
    if (u % 2000 == 0) { char w[48]; _snprintf_s(w, sizeof(w), _TRUNCATE, "after %ld shaders", u); BcSummary(w); }
}
void KeyProbeShaders(const D3D12_SHADER_BYTECODE* list, int n)
{
    if (!s_on || s_recSh.empty()) return;
    for (int i = 0; i < n; ++i) CheckShader(list[i]);
}
void KeyProbeStreamShaders(const D3D12_PIPELINE_STATE_STREAM_DESC* desc)
{
    if (!s_on || s_recSh.empty() || !desc) return;
    D3D12_SHADER_BYTECODE sh[8]; int n = PsoStreamShaders(desc, sh, 8);
    KeyProbeShaders(sh, n);
}

// ---------------------------------------------------------------------------
// 3. the game's own requests (glidepath.cpp: before every pipeline the game asks for, on the game's thread)
// ---------------------------------------------------------------------------
static volatile LONG s_asked = 0;
static void SaltSummary(const char* why);
static void Request(ID3D12Device* d, const void* stream, size_t size, LONG n)
{
    BYTE b[1024]; size_t m = size < sizeof(b) ? size : sizeof(b);
    if (!stream || !CopyGuarded(b, stream, m)) return;
    char hex[2 * 1024 + 300]; size_t o = 0;
    for (size_t i = 0; i < m && o + 10 < sizeof(hex); ++i) o += _snprintf_s(hex + o, sizeof(hex) - o, _TRUNCATE, "%02X%s", b[i], i % 8 == 7 ? " " : "");
    s_log("KEYLOG: REQUEST %ld on device %p%s, %zu bytes: %s", n, d, d == s_dev ? " (main)" : "", size, hex);
}
void KeyProbeRequest(ID3D12Device* d, const void* stream, size_t size, ID3D12RootSignature* rs)
{
    if (!s_on) return;
    LONG n = InterlockedIncrement(&s_asked);
    if (n > 20000) return;
    if (n <= 2) Request(d, stream, size, n);
    // the game's own object for the test root signature: the first request that names it
    if (rs && s_ng > G_GAMEOBJ && !s_g[G_GAMEOBJ].obj && d == s_dev)
    {
        UINT64 h = 0;
        if (PsoRootSigHashOf(rs, &h) && h == s_g[G_GAMEOBJ].hash &&
            !InterlockedCompareExchangePointer((void* volatile*)&s_g[G_GAMEOBJ].obj, rs, NULL))
        {
            rs->AddRef();   // kept: the tests use it later
            s_log("KEYLOG: the game's own object for root signature %016llX is %p (request %ld, thread %lu)", (unsigned long long)h, rs, n, GetCurrentThreadId());
            Probe("on the game's thread, right after its first request with that root signature");
            ProbeOwn("right after the game's first request with that root signature");
        }
    }
    static const struct { LONG n; const char* t; } AT[] = {
        { 1, "before the game's 1st pipeline" }, { 20, "before its 20th pipeline" }, { 300, "before its 300th pipeline" },
        { 2000, "before its 2,000th pipeline" }, { 5000, "before its 5,000th pipeline" }, { 20000, "before its 20,000th pipeline" } };
    for (auto& a : AT) if (n == a.n)
    {
        char w[96]; _snprintf_s(w, sizeof(w), _TRUNCATE, "on the game's thread, %s", a.t);
        Probe(w); ProbeOwn(a.t);
        BcSummary(a.t);
        SaltSummary(a.t);
    }
}
// ---------------------------------------------------------------------------
// 5. salt test: the game's exact request against Glidepath's rebuild of it (the preload's and the warm-up's form).
// Both get the same brand-new root signature (the game's own plus one unused root constant in a register space
// picked per launch), so the first of the two is compiled cold; the second is quick only if the driver files it
// under the same key. Runs on the game's thread, right before its own call. A = the game's stream byte for byte
// (only the root signature pointer swapped), B = the stream Glidepath builds from the recorded key.
// ---------------------------------------------------------------------------
#include <map>
#include <d3dcommon.h>
typedef HRESULT (STDMETHODCALLTYPE* PFN_CPS)(ID3D12Device*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CRS)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
HRESULT PsoRebuildWithRoot(const D3D12_PIPELINE_STATE_STREAM_DESC* game, ID3D12RootSignature* rs, std::string* built,
                           int* shadersFromGame, ID3D12PipelineState** out, const char** why);
PFN_CPS PsoOrigCPS();
PFN_CRS PsoOrigCRS();
ID3D12Device* PsoMainDevice();
int PsoStreamWalk(const D3D12_PIPELINE_STATE_STREAM_DESC* d, UINT* type, size_t* off, size_t* size, int* kind, int max);
bool PsoRootSigBytes(UINT64 h, std::vector<BYTE>& out);

static const LONG SALT_FROM = 5, SALT_GFX = 30, SALT_CS = 12, SALT_EARLY_GFX = 10, SALT_EARLY_CS = 6, SALT_EVERY = 250;
static volatile LONG s_saltG, s_saltC, s_sSame, s_sDiff, s_sUnclear, s_sFail, s_sDumped, s_sSummary;
static volatile LONG s_streams, s_cachedBlob, s_cachedEmpty;
static SRWLOCK s_saltLock = SRWLOCK_INIT;
static std::unordered_map<UINT64, ID3D12RootSignature*> s_salted;
static std::map<std::string, LONG> s_sigs;   // subobject type lists of the game's streams
static UINT s_saltSpace = 0;

static ID3D12RootSignature* SaltedRoot(ID3D12Device* d, UINT64 h, UINT space, const char** why)
{
    UINT64 mk2 = h ^ ((UINT64)space << 40);
    AcquireSRWLockExclusive(&s_saltLock);
    auto it = s_salted.find(mk2);
    ID3D12RootSignature* rs = it != s_salted.end() ? it->second : NULL;
    ReleaseSRWLockExclusive(&s_saltLock);
    if (it != s_salted.end()) { if (!rs) *why = "salted root signature failed before"; return rs; }
    std::vector<BYTE> blob;
    HMODULE m = GetModuleHandleW(L"d3d12.dll");
    auto mk = m ? (PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER)GetProcAddress(m, "D3D12CreateVersionedRootSignatureDeserializer") : NULL;
    auto ser = m ? (PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE)GetProcAddress(m, "D3D12SerializeVersionedRootSignature") : NULL;
    ID3D12VersionedRootSignatureDeserializer* ds = NULL; ID3DBlob* out = NULL; ID3DBlob* err = NULL;
    if (!PsoRootSigBytes(h, blob)) *why = "root signature bytes not known";
    else if (!mk || !ser || !PsoOrigCRS()) *why = "d3d12 functions";
    else if (FAILED(mk(blob.data(), blob.size(), IID_PPV_ARGS(&ds)))) *why = "root signature not readable";
    else
    {
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vd = NULL;
        D3D12_ROOT_PARAMETER1 c = {}; c.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        c.Constants.ShaderRegister = 0; c.Constants.RegisterSpace = space; c.Constants.Num32BitValues = 1;
        c.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        std::vector<D3D12_ROOT_PARAMETER1> ps;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC nd = {};
        if (SUCCEEDED(ds->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &vd)) && vd)
        {
            nd = *vd; ps.assign(vd->Desc_1_1.pParameters, vd->Desc_1_1.pParameters + vd->Desc_1_1.NumParameters); ps.push_back(c);
            nd.Desc_1_1.NumParameters = (UINT)ps.size(); nd.Desc_1_1.pParameters = ps.data();
        }
        else if (SUCCEEDED(ds->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_2, &vd)) && vd)
        {
            nd = *vd; ps.assign(vd->Desc_1_2.pParameters, vd->Desc_1_2.pParameters + vd->Desc_1_2.NumParameters); ps.push_back(c);
            nd.Desc_1_2.NumParameters = (UINT)ps.size(); nd.Desc_1_2.pParameters = ps.data();
        }
        if (!vd) *why = "root signature version";
        else if (FAILED(ser(&nd, &out, &err)) || !out) *why = "salted root signature too big or invalid";
        else if (FAILED(PsoOrigCRS()(d, 0, out->GetBufferPointer(), out->GetBufferSize(), IID_PPV_ARGS(&rs)))) { rs = NULL; *why = "salted root signature refused"; }
    }
    if (out) out->Release(); if (err) err->Release(); if (ds) ds->Release();
    AcquireSRWLockExclusive(&s_saltLock); s_salted[mk2] = rs; ReleaseSRWLockExclusive(&s_saltLock);
    return rs;
}

static void HexOf(const BYTE* b, size_t n, char* out, size_t cap)
{
    size_t o = 0; out[0] = 0;
    for (size_t i = 0; i < n && o + 4 < cap; ++i) o += _snprintf_s(out + o, cap - o, _TRUNCATE, "%02X%s", b[i], i % 8 == 7 ? " " : "");
}

static void SaltSummary(const char* why)
{
    s_log("KEYLOG: SALT %s | tested %ld (graphics %ld, compute %ld) | SAME key %ld | DIFFERENT key %ld | unclear %ld | could not test %ld",
          why, s_sSame + s_sDiff + s_sUnclear, min(s_saltG, SALT_GFX), min(s_saltC, SALT_CS), s_sSame, s_sDiff, s_sUnclear, s_sFail);
    s_log("KEYLOG: STREAMS the game sent %ld | with a cached driver blob %ld | with an empty cached-blob entry %ld", s_streams, s_cachedBlob, s_cachedEmpty);
    std::vector<std::pair<LONG, std::string>> v;
    AcquireSRWLockShared(&s_saltLock);
    for (auto& e : s_sigs) v.push_back({ e.second, e.first });
    ReleaseSRWLockShared(&s_saltLock);
    std::sort(v.begin(), v.end(), [](const std::pair<LONG, std::string>& a, const std::pair<LONG, std::string>& b) { return a.first > b.first; });
    for (size_t i = 0; i < v.size() && i < 8; ++i) s_log("KEYLOG: STREAMS   %ld with subobjects %s", v[i].first, v[i].second.c_str());
}

static void SaltTest(ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, LONG n)
{
    UINT ty[64]; size_t off[64], sz[64]; int kd[64];
    int ns = PsoStreamWalk(desc, ty, off, sz, kd, 64);
    if (ns <= 0) return;
    const BYTE* sb = (const BYTE*)desc->pPipelineStateSubobjectStream;
    bool gfx = false; int rsAt = -1;
    char sig[200] = ""; size_t so = 0;
    for (int i = 0; i < ns; ++i)
    {
        if (ty[i] == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS || ty[i] == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) gfx = true;
        if (kd[i] == 1) rsAt = i;
        if (kd[i] == 3)
        {
            const D3D12_CACHED_PIPELINE_STATE* c = (const D3D12_CACHED_PIPELINE_STATE*)(sb + off[i]);
            InterlockedIncrement(c->pCachedBlob && c->CachedBlobSizeInBytes ? &s_cachedBlob : &s_cachedEmpty);
        }
        so += _snprintf_s(sig + so, sizeof(sig) - so, _TRUNCATE, "%s%u", i ? "," : "", ty[i]);
    }
    InterlockedIncrement(&s_streams);
    AcquireSRWLockExclusive(&s_saltLock); ++s_sigs[sig]; ReleaseSRWLockExclusive(&s_saltLock);

    if (n < SALT_FROM || d != PsoMainDevice() || rsAt < 0 || !PsoOrigCPS()) return;
    // the first few of each kind, then one request in every SALT_EVERY through the session
    if ((gfx ? s_saltG >= SALT_EARLY_GFX : s_saltC >= SALT_EARLY_CS) && n % SALT_EVERY) return;
    LONG k = InterlockedIncrement(gfx ? &s_saltG : &s_saltC);
    if (k > (gfx ? SALT_GFX : SALT_CS)) return;
    const char* why = "";
    UINT64 h = 0;
    ID3D12RootSignature* grs = *(ID3D12RootSignature* const*)(sb + off[rsAt]);
    ID3D12RootSignature* srs = NULL;
    if (!PsoRootSigHashOf(grs, &h)) why = "root signature not known to Glidepath";
    else srs = SaltedRoot(d, h, s_saltSpace, &why);
    // negative control for the dry run only (environment variable GP_SALT_NEG): B gets a different salt, so its key must differ
    static const bool neg = GetEnvironmentVariableA("GP_SALT_NEG", NULL, 0) > 0;
    ID3D12RootSignature* srsB = srs && neg ? SaltedRoot(d, h, s_saltSpace + 1, &why) : srs;
    if (!srsB) srs = NULL;
    if (!srs) { InterlockedIncrement(&s_sFail); s_log("KEYLOG: SALT %s #%ld (request %ld): could not test - %s", gfx ? "graphics" : "compute", k, n, why); return; }

    std::vector<BYTE> a(desc->SizeInBytes);
    memcpy(a.data(), sb, a.size());
    *(ID3D12RootSignature**)(a.data() + off[rsAt]) = srs;
    D3D12_PIPELINE_STATE_STREAM_DESC ad = { a.size(), a.data() };
    std::string bs; int fromGame = 0;
    double ms[2] = {}; HRESULT hr[2] = {};
    bool aFirst = (k % 2) == 1;
    for (int step = 0; step < 2; ++step)
    {
        bool doA = (step == 0) == aFirst;
        ID3D12PipelineState* p = NULL; LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
        HRESULT r = doA ? PsoOrigCPS()(d, &ad, IID_PPV_ARGS(&p)) : PsoRebuildWithRoot(desc, srsB, &bs, &fromGame, &p, &why);
        double t = MsSince(t0);
        if (p) p->Release();
        ms[doA ? 0 : 1] = t; hr[doA ? 0 : 1] = r;
    }
    double first = aFirst ? ms[0] : ms[1], second = aFirst ? ms[1] : ms[0];
    const char* verdict;
    if (FAILED(hr[0]) || FAILED(hr[1])) { verdict = "could not test (a build failed)"; InterlockedIncrement(&s_sFail); }
    else if (first < 8.0) { verdict = "unclear (the first build was already quick)"; InterlockedIncrement(&s_sUnclear); }
    else if (second <= max(3.0, first * 0.15)) { verdict = "SAME key"; InterlockedIncrement(&s_sSame); }
    else if (second >= first * 0.5) { verdict = "DIFFERENT key"; InterlockedIncrement(&s_sDiff); }
    else { verdict = "unclear"; InterlockedIncrement(&s_sUnclear); }
    s_log("KEYLOG: SALT %s #%ld (request %ld, thread %lu, %s first): A the game's exact request %.1f ms (0x%08lX) | B Glidepath's rebuild %.1f ms (0x%08lX%s%s) -> %s | A %zu bytes, B %zu bytes | subobjects %s%s",
          gfx ? "graphics" : "compute", k, n, GetCurrentThreadId(), aFirst ? "A" : "B", ms[0], (unsigned long)hr[0], ms[1], (unsigned long)hr[1],
          FAILED(hr[1]) ? " - " : "", FAILED(hr[1]) ? why : "", verdict, a.size(), bs.size(), sig,
          fromGame ? " | B used the game's shader bytes (not in the recording)" : "");
    if (strncmp(verdict, "SAME", 4) && InterlockedIncrement(&s_sDumped) <= 4 && !bs.empty())
    {
        // the two streams side by side, subobject by subobject (pointers differ by nature; values should not)
        D3D12_PIPELINE_STATE_STREAM_DESC bd = { bs.size(), (void*)bs.data() };
        UINT tb[64]; size_t ob[64], zb[64]; int kb[64];
        int nb = PsoStreamWalk(&bd, tb, ob, zb, kb, 64);
        for (int i = 0; i < ns || i < nb; ++i)
        {
            char ha[700] = "-", hb[700] = "-";
            if (i < ns) HexOf((const BYTE*)a.data() + off[i], sz[i], ha, sizeof(ha));
            if (i < nb) HexOf((const BYTE*)bs.data() + ob[i], zb[i], hb, sizeof(hb));
            bool same = i < ns && i < nb && ty[i] == tb[i] && !strcmp(ha, hb);
            s_log("KEYLOG: SALT   #%ld subobject %d: A type %d | B type %d%s | A %s | B %s", k, i, i < ns ? (int)ty[i] : -1, i < nb ? (int)tb[i] : -1,
                  same ? " (same bytes)" : (i < ns && kd[i] == 2) || (i < nb && kb[i] == 2) ? " (shader: pointers differ, bytes checked by BYTES)" : "", ha, hb);
        }
    }
    if ((s_saltG >= SALT_GFX && s_saltC >= SALT_CS) && !InterlockedExchange(&s_sSummary, 1)) SaltSummary("done");
}

// ---------------------------------------------------------------------------
// 6. real-call test, on pipelines new to this PC (a shader not in the recording, so no cache entry of any kind yet):
// R = the game's own call (timed around PsoCreateStream), A0 = Glidepath sending the identical stream (the game's
// own root signature object) through the same driver function, B0 = Glidepath's rebuild from the recorded key
// (its root signature object for the same blob). Odd tests: A0, R, B0; even tests: R, A0, B0. The first is
// compiled cold; a later one that is quick shares the first one's driver key.
// ---------------------------------------------------------------------------
bool PsoTakeWentToDriver();
ID3D12RootSignature* PsoRootSigObject(UINT64 h);
static const LONG REAL_MAX = 24;
static volatile LONG s_realN, s_realLogged;
static std::unordered_map<std::string, int> s_realSeenSh;   // new digests already used by a real-call test
struct RealCall { bool on; LONG k; double a0, r; HRESULT ha0; const D3D12_PIPELINE_STATE_STREAM_DESC* desc; std::vector<BYTE> copy; ID3D12Device* d; LARGE_INTEGER t; };
static thread_local RealCall t_real;

static double BuildCopy(ID3D12Device* d, std::vector<BYTE>& copy, HRESULT* hr)
{
    D3D12_PIPELINE_STATE_STREAM_DESC cd = { copy.size(), copy.data() };
    ID3D12PipelineState* p = NULL; LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
    *hr = PsoOrigCPS()(d, &cd, IID_PPV_ARGS(&p));
    double ms = MsSince(t0); if (p) p->Release(); return ms;
}

static void RealBefore(ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc)
{
    t_real.on = false;
    if (s_realN >= REAL_MAX || d != PsoMainDevice() || !PsoOrigCPS() || s_recSh.empty()) return;
    D3D12_SHADER_BYTECODE sh[8]; int n = PsoStreamShaders(desc, sh, 8);
    bool fresh = false; std::string firstNew;
    for (int i = 0; i < n; ++i)
    {
        if (!sh[i].pShaderBytecode || !sh[i].BytecodeLength) continue;
        char dg[16]; PsoShaderDigest(sh[i].pShaderBytecode, sh[i].BytecodeLength, dg);
        std::string k(dg, 16);
        if (s_recSh.find(k) == s_recSh.end()) { fresh = true; if (firstNew.empty()) firstNew = k; }
    }
    if (!fresh) return;
    AcquireSRWLockExclusive(&s_saltLock);
    bool used = !s_realSeenSh.emplace(firstNew, 1).second;   // one test per new shader: a second pipeline with it may share parts
    ReleaseSRWLockExclusive(&s_saltLock);
    if (used) return;
    LONG k = InterlockedIncrement(&s_realN);
    if (k > REAL_MAX) return;
    t_real.on = true; t_real.k = k; t_real.desc = desc; t_real.d = d; t_real.a0 = -1; t_real.ha0 = S_OK;
    t_real.copy.assign((const BYTE*)desc->pPipelineStateSubobjectStream, (const BYTE*)desc->pPipelineStateSubobjectStream + desc->SizeInBytes);
    if (k % 2) t_real.a0 = BuildCopy(d, t_real.copy, &t_real.ha0);
    PsoTakeWentToDriver();
    QueryPerformanceCounter(&t_real.t);
}

void KeyProbeStreamDone(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, HRESULT hrReal)
{
    if (!t_real.on || t_real.desc != desc) return;
    t_real.on = false;
    double r = MsSince(t_real.t);
    bool drv = PsoTakeWentToDriver();
    if (t_real.k % 2 == 0) t_real.a0 = BuildCopy(t_real.d, t_real.copy, &t_real.ha0);
    // B0: the recorded form, root signature by its recorded blob
    UINT ty[64]; size_t off[64], sz[64]; int kd[64];
    int ns = PsoStreamWalk(desc, ty, off, sz, kd, 64);
    ID3D12RootSignature* grs = NULL; for (int i = 0; i < ns; ++i) if (kd[i] == 1) grs = *(ID3D12RootSignature* const*)((const BYTE*)desc->pPipelineStateSubobjectStream + off[i]);
    UINT64 h = 0; ID3D12RootSignature* ours = grs && PsoRootSigHashOf(grs, &h) ? PsoRootSigObject(h) : NULL;
    std::string bs; int fromGame = 0; const char* why = ""; HRESULT hb = E_FAIL; double b = -1;
    {
        ID3D12PipelineState* p = NULL; LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
        hb = PsoRebuildWithRoot(desc, NULL, &bs, &fromGame, &p, &why);
        b = MsSince(t0); if (p) p->Release();
    }
    const bool odd = t_real.k % 2 == 1;
    double first = odd ? t_real.a0 : r;
    auto v = [&](double x) { return first < 8.0 ? "?" : x <= max(3.0, first * 0.15) ? "same key as the first" : x >= first * 0.5 ? "DIFFERENT key" : "?"; };
    s_log("KEYLOG: REAL #%ld (thread %lu, %s): %s | the game's own call R %.1f ms%s (0x%08lX) -> %s | A0 Glidepath sending the identical stream %.1f ms (0x%08lX) -> %s | B0 Glidepath's rebuild from the recording %.1f ms (0x%08lX%s%s) -> %s | root signature: game %p, Glidepath's for the same blob %p (%s)%s",
          t_real.k, GetCurrentThreadId(), odd ? "order A0, R, B0" : "order R, A0, B0",
          odd ? "A0 first" : "R first",
          r, drv ? "" : " (NOT passed to the driver: served or stood in - this test does not count)", (unsigned long)hrReal, odd ? "-" : first < 8.0 ? "first build already quick: not new after all" : "first, cold",
          t_real.a0, (unsigned long)t_real.ha0, odd ? (first < 8.0 ? "first build already quick: not new after all" : "first, cold") : v(t_real.a0),
          b, (unsigned long)hb, FAILED(hb) ? " - " : "", FAILED(hb) ? why : "", v(b),
          grs, ours, grs == ours ? "the same object" : "DIFFERENT objects", fromGame ? " | B0 used the game's shader bytes" : "");
    if (odd) s_log("KEYLOG: REAL   #%ld: R after A0 -> %s", t_real.k, v(r));
    t_real.copy.clear(); t_real.copy.shrink_to_fit();
}

void KeyProbeStream(ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc)
{
    if (!s_on || !desc) return;
    KeyProbeRequest(d, desc->pPipelineStateSubobjectStream, desc->SizeInBytes, PsoStreamRootSig(desc));
    KeyProbeStreamShaders(desc);
    SaltTest(d, desc, s_asked);
    RealBefore(d, desc);
}

// ---------------------------------------------------------------------------
void KeyProbeInit(const char* ini, const char* dir, PFN_Log log)
{
    if (!GetPrivateProfileIntA("Diagnostics", "CacheKeyLog", 0, ini)) return;
    s_log = log; QueryPerformanceFrequency(&s_freq);
    bool have = LoadShaders(dir);
    strcpy_s(s_bcDir, sizeof(s_bcDir), dir); MapRecording(dir);
    s_saltSpace = 0x1000 + (UINT)((GetTickCount64() ^ GetCurrentProcessId()) % 0x6000);
    bool already = GetModuleHandleW(L"nvapi64.dll") != NULL, hooked = false;
    HMODULE nv = LoadLibraryExW(L"nvapi64.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);   // kept: the game loads the same one
    void* qi = nv ? (void*)GetProcAddress(nv, "nvapi_QueryInterface") : NULL;
    if (qi) hooked = MH_CreateHook(qi, (void*)h_QI, (void**)&o_QI) == MH_OK && MH_EnableHook(qi) == MH_OK;
    s_on = true;
    log("KEYLOG: on ([Diagnostics] CacheKeyLog) | NVAPI %s | %d test shaders in %d groups%s",
        !nv ? "not on this PC" : !hooked ? "NOT watched (hook failed)" : already ? "watched (it was loaded before Glidepath: earlier calls are missing)" : "watched from its first call",
        s_nSh, s_ng, have ? "" : " - no glidepath_keyprobe.bin (or an old one): no test shaders");
    log("KEYLOG: real-call test: up to %ld pipelines new to this PC (a shader not in the recording)", REAL_MAX);
    log("KEYLOG: salt test: from the game's %ldth pipeline, up to %ld graphics + %ld compute (the first %ld + %ld, then one request in %ld), salt register space %u", SALT_FROM, SALT_GFX, SALT_CS, SALT_EARLY_GFX, SALT_EARLY_CS, SALT_EVERY, s_saltSpace);
    log("KEYLOG: byte check: %zu recorded shaders to compare the game's against%s", s_recSh.size(), s_recSh.empty() ? " - no glidepath_pipelines.bin, check off" : "");
}
