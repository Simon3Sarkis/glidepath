// ============================================================================
//  shaderlib.cpp - GLIDEPATH 0.7.7: warm the GPU driver's shader cache from the
//  game's OWN Unreal Engine shader library, before the game's first launch.
// ----------------------------------------------------------------------------
//  glidepath-precompile.exe --library <game exe> [--done <file>] [--threads N]
//  (with --stage-exe <GameExe.exe> so the driver files it under the game's name)
//
//  1. Find the game's IoStore containers (.utoc/.ucas) under the game folder.
//  2. Decompress with the game's own Oodle: an oo2core DLL if the game ships one,
//     else the copy linked into the game exe, which is mapped as data + code
//     WITHOUT running anything of it (no entry point, no TLS callbacks, only
//     system / C runtime imports filled in).
//  3. Read the shader library (FIoStoreShaderCodeArchive) and its shader groups,
//     take each shader's DXIL container.
//  4. Build root signatures by Unreal's own rule from the shaders' bindings
//     (byte-identical to the game's in 48,454 of 48,488 Stalker 2 pipelines) and
//     pipelines with state made from the shaders' own signatures.
//     Pairs: vertex x pixel shaders of one shader map whose interfaces fit.
//
//  Nothing is written to disk except a list of 8-byte job hashes (--done).
//  Shader code, keys and game code never leave this process.
//
//  --rule-check <glidepath_pipelines.bin>: compare the rule with a recording.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <float.h>
#include <functional>
#include <memory>
#include <climits>
#include "nvext.h"

namespace shaderlib {

static double NowMs()
{
    static LARGE_INTEGER f = {}; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}
static std::string Narrow(const std::wstring& w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, NULL, 0, NULL, NULL);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, NULL, NULL);
    return s;
}
static UINT64 Fnv(const void* p, size_t n, UINT64 h = 0xcbf29ce484222325ull)
{
    const BYTE* b = (const BYTE*)p;
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 0x100000001b3ull; }
    return h;
}
static bool ReadAll(const std::wstring& path, std::vector<BYTE>& out)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {}; GetFileSizeEx(f, &sz);
    if (sz.QuadPart <= 0 || sz.QuadPart > (2ll << 30)) { CloseHandle(f); return false; }
    out.resize((size_t)sz.QuadPart);
    size_t got = 0;
    while (got < out.size())
    {
        DWORD n = 0, want = (DWORD)std::min<size_t>(out.size() - got, 64u << 20);
        if (!ReadFile(f, out.data() + got, want, &n, NULL) || !n) break;
        got += n;
    }
    CloseHandle(f);
    return got == out.size();
}

// ---------------------------------------------------------------------------
// Map the game exe without running it
// ---------------------------------------------------------------------------
struct Image { BYTE* base = NULL; SIZE_T size = 0; };
static UINT64 UnresolvedImport() { return 0; }
static bool SystemDll(const char* name)
{
    char l[64] = {}; size_t n = strlen(name); if (n >= sizeof(l)) return false;
    for (size_t i = 0; i < n; ++i) l[i] = (char)tolower((unsigned char)name[i]);
    static const char* ok[] = { "kernel32.dll", "kernelbase.dll", "ntdll.dll", "ucrtbase.dll", "vcruntime140.dll", "vcruntime140_1.dll",
        "msvcp140.dll", "api-ms-win-crt-", "api-ms-win-core-" };
    for (auto p : ok) if (!strncmp(l, p, strlen(p))) return true;
    return false;
}
static bool MapImage(const std::wstring& path, Image& img, std::string& why)
{
    std::vector<BYTE> file;
    if (!ReadAll(path, file)) { why = "cannot read the exe"; return false; }
    if (file.size() < 0x400 || *(const WORD*)file.data() != IMAGE_DOS_SIGNATURE) { why = "not an exe"; return false; }
    LONG lfa = ((const IMAGE_DOS_HEADER*)file.data())->e_lfanew;
    if (lfa <= 0 || (size_t)lfa + sizeof(IMAGE_NT_HEADERS64) > file.size()) { why = "bad PE header"; return false; }
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(file.data() + lfa);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
    { why = "not a 64-bit exe"; return false; }
    SIZE_T size = nt->OptionalHeader.SizeOfImage;
    BYTE* base = (BYTE*)VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!base) { why = "out of memory"; return false; }
    memcpy(base, file.data(), std::min<size_t>(nt->OptionalHeader.SizeOfHeaders, file.size()));
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    {
        const auto& s = sec[i];
        size_t n = std::min<size_t>(s.SizeOfRawData, s.Misc.VirtualSize ? s.Misc.VirtualSize : s.SizeOfRawData);
        if (!n) continue;
        if ((size_t)s.PointerToRawData + n > file.size() || (size_t)s.VirtualAddress + n > size) continue;
        memcpy(base + s.VirtualAddress, file.data() + s.PointerToRawData, n);
    }
    const IMAGE_NT_HEADERS64* mnt = (const IMAGE_NT_HEADERS64*)(base + lfa);
    // relocations
    const auto& rd = mnt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    INT64 delta = (INT64)(UINT_PTR)base - (INT64)mnt->OptionalHeader.ImageBase;
    for (DWORD o = 0; rd.VirtualAddress && o + 8 <= rd.Size; )
    {
        const IMAGE_BASE_RELOCATION* b = (const IMAGE_BASE_RELOCATION*)(base + rd.VirtualAddress + o);
        if (b->SizeOfBlock < 8 || o + b->SizeOfBlock > rd.Size) break;
        const WORD* e = (const WORD*)(b + 1);
        for (DWORD k = 0; k < (b->SizeOfBlock - 8) / 2; ++k)
        {
            DWORD at = b->VirtualAddress + (e[k] & 0xFFF);
            if ((e[k] >> 12) == IMAGE_REL_BASED_DIR64 && at + 8 <= size) *(INT64*)(base + at) += delta;
        }
        o += b->SizeOfBlock;
    }
    // imports: system / C runtime only; everything else points at a stub that returns 0
    const auto& id = mnt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (const IMAGE_IMPORT_DESCRIPTOR* d = (const IMAGE_IMPORT_DESCRIPTOR*)(base + id.VirtualAddress); id.VirtualAddress && d->Name; ++d)
    {
        const char* dll = (const char*)(base + d->Name);
        HMODULE h = SystemDll(dll) ? LoadLibraryA(dll) : NULL;
        UINT64* iat = (UINT64*)(base + d->FirstThunk);
        const UINT64* names = (const UINT64*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        for (size_t k = 0; names[k]; ++k)
        {
            FARPROC p = NULL;
            if (h) p = (names[k] >> 63) ? GetProcAddress(h, (LPCSTR)(UINT_PTR)(names[k] & 0xFFFF))
                                       : GetProcAddress(h, (const char*)(base + (names[k] & 0x7FFFFFFF) + 2));
            iat[k] = p ? (UINT64)(UINT_PTR)p : (UINT64)(UINT_PTR)&UnresolvedImport;
        }
    }
    DWORD old;
    VirtualProtect(base, size, PAGE_EXECUTE_READWRITE, &old);
    const auto& ed = mnt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (ed.VirtualAddress && ed.Size) RtlAddFunctionTable((PRUNTIME_FUNCTION)(base + ed.VirtualAddress), ed.Size / sizeof(RUNTIME_FUNCTION), (DWORD64)(UINT_PTR)base);
    FlushInstructionCache(GetCurrentProcess(), base, size);
    img.base = base; img.size = size;
    return true;
}
static const IMAGE_NT_HEADERS64* Nt(const Image& im) { return (const IMAGE_NT_HEADERS64*)(im.base + ((const IMAGE_DOS_HEADER*)im.base)->e_lfanew); }
// start of the function that holds rva (follows chained unwind info back to the primary entry)
static DWORD FuncStart(const Image& im, DWORD rva)
{
    const auto& ed = Nt(im)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    const RUNTIME_FUNCTION* rf = (const RUNTIME_FUNCTION*)(im.base + ed.VirtualAddress);
    size_t n = ed.Size / sizeof(RUNTIME_FUNCTION), lo = 0, hi = n;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (rf[m].EndAddress <= rva) lo = m + 1; else hi = m; }
    if (lo >= n || rf[lo].BeginAddress > rva) return 0;
    const RUNTIME_FUNCTION* f = &rf[lo];
    for (int guard = 0; guard < 32; ++guard)
    {
        const BYTE* u = im.base + (f->UnwindData & ~1u);
        if (!((u[0] >> 3) & UNW_FLAG_CHAININFO)) break;
        f = (const RUNTIME_FUNCTION*)(u + 4 + ((u[2] + 1) & ~1) * 2);
    }
    return f->BeginAddress;
}
static std::vector<DWORD> FunctionsUsingText(const Image& im, const char* text)
{
    std::vector<DWORD> out;
    size_t tl = strlen(text) + 1;
    std::vector<DWORD> strs;
    for (size_t i = 0; i + tl <= im.size; ++i)
        if (im.base[i] == (BYTE)text[0] && !memcmp(im.base + i, text, tl)) strs.push_back((DWORD)i);
    if (strs.empty()) return out;
    const IMAGE_NT_HEADERS64* nt = Nt(im);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s)
    {
        if (!(sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        DWORD a = sec[s].VirtualAddress, e = a + std::min<DWORD>(sec[s].Misc.VirtualSize, (DWORD)(im.size - a));
        for (DWORD i = a + 1; i + 4 <= e; ++i)
        {
            if ((im.base[i - 1] & 0xC7) != 0x05) continue;          // ModRM [rip+disp32]
            DWORD tgt = i + 4 + *(const INT32*)(im.base + i);
            for (DWORD sv : strs) if (tgt == sv)
            {
                DWORD f = FuncStart(im, i);
                if (f && std::find(out.begin(), out.end(), f) == out.end()) out.push_back(f);
            }
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Oodle
// ---------------------------------------------------------------------------
typedef INT64 (*OodleLZ_Decompress_t)(const void* comp, INT64 compLen, void* raw, INT64 rawLen, int fuzzSafe, int checkCrc, int verbosity,
    void* decBufBase, INT64 decBufSize, void* cb, void* cbData, void* decoderMemory, INT64 decoderMemorySize, int threadPhase);
static OodleLZ_Decompress_t s_oodle = NULL;
static thread_local std::vector<BYTE> t_decMem;
static INT64 CallOodleGuarded(OodleLZ_Decompress_t f, const void* c, INT64 cn, void* r, INT64 rn, void* mem, INT64 memn)
{
    __try { return f(c, cn, r, rn, 1, 0, 0, NULL, 0, NULL, NULL, mem, memn, 3); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static bool Oodle(const BYTE* c, size_t cn, BYTE* r, size_t rn)
{
    if (!s_oodle) return false;
    if (t_decMem.empty()) t_decMem.resize(8u << 20);
    return CallOodleGuarded(s_oodle, c, (INT64)cn, r, (INT64)rn, t_decMem.data(), (INT64)t_decMem.size()) == (INT64)rn;
}

// ---------------------------------------------------------------------------
// IoStore container (.utoc + .ucas)
// ---------------------------------------------------------------------------
struct Toc
{
    std::wstring base;           // path without extension
    std::string name;
    std::vector<BYTE> raw;
    UINT32 version = 0, hdrSize = 0, entries = 0, blockCount = 0, methodCount = 0, methodLen = 0, blockSize = 0, partitions = 1;
    UINT64 partitionSize = ~0ull;
    BYTE flags = 0;
    size_t idsAt = 0, offLenAt = 0, blocksAt = 0;
    std::vector<std::string> methods;   // index 0 = none
    std::vector<HANDLE> ucas;
    std::unordered_map<std::string, UINT32> shaderChunks;   // 12-byte chunk id -> entry (type 9)
    std::vector<UINT32> libraries;                          // entries of type 8
    ~Toc() { for (HANDLE h : ucas) if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    std::string Id(UINT32 i) const { return std::string((const char*)raw.data() + idsAt + 12 * i, 12); }
    BYTE Type(UINT32 i) const { return raw[idsAt + 12 * i + 11]; }
    void OffLen(UINT32 i, UINT64& off, UINT64& len) const
    {
        const BYTE* b = raw.data() + offLenAt + 10 * i; off = len = 0;
        for (int k = 0; k < 5; ++k) { off = (off << 8) | b[k]; len = (len << 8) | b[5 + k]; }
    }
};
static bool OpenToc(const std::wstring& utoc, Toc& t, std::string& why)
{
    if (!ReadAll(utoc, t.raw) || t.raw.size() < 144) { why = "unreadable"; return false; }
    const BYTE* d = t.raw.data();
    if (memcmp(d, "-==--==--==--==-", 16)) { why = "not an IoStore index"; return false; }
    t.version = d[16];
    t.hdrSize = *(const UINT32*)(d + 20); t.entries = *(const UINT32*)(d + 24); t.blockCount = *(const UINT32*)(d + 28);
    UINT32 blockEntrySize = *(const UINT32*)(d + 32);
    t.methodCount = *(const UINT32*)(d + 36); t.methodLen = *(const UINT32*)(d + 40); t.blockSize = *(const UINT32*)(d + 44);
    t.flags = d[80];
    if (t.version < 3 || blockEntrySize != 12 || !t.blockSize) { why = "index version " + std::to_string(t.version) + " not supported yet"; return false; }
    if (t.flags & 2) { why = "encrypted (needs the game's key; not done yet)"; return false; }
    if (t.version >= 4) { t.partitions = std::max<UINT32>(1, *(const UINT32*)(d + 52)); UINT64 ps = *(const UINT64*)(d + 88); if (ps) t.partitionSize = ps; }
    UINT32 seeds = t.version >= 5 ? *(const UINT32*)(d + 84) : 0, noHash = t.version >= 6 ? *(const UINT32*)(d + 96) : 0;
    size_t o = t.hdrSize;
    t.idsAt = o; o += 12ull * t.entries;
    t.offLenAt = o; o += 10ull * t.entries;
    o += 4ull * seeds + 4ull * noHash;
    t.blocksAt = o; o += 12ull * t.blockCount;
    if (o + (size_t)t.methodCount * t.methodLen > t.raw.size()) { why = "index too short"; return false; }
    t.methods.push_back("None");
    for (UINT32 m = 0; m < t.methodCount; ++m) t.methods.push_back(std::string((const char*)d + o + m * t.methodLen, strnlen((const char*)d + o + m * t.methodLen, t.methodLen)));
    for (UINT32 i = 0; i < t.entries; ++i)
    {
        BYTE ty = t.Type(i);
        if (ty == 8) t.libraries.push_back(i);
        else if (ty == 9) t.shaderChunks.emplace(t.Id(i), i);
    }
    t.base = utoc.substr(0, utoc.size() - 5);
    for (UINT32 p = 0; p < t.partitions; ++p)
    {
        std::wstring f = t.base + (p ? L"_s" + std::to_wstring(p) : L"") + L".ucas";
        t.ucas.push_back(CreateFileW(f.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, NULL));
    }
    if (t.ucas[0] == INVALID_HANDLE_VALUE) { why = "no .ucas"; return false; }
    size_t sl = t.base.find_last_of(L"\\/");
    t.name = Narrow(sl == std::wstring::npos ? t.base : t.base.substr(sl + 1));
    return true;
}
static bool ReadAt(HANDLE h, UINT64 off, void* dst, DWORD n)
{
    OVERLAPPED ov = {}; ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    return ReadFile(h, dst, n, &got, &ov) && got == n;
}
static bool ReadChunk(const Toc& t, UINT32 entry, std::vector<BYTE>& out, std::string& why)
{
    UINT64 off, len; t.OffLen(entry, off, len);
    if (!len) { out.clear(); return true; }
    UINT64 b0 = off / t.blockSize, b1 = (off + len - 1) / t.blockSize;
    if (b1 >= t.blockCount) { why = "block out of range"; return false; }
    std::vector<BYTE> all((size_t)((b1 - b0 + 1) * t.blockSize)), comp;
    size_t w = 0;
    for (UINT64 b = b0; b <= b1; ++b)
    {
        const BYTE* e = t.raw.data() + t.blocksAt + 12 * b;
        UINT64 boff = 0; for (int k = 4; k >= 0; --k) boff = (boff << 8) | e[k];
        UINT32 csz = e[5] | (e[6] << 8) | (e[7] << 16), usz = e[8] | (e[9] << 8) | (e[10] << 16); BYTE m = e[11];
        UINT32 part = (UINT32)(boff / t.partitionSize); UINT64 local = boff % t.partitionSize;
        if (part >= t.ucas.size() || t.ucas[part] == INVALID_HANDLE_VALUE) { why = "missing .ucas partition"; return false; }
        if (w + usz > all.size()) all.resize(w + usz);
        if (m == 0)
        {
            if (!ReadAt(t.ucas[part], local, all.data() + w, usz)) { why = "read failed"; return false; }
        }
        else
        {
            if (m >= t.methods.size() || _stricmp(t.methods[m].c_str(), "Oodle")) { why = "compression " + (m < t.methods.size() ? t.methods[m] : std::string("?")) + " not supported"; return false; }
            comp.resize(csz);
            if (!ReadAt(t.ucas[part], local, comp.data(), csz)) { why = "read failed"; return false; }
            if (!Oodle(comp.data(), csz, all.data() + w, usz)) { why = "Oodle failed"; return false; }
        }
        w += usz;
    }
    size_t start = (size_t)(off - b0 * t.blockSize);
    if (start + len > w) { why = "chunk past its blocks"; return false; }
    out.assign(all.begin() + start, all.begin() + start + (size_t)len);
    return true;
}

// ---------------------------------------------------------------------------
// Unreal shader library (FIoStoreShaderCodeArchive)
// ---------------------------------------------------------------------------
enum Freq { F_VS = 0, F_MS = 1, F_AS = 2, F_PS = 3, F_GS = 4, F_CS = 5, F_RT = 6 };
struct LibGroup { UINT32 io, n, usz, csz; };
struct Library
{
    UINT32 version = 0;
    std::vector<std::pair<UINT32, UINT32>> maps;     // shader index list offset, count
    std::vector<UINT64> sha64;                       // first 8 bytes of each shader's 20-byte FSHAHash
    std::vector<UINT64> entries;                     // per shader
    std::vector<std::string> groupIds;               // 12-byte chunk ids
    std::vector<LibGroup> groups;
    std::vector<UINT32> indices;
    UINT32 shaders = 0;
};
struct Rd
{
    const BYTE* p; size_t n, o = 0; bool bad = false;
    template <class T> T Get() { T v{}; if (o + sizeof(T) > n) { bad = true; return v; } memcpy(&v, p + o, sizeof(T)); o += sizeof(T); return v; }
    INT32 Count(size_t each) { INT32 c = Get<INT32>(); if (c < 0 || o + (size_t)c * each > n) { bad = true; return 0; } return c; }
};
static bool ParseLibrary(const std::vector<BYTE>& d, Library& L)
{
    Rd r{ d.data(), d.size() };
    L.version = r.Get<UINT32>();
    INT32 c = r.Count(20); r.o += 20ull * c;                 // shader map hashes
    c = r.Count(20); L.shaders = c;                          // shader hashes (20-byte FSHAHash)
    L.sha64.reserve(c > 0 ? c : 0);
    for (INT32 i = 0; i < c; ++i) { UINT64 h = 0; memcpy(&h, d.data() + r.o, 8); L.sha64.push_back(h); r.o += 20; }
    c = r.Count(12); for (INT32 i = 0; i < c; ++i) { L.groupIds.push_back(std::string((const char*)d.data() + r.o, 12)); r.o += 12; }
    c = r.Count(8); for (INT32 i = 0; i < c; ++i) { UINT32 a = r.Get<UINT32>(), b = r.Get<UINT32>(); L.maps.push_back({ a, b }); }
    c = r.Count(8); for (INT32 i = 0; i < c; ++i) L.entries.push_back(r.Get<UINT64>());
    c = r.Count(16); for (INT32 i = 0; i < c; ++i) { LibGroup g; g.io = r.Get<UINT32>(); g.n = r.Get<UINT32>(); g.usz = r.Get<UINT32>(); g.csz = r.Get<UINT32>(); L.groups.push_back(g); }
    c = r.Count(4); for (INT32 i = 0; i < c; ++i) L.indices.push_back(r.Get<UINT32>());
    if (r.bad || L.entries.size() != L.shaders || L.groups.size() != L.groupIds.size()) return false;
    for (auto& m : L.maps) if ((size_t)m.first + m.second > L.indices.size()) return false;
    for (auto& g : L.groups) if ((size_t)g.io + g.n > L.indices.size()) return false;
    return true;
}

// ---------------------------------------------------------------------------
// DXIL container parts
// ---------------------------------------------------------------------------
struct Bind { UINT type, space, lo, hi; };
static const BYTE* Part(const BYTE* p, size_t n, const char tag[4], UINT32& size)
{
    if (n < 32 || memcmp(p, "DXBC", 4)) return NULL;
    UINT32 cnt = *(const UINT32*)(p + 28);
    if (32 + 4ull * cnt > n) return NULL;
    for (UINT32 i = 0; i < cnt; ++i)
    {
        UINT32 off = *(const UINT32*)(p + 32 + 4 * i);
        if (off + 8ull > n || memcmp(p + off, tag, 4)) continue;
        size = *(const UINT32*)(p + off + 4);
        if (off + 8ull + size > n) return NULL;
        return p + off + 8;
    }
    return NULL;
}
static void Psv0(const BYTE* p, size_t n, std::vector<Bind>& out)
{
    UINT32 sz = 0; const BYTE* d = Part(p, n, "PSV0", sz);
    if (!d || sz < 4) return;
    UINT32 rti = *(const UINT32*)d; size_t q = 4 + (size_t)rti;
    if (q + 4 > sz) return;
    UINT32 rc = *(const UINT32*)(d + q); q += 4;
    if (!rc || q + 4 > sz) return;
    UINT32 es = *(const UINT32*)(d + q); q += 4;
    if (es < 16) return;
    for (UINT32 r = 0; r < rc && q + es <= sz; ++r, q += es)
    { const UINT32* f = (const UINT32*)(d + q); out.push_back({ f[0], f[1], f[2], f[3] }); }
}
struct SigEl { std::string name; UINT index, sysval, ctype, reg; BYTE mask; };
static void Sig(const BYTE* p, size_t n, const char tag[4], std::vector<SigEl>& out)
{
    UINT32 sz = 0; const BYTE* d = Part(p, n, tag, sz);
    if (!d || sz < 8) return;
    UINT32 cnt = *(const UINT32*)d, eo = *(const UINT32*)(d + 4);
    for (UINT32 e = 0; e < cnt && eo + 32ull * (e + 1) <= sz; ++e)
    {
        const BYTE* x = d + eo + 32 * e;
        UINT32 no = *(const UINT32*)(x + 4);
        SigEl el;
        if (no < sz) el.name.assign((const char*)d + no, strnlen((const char*)d + no, sz - no));
        el.index = *(const UINT32*)(x + 8); el.sysval = *(const UINT32*)(x + 12); el.ctype = *(const UINT32*)(x + 16);
        el.reg = *(const UINT32*)(x + 20); el.mask = x[24];
        out.push_back(el);
    }
}
// interface key set: (NAME upper, index, register, component type, component)
static std::vector<UINT64> SigKeys(const std::vector<SigEl>& v, bool skipSystem)
{
    std::vector<UINT64> k;
    for (auto& e : v)
    {
        if (skipSystem && (e.sysval == 7 || e.sysval == 9 || e.sysval == 10 || (e.sysval >= 11 && e.sysval < 64))) continue;   // made by the rasterizer, not the vertex shader
        std::string up = e.name; for (auto& ch : up) ch = (char)toupper((unsigned char)ch);
        UINT64 h = Fnv(up.data(), up.size()); h = Fnv(&e.index, 4, h); h = Fnv(&e.reg, 4, h); h = Fnv(&e.ctype, 4, h);   // uint / int / float must match too
        for (int c = 0; c < 4; ++c) if (e.mask & (1 << c)) k.push_back(Fnv(&c, 4, h));   // per component: a reader needs every component written
    }
    std::sort(k.begin(), k.end()); k.erase(std::unique(k.begin(), k.end()), k.end());
    return k;
}

// ---------------------------------------------------------------------------
// Unreal Engine 5 root signature rule (resource binding tier 3 layout)
// ---------------------------------------------------------------------------
static D3D12_STATIC_SAMPLER_DESC UeStatic(UINT reg, D3D12_FILTER f, D3D12_TEXTURE_ADDRESS_MODE a)
{
    D3D12_STATIC_SAMPLER_DESC s = {};
    s.Filter = f; s.AddressU = s.AddressV = s.AddressW = a; s.MipLODBias = 0; s.MaxAnisotropy = 1;
    s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER; s.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    s.MinLOD = 0; s.MaxLOD = FLT_MAX; s.ShaderRegister = reg; s.RegisterSpace = 1000; s.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    return s;
}
struct Stage { int freq; const BYTE* p; size_t n; };
static std::string RuleRootSignature(const std::vector<Stage>& stages)
{
    static const D3D12_STATIC_SAMPLER_DESC statics[6] = {
        UeStatic(0, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_WRAP),
        UeStatic(1, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP),
        UeStatic(2, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_WRAP),
        UeStatic(3, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP),
        UeStatic(4, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_WRAP),
        UeStatic(5, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP) };
    // parameter order of the engine: pixel, vertex, geometry, mesh, amplification, then compute (ALL)
    static const struct { int freq; D3D12_SHADER_VISIBILITY vis; } order[] = {
        { F_PS, D3D12_SHADER_VISIBILITY_PIXEL }, { F_VS, D3D12_SHADER_VISIBILITY_VERTEX }, { F_GS, D3D12_SHADER_VISIBILITY_GEOMETRY },
        { F_MS, D3D12_SHADER_VISIBILITY_MESH }, { F_AS, D3D12_SHADER_VISIBILITY_AMPLIFICATION }, { F_CS, D3D12_SHADER_VISIBILITY_ALL } };
    struct Use { int srv = 0, smp = 0, uav = 0, cb = 0; bool any() const { return srv || smp || uav || cb; } } use[6];
    bool has[6] = {}, rootConst = false, rootUav = false, bindless = false;
    for (auto& st : stages)
        for (int o = 0; o < 6; ++o) if (order[o].freq == st.freq)
        {
            has[o] = true;
            UINT32 fsz = 0; const BYTE* sfi = Part(st.p, st.n, "SFI0", fsz);
            if (sfi && fsz >= 8 && (*(const UINT64*)sfi & 0x6000000ull)) bindless = true;   // resource / sampler descriptor heap indexing (SM 6.6)
            std::vector<Bind> bs; Psv0(st.p, st.n, bs);
            for (auto& b : bs)
            {
                if (b.type == 2 && b.space == 3) { rootConst = true; continue; }
                if (b.space == 999 && b.type >= 6 && b.type <= 9) { rootUav = true; continue; }
                if (b.space != 0) continue;                       // 1000 = static samplers
                int top = b.hi == 0xFFFFFFFF ? (int)b.lo + 1 : (int)b.hi + 1;
                if (b.type == 1) use[o].smp = std::max(use[o].smp, top);
                else if (b.type == 2) use[o].cb = std::max(use[o].cb, top);
                else if (b.type >= 3 && b.type <= 5) use[o].srv = std::max(use[o].srv, top);
                else if (b.type >= 6 && b.type <= 9) use[o].uav = std::max(use[o].uav, top);
            }
        }
    D3D12_DESCRIPTOR_RANGE1 rg[32]; UINT nrg = 0;
    std::vector<D3D12_ROOT_PARAMETER1> ps;
    auto table = [&](D3D12_SHADER_VISIBILITY v, D3D12_DESCRIPTOR_RANGE_TYPE t, UINT n, UINT base, UINT flags) {
        if (nrg >= 32) return;
        rg[nrg] = { t, n, base, 0, (D3D12_DESCRIPTOR_RANGE_FLAGS)flags, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND };
        D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p.ShaderVisibility = v;
        p.DescriptorTable = { 1, &rg[nrg++] }; ps.push_back(p); };
    for (int o = 0; o < 6; ++o)
    {
        if (!has[o]) continue;
        const Use& u = use[o]; D3D12_SHADER_VISIBILITY v = order[o].vis;
        if (u.srv) table(v, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 64, 0, 5);
        if (u.cb > 16) table(v, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, (UINT)(u.cb - 16), 16, 4);
        if (u.smp) table(v, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 32, 0, 1);
        if (u.uav) table(v, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 16, 0, 3);
    }
    for (int o = 0; o < 6; ++o)
    {
        if (!has[o]) continue;
        for (int r = 0; r < std::min(use[o].cb, 16); ++r)
        {
            D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p.ShaderVisibility = order[o].vis;
            p.Descriptor = { (UINT)r, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC }; ps.push_back(p);
        }
    }
    if (rootConst) { D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; p.Constants = { 0, 3, 4 }; ps.push_back(p); }
    if (rootUav) { D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; p.Descriptor = { 0, 999, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE }; ps.push_back(p); }
    UINT flags = has[1] ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT : 0;
    if (!(has[1] && use[1].any())) flags |= D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS;
    if (!(has[0] && use[0].any())) flags |= D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS;
    if (!(has[2] && use[2].any())) flags |= D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;
    if (!(has[4] && use[4].any())) flags |= D3D12_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS;
    if (!(has[3] && use[3].any())) flags |= D3D12_ROOT_SIGNATURE_FLAG_DENY_MESH_SHADER_ROOT_ACCESS;
    if (bindless) flags |= D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd = {}; vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1 = { (UINT)ps.size(), ps.data(), 6, statics, (D3D12_ROOT_SIGNATURE_FLAGS)flags };
    ID3DBlob* blob = NULL; ID3DBlob* err = NULL;
    if (FAILED(D3D12SerializeVersionedRootSignature(&vd, &blob, &err)) || !blob) { if (err) err->Release(); return std::string(); }
    std::string out((const char*)blob->GetBufferPointer(), blob->GetBufferSize());
    blob->Release();
    return out;
}

// ---------------------------------------------------------------------------
// Pipelines made from the shaders alone
// ---------------------------------------------------------------------------
static DXGI_FORMAT VecFmt(UINT ctype, BYTE mask)
{
    int n = 1; for (int k = 0; k < 4; ++k) if (mask & (1 << k)) n = k + 1;
    static const DXGI_FORMAT f[3][4] = {
        { DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32A32_UINT },
        { DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32B32_SINT, DXGI_FORMAT_R32G32B32A32_SINT },
        { DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT } };
    return f[ctype == 1 ? 0 : ctype == 2 ? 1 : 2][n - 1];
}
struct Shader { std::vector<BYTE> code; int freq = -1; int rawKind = -1; UINT64 sha64 = 0; };
// shader kind from the DXIL program header (the engine's own numbering changes between versions)
// raw DXIL program kind (0 PS, 1 VS, 2 GS, 3 HS, 4 DS, 5 CS, 6 library = ray tracing, 13 MS, 14 AS); -1 = no DXIL part
static int DxilRawKind(const BYTE* p, size_t n)
{
    UINT32 sz = 0; const BYTE* d = Part(p, n, "DXIL", sz);
    if (!d || sz < 4) return -1;
    return (int)(*(const UINT32*)d >> 16);
}
static int DxilKind(const BYTE* p, size_t n)
{
    UINT32 sz = 0; const BYTE* d = Part(p, n, "DXIL", sz);
    if (!d || sz < 4) return -1;
    switch (*(const UINT32*)d >> 16) { case 0: return F_PS; case 1: return F_VS; case 2: return F_GS; case 5: return F_CS; case 6: return F_RT; case 13: return F_MS; case 14: return F_AS; default: return -1; }
}
static bool IsSm5Dxbc(const BYTE* p, size_t n)
{
    UINT32 sz = 0;
    return Part(p, n, "SHEX", sz) != NULL || Part(p, n, "SHDR", sz) != NULL;
}
// wave size the shader was written for (SM 6.6 [WaveSize]); 0 = any. PSV0 runtime info: stage union (16 bytes), then min / max lanes
static void WaveLanes(const Shader& s, UINT32& lo, UINT32& hi)
{
    lo = 0; hi = 0;
    UINT32 sz = 0; const BYTE* d = Part(s.code.data(), s.code.size(), "PSV0", sz);
    if (!d || sz < 4) return;
    UINT32 rti = *(const UINT32*)d;
    if (rti < 24 || 4ull + 24 > sz) return;
    lo = *(const UINT32*)(d + 4 + 16); hi = *(const UINT32*)(d + 4 + 20);
}
struct Job { const Shader* a; const Shader* b; const Shader* amp; UINT64 hash; bool wasDone; bool borrowed = false; };
static bool pairedKind(const Job& j) { return !j.borrowed; }   // compute/RT: a only; graphics/mesh: a = VS/MS, b = PS, amp = optional AS
struct Ctx
{
    ID3D12Device2* dev = NULL;
    ID3D12Device5* dev5 = NULL;
    std::mutex rsLock;
    std::unordered_map<std::string, ID3D12RootSignature*> rs;
    std::atomic<size_t> built{ 0 }, failed{ 0 }, rsFailed{ 0 };
};
static ID3D12RootSignature* RootSigFromBlob(Ctx& c, const std::string& blob)
{
    if (blob.empty()) return NULL;
    { std::lock_guard<std::mutex> g(c.rsLock); auto it = c.rs.find(blob); if (it != c.rs.end()) return it->second; }
    ID3D12RootSignature* r = NULL;
    if (FAILED(c.dev->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&r)))) r = NULL;
    std::lock_guard<std::mutex> g(c.rsLock);
    auto ins = c.rs.emplace(blob, r);
    if (!ins.second && r) { r->Release(); r = ins.first->second; }
    return r;
}
static ID3D12RootSignature* RootSig(Ctx& c, const std::vector<Stage>& st)
{
    return RootSigFromBlob(c, RuleRootSignature(st));
}

template <class T> struct alignas(void*) StreamSub { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; T inner; };

static HRESULT BuildMeshPso(Ctx& c, ID3D12RootSignature* rs, const Shader* amp, const Shader* ms, const Shader* ps)
{
    struct alignas(void*) MeshStream
    {
        StreamSub<ID3D12RootSignature*> rs;
        StreamSub<D3D12_SHADER_BYTECODE> as;
        StreamSub<D3D12_SHADER_BYTECODE> ms;
        StreamSub<D3D12_SHADER_BYTECODE> ps;
        StreamSub<D3D12_RT_FORMAT_ARRAY> rtv;
        StreamSub<DXGI_FORMAT> dsv;
        StreamSub<D3D12_DEPTH_STENCIL_DESC> ds;
        StreamSub<D3D12_RASTERIZER_DESC> rast;
        StreamSub<D3D12_BLEND_DESC> blend;
        StreamSub<UINT> mask;
        StreamSub<DXGI_SAMPLE_DESC> samp;
    } s = {};
    s.rs = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs };
    s.as = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, amp ? D3D12_SHADER_BYTECODE{ amp->code.data(), amp->code.size() } : D3D12_SHADER_BYTECODE{} };
    s.ms = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, { ms->code.data(), ms->code.size() } };
    s.ps = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, ps ? D3D12_SHADER_BYTECODE{ ps->code.data(), ps->code.size() } : D3D12_SHADER_BYTECODE{} };
    s.rtv.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
    if (ps)
    {
        std::vector<SigEl> outs; Sig(ps->code.data(), ps->code.size(), "OSG1", outs);
        UINT nrt = 0;
        for (auto& e : outs) if (e.sysval == 64 && e.reg < 8)
        {
            nrt = std::max(nrt, e.reg + 1);
            s.rtv.inner.RTFormats[e.reg] = e.ctype == 1 ? DXGI_FORMAT_R32G32B32A32_UINT : e.ctype == 2 ? DXGI_FORMAT_R32G32B32A32_SINT : DXGI_FORMAT_R16G16B16A16_FLOAT;
        }
        for (UINT k = 0; k < nrt; ++k) if (s.rtv.inner.RTFormats[k] == DXGI_FORMAT_UNKNOWN) s.rtv.inner.RTFormats[k] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        s.rtv.inner.NumRenderTargets = nrt;
    }
    s.dsv = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT };
    s.ds.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL;
    s.ds.inner.DepthEnable = TRUE; s.ds.inner.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL; s.ds.inner.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    s.rast.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER;
    s.rast.inner.FillMode = D3D12_FILL_MODE_SOLID; s.rast.inner.CullMode = D3D12_CULL_MODE_BACK; s.rast.inner.DepthClipEnable = TRUE;
    s.blend.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND;
    for (int k = 0; k < 8; ++k) s.blend.inner.RenderTarget[k].RenderTargetWriteMask = 0xF;
    s.mask = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, 0xFFFFFFFFu };
    s.samp = { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, { 1, 0 } };
    D3D12_PIPELINE_STATE_STREAM_DESC sd = { sizeof(s), &s };
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = c.dev->CreatePipelineState(&sd, IID_PPV_ARGS(&pso));
    if (pso) pso->Release();
    return hr;
}

// ---------------------------------------------------------------------------
// Unreal Engine 5 DXR Ray Tracing library -> D3D12_STATE_OBJECT_TYPE_COLLECTION
// ---------------------------------------------------------------------------
// shader hash -> job hash parts
static UINT64 CodeHash(const std::vector<BYTE>& c) { static const BYTE z[16] = {}; return (c.size() >= 20 && memcmp(c.data() + 4, z, 16)) ? *(const UINT64*)(c.data() + 4) ^ *(const UINT64*)(c.data() + 12) : Fnv(c.data(), c.size()); }

static UINT32 RdU32(const BYTE* p) { UINT32 v; memcpy(&v, p, 4); return v; }
struct RtFunc { std::wstring rawName, exportName; UINT32 kind = 0, payload = 0, attr = 0; };
struct RtSpaceUse { int srv = 0, uav = 0, cb = 0, smp = 0; bool srvUnb = false, uavUnb = false, smpUnb = false; };

static HRESULT BuildRtCollection(Ctx& c, const Shader& s, const NvExt& nv)
{
    if (!c.dev5) return E_NOINTERFACE;
    UINT32 rdatSz = 0; const BYTE* d = Part(s.code.data(), s.code.size(), "RDAT", rdatSz);
    if (!d || rdatSz < 8) return E_FAIL;
    UINT32 parts = RdU32(d + 4);
    if (parts > 64 || 8 + (size_t)parts * 4 > rdatSz) return E_FAIL;
    const BYTE *str = NULL, *res = NULL, *fn = NULL;
    size_t strN = 0, resN = 0, fnN = 0;
    for (UINT32 i = 0; i < parts; ++i)
    {
        size_t o = RdU32(d + 8 + i * 4);
        if (o > rdatSz || rdatSz - o < 8) return E_FAIL;
        UINT32 ty = RdU32(d + o), sz = RdU32(d + o + 4);
        if (sz > rdatSz - o - 8) return E_FAIL;
        if (ty == 1) { str = d + o + 8; strN = sz; }
        else if (ty == 3) { res = d + o + 8; resN = sz; }
        else if (ty == 4) { fn = d + o + 8; fnN = sz; }
    }
    if (!str || !fn || fnN < 8) return E_FAIL;
    size_t fnCnt = RdU32(fn), fnStride = RdU32(fn + 4);
    if (!fnCnt || fnStride < 28 || fnCnt > (fnN - 8) / fnStride) return E_FAIL;

    bool bindless = false;
    UINT32 fsz = 0; const BYTE* sfi = Part(s.code.data(), s.code.size(), "SFI0", fsz);
    if (sfi && fsz >= 8 && (*(const UINT64*)sfi & 0x6000000ull)) bindless = true;

    std::vector<RtFunc> funcs;
    UINT32 maxPayload = 64, maxAttr = 8;
    bool hasRayGen = false, hasNonRayGen = false;
    UINT64 id64 = s.sha64 ? s.sha64 : CodeHash(s.code);
    for (size_t i = 0; i < fnCnt; ++i)
    {
        const BYTE* r = fn + 8 + i * fnStride;
        UINT32 mOff = RdU32(r), uOff = RdU32(r + 4), kind = RdU32(r + 16);
        if (kind < 7 || kind > 12) continue;   // 7 RayGen, 8 Intersection, 9 AnyHit, 10 ClosestHit, 11 Miss, 12 Callable
        if (fnStride >= 36 && (RdU32(r + 28) & 0x6000000u)) bindless = true;
        UINT32 nameOff = (uOff && uOff < strN && str[uOff]) ? uOff : mOff;
        if (nameOff >= strN || !str[nameOff]) continue;
        size_t nl = strnlen((const char*)str + nameOff, strN - nameOff);
        std::string nm((const char*)str + nameOff, nl);
        RtFunc rf;
        rf.rawName.assign(nm.begin(), nm.end());
        rf.kind = kind;
        rf.payload = RdU32(r + 20);
        rf.attr = RdU32(r + 24);
        maxPayload = std::max(maxPayload, rf.payload);
        maxAttr = std::max(maxAttr, rf.attr);
        const wchar_t* pfx = kind == 7 ? L"RayGen" : kind == 8 ? L"IS" : kind == 9 ? L"AHS" : kind == 10 ? L"CHS" : kind == 11 ? L"Miss" : L"Callable";
        wchar_t buf[64];
        if (funcs.empty()) swprintf_s(buf, L"%s_%016llx", pfx, (unsigned long long)id64);
        else swprintf_s(buf, L"%s_%016llx_%zu", pfx, (unsigned long long)id64, funcs.size());
        // If two exports are CHS + AHS (UE5's standard pair), neither collides without suffix:
        if (funcs.size() == 1 && funcs[0].kind != kind) swprintf_s(buf, L"%s_%016llx", pfx, (unsigned long long)id64);
        rf.exportName = buf;
        if (kind == 7) hasRayGen = true; else hasNonRayGen = true;
        funcs.push_back(std::move(rf));
    }
    if (funcs.empty()) return E_FAIL;

    // Resource bindings by register space (0=SRV, 1=UAV, 2=CBV, 3=Sampler in RDAT)
    std::unordered_map<UINT, RtSpaceUse> spUse;
    bool hasRootUav999 = false;
    UINT cb2Count = 0;
    if (res && resN >= 8)
    {
        size_t rc = RdU32(res), rsStride = RdU32(res + 4);
        if (rsStride >= 24 && rc <= (resN - 8) / rsStride)
        {
            for (size_t i = 0; i < rc; ++i)
            {
                const BYTE* r = res + 8 + i * rsStride;
                UINT cls = RdU32(r), sp = RdU32(r + 12), lo = RdU32(r + 16), hi = RdU32(r + 20);
                if (nv.state > 0 && cls == 1 && sp == nv.space && lo <= nv.slot && (hi >= nv.slot || hi == 0xFFFFFFFFu)) continue;   // g_NvidiaExt
                if (sp == 1000 && cls == 3) continue;   // static samplers
                if (sp == 999 && cls == 1) { hasRootUav999 = true; continue; }
                bool unb = (hi == 0xFFFFFFFFu);
                int top = unb ? (int)lo + 1 : (int)hi + 1;
                RtSpaceUse& u = spUse[sp];
                if (cls == 0) { u.srv = std::max(u.srv, top); if (unb) u.srvUnb = true; }
                else if (cls == 1) { u.uav = std::max(u.uav, top); if (unb) u.uavUnb = true; }
                else if (cls == 2) { u.cb = std::max(u.cb, top); if (sp == 2) cb2Count = std::max<UINT>(cb2Count, (UINT)top); }
                else if (cls == 3) { u.smp = std::max(u.smp, top); if (unb) u.smpUnb = true; }
            }
        }
    }

    // UE5 RayGen libraries without space 1 bind space 0 in the Global Root Signature; HitGroup/Miss/Callable bind space 1 globally and space 0+2 locally.
    const bool rayGenGlobal0 = hasRayGen && !hasNonRayGen;

    static const D3D12_STATIC_SAMPLER_DESC statics[6] = {
        UeStatic(0, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_WRAP),
        UeStatic(1, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP),
        UeStatic(2, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_WRAP),
        UeStatic(3, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP),
        UeStatic(4, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_WRAP),
        UeStatic(5, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP) };

    auto serializeRs = [](const std::vector<D3D12_ROOT_PARAMETER1>& ps, UINT nStatics, const D3D12_STATIC_SAMPLER_DESC* st, UINT flags) -> std::string {
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd = {}; vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        vd.Desc_1_1 = { (UINT)ps.size(), ps.empty() ? NULL : ps.data(), nStatics, st, (D3D12_ROOT_SIGNATURE_FLAGS)flags };
        ID3DBlob *blob = NULL, *err = NULL;
        if (FAILED(D3D12SerializeVersionedRootSignature(&vd, &blob, &err)) || !blob) { if (err) err->Release(); return std::string(); }
        std::string out((const char*)blob->GetBufferPointer(), blob->GetBufferSize());
        blob->Release();
        return out;
    };

    // Global Root Signature
    D3D12_DESCRIPTOR_RANGE1 grg[64]; UINT ngrg = 0;
    std::vector<D3D12_ROOT_PARAMETER1> gps;
    auto gtable = [&](D3D12_DESCRIPTOR_RANGE_TYPE t, UINT n, UINT base, UINT sp, UINT fl) {
        if (ngrg >= 64) return;
        grg[ngrg] = { t, n, base, sp, (D3D12_DESCRIPTOR_RANGE_FLAGS)fl, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND };
        D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p.DescriptorTable = { 1, &grg[ngrg++] }; gps.push_back(p);
    };
    auto addSpaceToGlobal = [&](UINT sp, const RtSpaceUse& u, bool alwaysFullUe) {
        if (alwaysFullUe || u.srv) gtable(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, u.srvUnb ? UINT_MAX : std::max<UINT>(64, u.srv), 0, sp, 5);
        if (u.cb > 16) gtable(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, (UINT)(u.cb - 16), 16, sp, 4);
        if (alwaysFullUe || u.smp) gtable(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, u.smpUnb ? UINT_MAX : std::max<UINT>(bindless ? 32 : 16, u.smp), 0, sp, 1);
        if (alwaysFullUe || u.uav) gtable(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, u.uavUnb ? UINT_MAX : std::max<UINT>(16, u.uav), 0, sp, 3);
        int ncb = alwaysFullUe ? std::max(16, std::min(u.cb, 16)) : std::min(u.cb, 16);
        for (int r = 0; r < ncb; ++r)
        {
            D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            p.Descriptor = { (UINT)r, sp, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC }; gps.push_back(p);
        }
    };
    // Always include UE5's space 1 global layout when non-RayGen or space 1 is present
    if (!rayGenGlobal0 || spUse.count(1)) addSpaceToGlobal(1, spUse[1], true);
    if (rayGenGlobal0 && spUse.count(0)) addSpaceToGlobal(0, spUse[0], false);
    if (spUse.count(4))
    {
        const RtSpaceUse& u4 = spUse[4];
        if (u4.srv) gtable(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, u4.srvUnb ? UINT_MAX : std::max<UINT>(16, u4.srv), 0, 4, 5);
        if (u4.smp) gtable(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, u4.smpUnb ? UINT_MAX : std::max<UINT>(16, u4.smp), 0, 4, 1);
        if (u4.uav) gtable(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, u4.uavUnb ? UINT_MAX : std::max<UINT>(16, u4.uav), 0, 4, 3);
        int n4 = std::max(4, std::min(u4.cb, 16));
        for (int r = 0; r < n4; ++r)
        {
            D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            p.Descriptor = { (UINT)r, 4, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC }; gps.push_back(p);
        }
        if (u4.cb > 16) gtable(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, (UINT)(u4.cb - 16), 16, 4, 4);
    }
    for (auto& kv : spUse)
    {
        UINT sp = kv.first;
        if (sp == 0 || sp == 1 || sp == 2 || sp == 4) continue;
        addSpaceToGlobal(sp, kv.second, false);
    }
    if (rayGenGlobal0 && spUse.count(2)) addSpaceToGlobal(2, spUse[2], false);
    if (hasRootUav999 || !rayGenGlobal0)
    {
        D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p.Descriptor = { 0, 999, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE }; gps.push_back(p);
    }
    UINT gFlags = bindless ? (D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED) : 0;
    ID3D12RootSignature* globalRs = RootSigFromBlob(c, serializeRs(gps, 6, statics, gFlags));
    if (!globalRs) { ++c.rsFailed; return E_FAIL; }

    // Local Root Signature (for HitGroup / Miss / Callable)
    ID3D12RootSignature* localRs = NULL;
    if (hasNonRayGen)
    {
        D3D12_DESCRIPTOR_RANGE1 lrg[16]; UINT nlrg = 0;
        std::vector<D3D12_ROOT_PARAMETER1> lps;
        auto ltable = [&](D3D12_DESCRIPTOR_RANGE_TYPE t, UINT n, UINT base, UINT sp, UINT fl) {
            if (nlrg >= 16) return;
            lrg[nlrg] = { t, n, base, sp, (D3D12_DESCRIPTOR_RANGE_FLAGS)fl, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND };
            D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            p.DescriptorTable = { 1, &lrg[nlrg++] }; lps.push_back(p);
        };
        const RtSpaceUse& u2 = spUse[2];
        int n2srv = (!bindless && u2.srv <= 2) ? (bindless ? 0 : 2) : std::min(u2.srv, 4);
        for (int r = 0; r < n2srv; ++r)
        {
            D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            p.Descriptor = { (UINT)r, 2, D3D12_ROOT_DESCRIPTOR_FLAG_NONE }; lps.push_back(p);
        }
        if (u2.srv > 4) ltable(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, u2.srvUnb ? UINT_MAX : (UINT)(u2.srv - 4), 4, 2, 5);
        if (u2.uav) ltable(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, u2.uavUnb ? UINT_MAX : (UINT)u2.uav, 0, 2, 3);
        if (u2.smp) ltable(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, u2.smpUnb ? UINT_MAX : (UINT)u2.smp, 0, 2, 1);
        // FHitGroupSystemRootConstants at b0, space 2 (8 dwords covers both UE 5.0/5.1's 6 dwords and UE 5.3+'s 8 dwords)
        {
            D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            p.Constants = { 0, 2, 8 }; lps.push_back(p);
        }
        for (UINT r = 1; r < cb2Count && r < 8; ++r)
        {
            D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            p.Descriptor = { r, 2, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC }; lps.push_back(p);
        }
        if (spUse.count(0))
        {
            const RtSpaceUse& u0 = spUse[0];
            if (u0.srv) ltable(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, u0.srvUnb ? UINT_MAX : (UINT)u0.srv, 0, 0, 5);
            const int maxInlineCb = 8;   // stay well under D3D12's local root signature size cap
            if (u0.cb > maxInlineCb) ltable(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, (UINT)(u0.cb - maxInlineCb), maxInlineCb, 0, 4);
            if (u0.smp) ltable(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, u0.smpUnb ? UINT_MAX : (UINT)u0.smp, 0, 0, 1);
            if (u0.uav) ltable(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, u0.uavUnb ? UINT_MAX : (UINT)u0.uav, 0, 0, 3);
            for (int r = 0; r < std::min(u0.cb, maxInlineCb); ++r)
            {
                D3D12_ROOT_PARAMETER1 p = {}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                p.Descriptor = { (UINT)r, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC }; lps.push_back(p);
            }
        }
        localRs = RootSigFromBlob(c, serializeRs(lps, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE));
        if (!localRs) { ++c.rsFailed; return E_FAIL; }
    }

    // Assemble D3D12_STATE_OBJECT_TYPE_COLLECTION matching UE5's layout
    std::vector<D3D12_EXPORT_DESC> exports(funcs.size());
    std::vector<LPCWSTR> allExp(funcs.size()), localExp;
    LPCWSTR chsExp = NULL, ahsExp = NULL, isExp = NULL;
    for (size_t i = 0; i < funcs.size(); ++i)
    {
        exports[i] = { funcs[i].exportName.c_str(), funcs[i].rawName.c_str(), D3D12_EXPORT_FLAG_NONE };
        allExp[i] = funcs[i].exportName.c_str();
        if (funcs[i].kind != 7) localExp.push_back(funcs[i].exportName.c_str());
        if (funcs[i].kind == 10 && !chsExp) chsExp = funcs[i].exportName.c_str();
        else if (funcs[i].kind == 9 && !ahsExp) ahsExp = funcs[i].exportName.c_str();
        else if (funcs[i].kind == 8 && !isExp) isExp = funcs[i].exportName.c_str();
    }

    D3D12_STATE_SUBOBJECT subs[12] = {};
    UINT ns = 0;
    D3D12_DXIL_LIBRARY_DESC libDesc = { { s.code.data(), s.code.size() }, (UINT)exports.size(), exports.data() };
    subs[ns++] = { D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &libDesc };

    D3D12_RAYTRACING_SHADER_CONFIG shCfg = { maxPayload, maxAttr };
    UINT shCfgIdx = ns;
    subs[ns++] = { D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &shCfg };

    D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION shAssoc = { &subs[shCfgIdx], (UINT)allExp.size(), allExp.data() };
    subs[ns++] = { D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION, &shAssoc };

    wchar_t hgName[64]; swprintf_s(hgName, L"HitGroup_%016llx", (unsigned long long)id64);
    D3D12_HIT_GROUP_DESC hgDesc = {};
    if (chsExp || ahsExp || isExp)
    {
        hgDesc.HitGroupExport = hgName;
        hgDesc.Type = isExp ? D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE : D3D12_HIT_GROUP_TYPE_TRIANGLES;
        hgDesc.AnyHitShaderImport = ahsExp;
        hgDesc.ClosestHitShaderImport = chsExp;
        hgDesc.IntersectionShaderImport = isExp;
        subs[ns++] = { D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hgDesc };
    }

    D3D12_RAYTRACING_PIPELINE_CONFIG pipeCfg = { 1 };
    subs[ns++] = { D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pipeCfg };

    D3D12_STATE_OBJECT_CONFIG soCfg = { D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS };
    subs[ns++] = { D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG, &soCfg };

    D3D12_GLOBAL_ROOT_SIGNATURE grsDesc = { globalRs };
    subs[ns++] = { D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &grsDesc };

    D3D12_LOCAL_ROOT_SIGNATURE lrsDesc = { localRs };
    D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION lrsAssoc = {};
    if (localRs && !localExp.empty())
    {
        UINT lrsIdx = ns;
        subs[ns++] = { D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE, &lrsDesc };
        lrsAssoc = { &subs[lrsIdx], (UINT)localExp.size(), localExp.data() };
        subs[ns++] = { D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION, &lrsAssoc };
    }

    D3D12_STATE_OBJECT_DESC soDesc = { D3D12_STATE_OBJECT_TYPE_COLLECTION, ns, subs };
    ID3D12StateObject* so = NULL;
    HRESULT hr = c.dev5->CreateStateObject(&soDesc, IID_PPV_ARGS(&so));
    if (so) so->Release();
    return hr;
}

static HRESULT Build(Ctx& c, const Job& j)
{
    NvExt nv;
    if (j.amp) NvExtAdd(nv, j.amp->code.data(), j.amp->code.size());
    if (j.a) NvExtAdd(nv, j.a->code.data(), j.a->code.size());
    if (j.b) NvExtAdd(nv, j.b->code.data(), j.b->code.size());

    NvExtScope ext(c.dev, nv);
    if (!ext.ok) return E_INVALIDARG;

    if (j.a && j.a->freq == F_RT)
        return BuildRtCollection(c, *j.a, nv);

    std::vector<Stage> st;
    if (j.amp) st.push_back({ j.amp->freq, j.amp->code.data(), j.amp->code.size() });
    if (j.a) st.push_back({ j.a->freq, j.a->code.data(), j.a->code.size() });
    if (j.b) st.push_back({ j.b->freq, j.b->code.data(), j.b->code.size() });
    ID3D12RootSignature* rs = RootSig(c, st);
    if (!rs) { ++c.rsFailed; return E_FAIL; }

    if (j.a && j.a->freq == F_MS)
        return BuildMeshPso(c, rs, j.amp, j.a, j.b);

    ID3D12PipelineState* pso = NULL; HRESULT hr;
    if (j.a && j.a->freq == F_CS)
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {}; d.pRootSignature = rs; d.CS = { j.a->code.data(), j.a->code.size() };
        hr = c.dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
    }
    else
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {}; d.pRootSignature = rs;
        std::vector<SigEl> in, outs; std::vector<D3D12_INPUT_ELEMENT_DESC> il;
        if (j.a)
        {
            d.VS = { j.a->code.data(), j.a->code.size() };
            Sig(j.a->code.data(), j.a->code.size(), "ISG1", in);
            for (auto& e : in) if (!e.sysval)
                il.push_back({ e.name.c_str(), e.index, VecFmt(e.ctype, e.mask), 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
            d.InputLayout = { il.data(), (UINT)il.size() };
        }
        UINT nrt = 0;
        if (j.b)
        {
            d.PS = { j.b->code.data(), j.b->code.size() };
            Sig(j.b->code.data(), j.b->code.size(), "OSG1", outs);
            for (auto& e : outs) if (e.sysval == 64 && e.reg < 8)
            {
                nrt = std::max(nrt, e.reg + 1);
                d.RTVFormats[e.reg] = e.ctype == 1 ? DXGI_FORMAT_R32G32B32A32_UINT : e.ctype == 2 ? DXGI_FORMAT_R32G32B32A32_SINT : DXGI_FORMAT_R16G16B16A16_FLOAT;
            }
            for (UINT k = 0; k < nrt; ++k) if (d.RTVFormats[k] == DXGI_FORMAT_UNKNOWN) d.RTVFormats[k] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        }
        d.NumRenderTargets = nrt;
        d.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        d.DepthStencilState.DepthEnable = TRUE; d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL; d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_BACK; d.RasterizerState.DepthClipEnable = TRUE;
        for (int k = 0; k < 8; ++k) d.BlendState.RenderTarget[k].RenderTargetWriteMask = 0xF;
        d.SampleMask = 0xFFFFFFFF; d.SampleDesc.Count = 1; d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        hr = c.dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    }
    if (pso) pso->Release();
    return hr;
}

// ---------------------------------------------------------------------------
// Done list: header "GPLIBDN1" + 64-byte driver string, then 8-byte job hashes
// ---------------------------------------------------------------------------
struct DoneList
{
    std::wstring path; std::string driver; std::unordered_set<UINT64> set; std::vector<UINT64> fresh; std::mutex lock;
    void Load()
    {
        if (path.empty()) return;
        std::vector<BYTE> d;
        if (!ReadAll(path, d) || d.size() < 72 || memcmp(d.data(), "GPLIBDN1", 8)) return;
        char drv[65] = {}; memcpy(drv, d.data() + 8, 64);
        if (driver != drv) { printf("NOTE done list is for driver %s, this is %s: everything is built again\n", drv, driver.c_str()); return; }
        for (size_t o = 72; o + 8 <= d.size(); o += 8) set.insert(*(const UINT64*)(d.data() + o));
    }
    void Add(UINT64 h) { std::lock_guard<std::mutex> g(lock); fresh.push_back(h); }
    void Save()
    {
        if (path.empty()) return;
        std::lock_guard<std::mutex> g(lock);
        for (UINT64 h : fresh) set.insert(h);
        fresh.clear();
        std::wstring tmp = path + L".tmp";
        FILE* f = NULL; if (_wfopen_s(&f, tmp.c_str(), L"wb") || !f) return;
        char hdr[72] = {}; memcpy(hdr, "GPLIBDN1", 8); memcpy(hdr + 8, driver.c_str(), std::min<size_t>(driver.size(), 63));
        fwrite(hdr, 1, 72, f);
        for (UINT64 h : set) fwrite(&h, 8, 1, f);
        fclose(f);
        MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
};

static void FindContainers(const std::wstring& dir, int depth, std::vector<std::wstring>& out)
{
    if (depth > 6) return;
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do
    {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            FindContainers(dir + L"\\" + n, depth + 1, out);
        }
        else if (n.size() > 5 && !_wcsicmp(n.c_str() + n.size() - 5, L".utoc")) out.push_back(dir + L"\\" + n);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
// game root = the folder above "<Project>\Binaries\Win64"
static std::wstring GameRoot(const std::wstring& exe)
{
    std::wstring d = exe.substr(0, exe.find_last_of(L"\\/"));
    for (int up = 0; up < 3; ++up)
    {
        size_t s = d.find_last_of(L"\\/");
        std::wstring leaf = s == std::wstring::npos ? d : d.substr(s + 1);
        if (!_wcsicmp(leaf.c_str(), L"Binaries")) { std::wstring proj = d.substr(0, s); return proj.substr(0, proj.find_last_of(L"\\/")); }
        if (s == std::wstring::npos) break;
        d = d.substr(0, s);
    }
    return exe.substr(0, exe.find_last_of(L"\\/"));
}

static bool FindOodle(const std::wstring& exe, const std::wstring& root, const Toc* sample)
{
    // a shipped oo2core DLL first (searched under the game folder)
    std::vector<std::wstring> dlls;
    std::function<void(const std::wstring&, int)> walk = [&](const std::wstring& d, int depth) {
        if (depth > 7 || dlls.size() > 4) return;
        WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            std::wstring n = fd.cFileName; if (n == L"." || n == L"..") continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && _wcsicmp(n.c_str(), L"Content")) walk(d + L"\\" + n, depth + 1); }
            else if (!_wcsnicmp(n.c_str(), L"oo2core_", 8) && n.find(L"win64") != std::wstring::npos && n.size() > 4 && !_wcsicmp(n.c_str() + n.size() - 4, L".dll")) dlls.push_back(d + L"\\" + n);
        } while (FindNextFileW(h, &fd));
        FindClose(h); };
    walk(root, 0);
    std::vector<OodleLZ_Decompress_t> cands;
    for (auto& p : dlls)
    {
        HMODULE m = LoadLibraryExW(p.c_str(), NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        FARPROC f = m ? GetProcAddress(m, "OodleLZ_Decompress") : NULL;
        if (f) { cands.push_back((OodleLZ_Decompress_t)f); printf("OODLE candidate %s\n", Narrow(p.substr(p.find_last_of(L"\\/") + 1)).c_str()); }
    }
    if (cands.empty())
    {
        static Image img;
        std::string why;
        if (!MapImage(exe, img, why)) { printf("OODLE the game exe could not be read: %s\n", why.c_str()); return false; }
        for (DWORD f : FunctionsUsingText(img, "oo2::OodleLZ_Decompress"))
        { cands.push_back((OodleLZ_Decompress_t)(img.base + f)); printf("OODLE candidate exe+0x%lX\n", (unsigned long)f); }
    }
    // test each on a real compressed block
    const BYTE* tb = NULL; UINT32 tcs = 0, tus = 0; UINT64 toff = 0; UINT32 tpart = 0;
    for (UINT32 b = 0; sample && b < sample->blockCount; ++b)
    {
        const BYTE* e = sample->raw.data() + sample->blocksAt + 12 * b;
        if (!e[11] || e[11] >= sample->methods.size() || _stricmp(sample->methods[e[11]].c_str(), "Oodle")) continue;
        UINT64 boff = 0; for (int k = 4; k >= 0; --k) boff = (boff << 8) | e[k];
        tb = e; tcs = e[5] | (e[6] << 8) | (e[7] << 16); tus = e[8] | (e[9] << 8) | (e[10] << 16);
        tpart = (UINT32)(boff / sample->partitionSize); toff = boff % sample->partitionSize; break;
    }
    if (!tb) { if (!cands.empty()) s_oodle = cands[0]; return !cands.empty(); }
    std::vector<BYTE> comp(tcs), raw(tus);
    if (!ReadAt(sample->ucas[tpart], toff, comp.data(), tcs)) return false;
    for (auto f : cands)
    {
        s_oodle = f;
        if (Oodle(comp.data(), tcs, raw.data(), tus)) { printf("OODLE ok\n"); return true; }
    }
    s_oodle = NULL;
    return false;
}

int RunLibrary(const std::wstring& exe, ID3D12Device2* dev, int threads, int limit, const std::wstring& donePath, const std::string& driver)
{
    double t0 = NowMs();
    std::wstring root = GameRoot(exe);
    std::vector<std::wstring> utocs; FindContainers(root, 0, utocs);
    std::sort(utocs.begin(), utocs.end());
    std::vector<std::unique_ptr<Toc>> tocs;
    size_t encrypted = 0, libCount = 0;
    for (auto& u : utocs)
    {
        auto t = std::make_unique<Toc>(); std::string why;
        if (!OpenToc(u, *t, why)) { if (why.find("encrypted") != std::string::npos) ++encrypted; else if (why != "not an IoStore index") printf("SKIP %s: %s\n", Narrow(u.substr(u.find_last_of(L"\\/") + 1)).c_str(), why.c_str()); continue; }
        if (t->libraries.empty()) continue;
        libCount += t->libraries.size();
        tocs.push_back(std::move(t));
    }
    printf("CONTAINERS %zu with shader libraries (%zu libraries), %zu encrypted skipped, of %zu\n", tocs.size(), libCount, encrypted, utocs.size());
    fflush(stdout);
    if (tocs.empty()) { printf("ERROR no readable Unreal shader library found under the game folder\n"); return 20; }
    if (!FindOodle(exe, root, tocs[0].get())) { printf("ERROR the game's Oodle decompressor was not found\n"); return 21; }

    // pass 1: library indexes only (cheap) -> totals for progress
    struct Lib { Toc* toc; Library L; };
    std::vector<Lib> libs;
    size_t totalShaders = 0;
    for (auto& t : tocs)
        for (UINT32 e : t->libraries)
        {
            std::vector<BYTE> d; std::string why; Lib l{ t.get() };
            if (!ReadChunk(*t, e, d, why) || !ParseLibrary(d, l.L)) { printf("SKIP library in %s: %s\n", t->name.c_str(), why.empty() ? "unknown layout" : why.c_str()); continue; }
            totalShaders += l.L.shaders;
            libs.push_back(std::move(l));
        }
    printf("LIBRARIES %zu, %zu shaders\n", libs.size(), totalShaders);
    fflush(stdout);

    Ctx c; c.dev = dev;
    dev->QueryInterface(IID_PPV_ARGS(&c.dev5));
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {};
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5 = {};
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7 = {};
    UINT32 devLo = 0, devHi = 0;
    if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1)))) { devLo = o1.WaveLaneCountMin; devHi = o1.WaveLaneCountMax; }
    bool hasRtTier = c.dev5 && SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5))) && o5.RaytracingTier != D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
    bool hasMeshTier = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7))) && o7.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
    auto runsHere = [&](const Shader& x) {   // a shader made for another GPU's wave width fails with E_INVALIDARG and is never used on this one
        UINT32 lo, hi; WaveLanes(x, lo, hi);
        if (!lo || !devLo) return true;
        if (!hi || hi < lo) hi = lo;
        return !(lo > devHi || hi < devLo); };
    size_t otherGpu = 0;
    std::atomic<bool> deviceLost{ false };
    DoneList done; done.path = donePath; done.driver = driver; done.Load();
    std::unordered_set<UINT64> seenCode, seenJob;
    // shared vertex shaders by output interface, for pixel shaders with no partner in their own map
    std::unordered_map<UINT64, std::shared_ptr<Shader>> vsByOut;   // key = hash of output key list
    std::vector<std::pair<std::vector<UINT64>, std::shared_ptr<Shader>>> vsOutList;
    size_t skippedByKind[17] = {};   // by raw DXIL kind, 16 = none/unknown
    size_t shadersDone = 0, jobsTotal = 0, skippedKinds = 0, sm5Skipped = 0, noDxil = 0, skippedDone = 0, lonelyPs = 0, groupFail = 0;
    size_t nCs = 0, nPair = 0, nVsOnly = 0, nPsBorrow = 0, vsForGs = 0, nRt = 0, nMesh = 0;
    bool doneChecked = false, doneValid = true;

    for (auto& lib : libs)
    {
        const Library& L = lib.L; Toc& t = *lib.toc;
        // unpack this library's shaders
        std::vector<std::shared_ptr<Shader>> sh(L.shaders);
        std::vector<BYTE> grp, raw; std::string why;
        for (size_t g = 0; g < L.groups.size(); ++g)
        {
            auto it = t.shaderChunks.find(L.groupIds[g]);
            if (it == t.shaderChunks.end() || !ReadChunk(t, it->second, grp, why)) { ++groupFail; continue; }
            const LibGroup& G = L.groups[g];
            const std::vector<BYTE>* data = &grp;
            if (G.csz != G.usz)
            {
                raw.resize(G.usz);
                if (grp.size() < G.csz || !Oodle(grp.data(), G.csz, raw.data(), G.usz)) { ++groupFail; continue; }
                data = &raw;
            }
            std::vector<std::pair<UINT32, UINT32>> offs;   // offset, shader
            for (UINT32 k = 0; k < G.n; ++k) { UINT32 s = L.indices[G.io + k]; if (s < L.shaders) offs.push_back({ (UINT32)((L.entries[s] >> 34) & 0x3FFFFFFF), s }); }
            std::sort(offs.begin(), offs.end());
            for (size_t k = 0; k < offs.size(); ++k)
            {
                UINT32 a = offs[k].first, b = k + 1 < offs.size() ? offs[k + 1].first : (UINT32)data->size();
                if (a >= b || b > data->size()) continue;
                const BYTE* p = data->data() + a; size_t n = b - a, at = SIZE_MAX;
                for (size_t q = 0; q + 28 <= n && q < 1024; ++q)
                    if (p[q] == 'D' && !memcmp(p + q, "DXBC", 4) && *(const UINT32*)(p + q + 24) <= n - q && *(const UINT32*)(p + q + 24) >= 32) { at = q; break; }
                if (at == SIZE_MAX) { ++noDxil; continue; }
                UINT32 idx = offs[k].second;
                auto s = std::make_shared<Shader>();
                s->code.assign(p + at, p + at + *(const UINT32*)(p + at + 24));
                s->rawKind = DxilRawKind(s->code.data(), s->code.size());
                s->freq = DxilKind(s->code.data(), s->code.size());
                s->sha64 = idx < L.sha64.size() ? L.sha64[idx] : 0;
                sh[idx] = s;
            }
        }
        // jobs
        std::vector<Job> jobs;
        std::vector<std::shared_ptr<Shader>> keep;
        auto addJob = [&](const Shader* a, const Shader* b, const Shader* amp = NULL) {
            UINT64 h = Fnv("GPLIB1", 6);
            if (amp) { UINT64 x = CodeHash(amp->code); h = Fnv(&x, 8, h); }
            if (a) { UINT64 x = CodeHash(a->code); h = Fnv(&x, 8, h); }
            if (b) { UINT64 x = CodeHash(b->code); h = Fnv(&x, 8, h); }
            if (!seenJob.insert(h).second) return false;
            jobs.push_back({ a, b, amp, h, done.set.count(h) != 0 }); return true; };
        std::unordered_set<const Shader*> paired;
        for (auto& m : L.maps)
        {
            std::vector<const Shader*> vs, ps, ms, as;
            std::vector<std::vector<UINT64>> vout;
            for (UINT32 k = 0; k < m.second; ++k)
            {
                UINT32 s = L.indices[m.first + k];
                if (s >= L.shaders || !sh[s]) continue;
                const Shader* x = sh[s].get();
                if (!runsHere(*x)) continue;
                if (x->freq == F_VS) { if (std::find(vs.begin(), vs.end(), x) == vs.end()) vs.push_back(x); }
                else if (x->freq == F_PS) { if (std::find(ps.begin(), ps.end(), x) == ps.end()) ps.push_back(x); }
                else if (x->freq == F_MS && hasMeshTier) { if (std::find(ms.begin(), ms.end(), x) == ms.end()) ms.push_back(x); }
                else if (x->freq == F_AS && hasMeshTier) { if (std::find(as.begin(), as.end(), x) == as.end()) as.push_back(x); }
            }
            for (auto* v : vs) { std::vector<SigEl> o; Sig(v->code.data(), v->code.size(), "OSG1", o); vout.push_back(SigKeys(o, false)); }
            for (auto* p : ps)
            {
                std::vector<SigEl> i; Sig(p->code.data(), p->code.size(), "ISG1", i); auto in = SigKeys(i, true);
                for (size_t k = 0; k < vs.size(); ++k)
                    if (std::includes(vout[k].begin(), vout[k].end(), in.begin(), in.end()))
                    { if (addJob(vs[k], p)) { ++nPair; paired.insert(vs[k]); paired.insert(p); } }
            }
            if (!ms.empty())
            {
                const Shader* amp = as.empty() ? NULL : as[0];
                if (amp) paired.insert(amp);
                for (auto* msh : ms)
                {
                    std::vector<SigEl> mo; Sig(msh->code.data(), msh->code.size(), "OSG1", mo); auto mok = SigKeys(mo, false);
                    bool matchedPs = false;
                    for (auto* p : ps)
                    {
                        std::vector<SigEl> pi; Sig(p->code.data(), p->code.size(), "ISG1", pi); auto pin = SigKeys(pi, true);
                        if (std::includes(mok.begin(), mok.end(), pin.begin(), pin.end()))
                        {
                            matchedPs = true;
                            if (addJob(msh, p, amp)) { ++nMesh; paired.insert(msh); paired.insert(p); }
                        }
                    }
                    if (!matchedPs && addJob(msh, NULL, amp)) { ++nMesh; paired.insert(msh); }
                }
            }
        }
        for (UINT32 s = 0; s < L.shaders; ++s)
        {
            if (!sh[s]) continue;
            Shader* x = sh[s].get();
            if (!seenCode.insert(CodeHash(x->code)).second) continue;
            // DX11 / SM 5.0 fallback shaders (PCD3D_SM5) packed beside SM6 in UE5 archives: never used in DX12 SM6
            if (x->rawKind < 0 && IsSm5Dxbc(x->code.data(), x->code.size())) { ++sm5Skipped; continue; }
            if (!runsHere(*x)) { ++otherGpu; continue; }
            if (x->freq == F_CS) { if (addJob(x, NULL)) ++nCs; }
            else if (x->freq == F_RT && hasRtTier) { if (addJob(x, NULL)) ++nRt; }
            else if (x->freq == F_MS && hasMeshTier)
            {
                if (!paired.count(x) && addJob(x, NULL)) ++nMesh;
            }
            else if (x->freq == F_AS && hasMeshTier)
            {
                if (!paired.count(x)) { ++skippedKinds; ++skippedByKind[14]; }
            }
            else if (x->freq == F_VS)
            {
                std::vector<SigEl> o; Sig(x->code.data(), x->code.size(), "OSG1", o); auto ok = SigKeys(o, false);
                UINT64 kh = Fnv(ok.data(), ok.size() * 8);
                if (!vsByOut.count(kh)) { vsByOut[kh] = sh[s]; vsOutList.push_back({ ok, sh[s] }); }
                bool pos = false; for (auto& e : o) if (e.sysval == 1) pos = true;
                if (!pos) { if (!paired.count(x)) ++vsForGs; }                   // feeds a geometry shader: not built alone
                else if (!paired.count(x) && addJob(x, NULL)) ++nVsOnly;
            }
            else if (x->freq == F_PS)
            {
                if (paired.count(x)) continue;
                std::vector<SigEl> i; Sig(x->code.data(), x->code.size(), "ISG1", i); auto in = SigKeys(i, true);
                const Shader* v = NULL;
                for (auto& e : vsOutList) if (std::includes(e.first.begin(), e.first.end(), in.begin(), in.end())) { v = e.second.get(); break; }
                if (v) { if (addJob(v, x)) { ++nPsBorrow; jobs.back().borrowed = true; } } else ++lonelyPs;
            }
            else { ++skippedKinds; int rk = x->rawKind; ++skippedByKind[(rk < 0 || rk > 15) ? 16 : rk]; }
        }
        // the driver cache may have been cleared since the done list was written: time a few "done" jobs once
        if (!doneChecked && getenv("GP_TRUST_DONE")) doneChecked = true;   // measurement aid: build only what the done list lacks
        if (!doneChecked)
        {
            std::vector<double> ms;
            for (auto& j : jobs) if (j.wasDone && ms.size() < 4) { double a = NowMs(); Build(c, j); ms.push_back(NowMs() - a); }
            if (!ms.empty())
            {
                doneChecked = true;
                std::sort(ms.begin(), ms.end());
                if (ms[ms.size() / 2] > 8.0) { doneValid = false; printf("NOTE the driver's cache no longer has earlier work (%.0f ms per build): building everything again\n", ms[ms.size() / 2]); }
            }
        }
        if (doneValid)
        {
            size_t before = jobs.size();
            jobs.erase(std::remove_if(jobs.begin(), jobs.end(), [](const Job& j) { return j.wasDone; }), jobs.end());
            skippedDone += before - jobs.size();
        }
        if (const char* only = getenv("GP_ONLY"))   // measurement aid: one kind of build only (cs / vs / ps / pair / rt / mesh)
            jobs.erase(std::remove_if(jobs.begin(), jobs.end(), [only](const Job& j) {
                const char* k = j.a && j.a->freq == F_CS ? "cs" : j.a && j.a->freq == F_RT ? "rt" : j.a && j.a->freq == F_MS ? "mesh"
                              : j.a && j.b ? (j.a->freq == F_VS && pairedKind(j) ? "pair" : "ps") : j.a ? "vs" : "ps";
                return strcmp(k, only) != 0; }), jobs.end());
        if (limit > 0 && jobs.size() > (size_t)limit) jobs.resize((size_t)limit);
        jobsTotal += jobs.size();

        std::atomic<size_t> next{ 0 }, fin{ 0 };
        auto worker = [&]() {
            for (;;)
            {
                size_t i = next.fetch_add(1);
                if (i >= jobs.size()) return;
                if (deviceLost.load()) { ++fin; continue; }
                HRESULT hr = Build(c, jobs[i]);
                if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == E_OUTOFMEMORY) deviceLost = true;
                if (SUCCEEDED(hr)) { ++c.built; done.Add(jobs[i].hash); if (getenv("GP_SHOW_BUILT")) printf("BUILT %016llX %s%s\n", (unsigned long long)jobs[i].hash, jobs[i].a ? "a" : "", jobs[i].b ? "b" : ""); }
                else if (++c.failed <= (getenv("GP_FAIL_ALL") ? 100000u : 12u))
                {
                    ID3D12InfoQueue* iq = NULL;
                    if (SUCCEEDED(c.dev->QueryInterface(IID_PPV_ARGS(&iq))))
                    {
                        UINT64 n = iq->GetNumStoredMessages();
                        for (UINT64 m = n > 2 ? n - 2 : 0; m < n; ++m)
                        {
                            SIZE_T len = 0; iq->GetMessage(m, NULL, &len);
                            std::vector<BYTE> buf(len); auto* msg = (D3D12_MESSAGE*)buf.data();
                            if (len && SUCCEEDED(iq->GetMessage(m, msg, &len))) printf("  D3D12: %.400s\n", msg->pDescription);
                        }
                        iq->ClearStoredMessages(); iq->Release();
                    }
                    const Job& j = jobs[i];
                    const char* aKind = !j.a ? "" : j.a->freq == F_CS ? "compute" : j.a->freq == F_RT ? "raytracing" : j.a->freq == F_MS ? "mesh" : "vertex";
                    printf("FAIL %016llX 0x%08lX %s%s%s%s\n", (unsigned long long)jobs[i].hash, (unsigned long)hr, j.amp ? "amp+" : "", aKind, j.a && j.b ? "+" : "", j.b ? "pixel" : "");
                    if (getenv("GP_FAIL_DETAIL"))
                    {
                        auto dump = [](const char* what, const Shader* x, const char* tag) {
                            if (!x) return; std::vector<SigEl> v; Sig(x->code.data(), x->code.size(), tag, v);
                            printf("  %s %s:", what, tag);
                            for (auto& e : v) printf(" %s%u r%u m%X sv%u t%u", e.name.c_str(), e.index, e.reg, e.mask, e.sysval, e.ctype);
                            printf("\n"); };
                        if (j.a && j.a->freq == F_RT)
                        {
                            UINT32 rsz = 0; const BYTE* rd = Part(j.a->code.data(), j.a->code.size(), "RDAT", rsz);
                            printf("  RT rdat=%u bytes:", rsz);
                            if (rd && rsz >= 8)
                            {
                                UINT32 pc = RdU32(rd + 4);
                                const BYTE *st = NULL, *rs = NULL, *fn = NULL; size_t stN = 0, rsN = 0, fnN = 0;
                                for (UINT32 p = 0; p < pc && 8 + (size_t)p * 4 < rsz; ++p)
                                {
                                    size_t o = RdU32(rd + 8 + p * 4); if (o + 8 > rsz) continue;
                                    UINT32 ty = RdU32(rd + o), sz = RdU32(rd + o + 4);
                                    printf(" part(t=%u,sz=%u)", ty, sz);
                                    if (ty == 1) { st = rd + o + 8; stN = sz; }
                                    else if (ty == 3) { rs = rd + o + 8; rsN = sz; }
                                    else if (ty == 4) { fn = rd + o + 8; fnN = sz; }
                                }
                                printf("\n");
                                if (st && fn && fnN >= 8)
                                {
                                    UINT32 fc = RdU32(fn), fs = RdU32(fn + 4);
                                    printf("  RT funcs=%u stride=%u:", fc, fs);
                                    for (UINT32 f = 0; f < fc && 8 + (f + 1) * fs <= fnN; ++f)
                                    {
                                        const BYTE* r = fn + 8 + f * fs;
                                        UINT32 mO = RdU32(r), uO = RdU32(r + 4), kd = RdU32(r + 16), pl = RdU32(r + 20), at = RdU32(r + 24);
                                        printf(" [m='%s' u='%s' kind=%u pay=%u attr=%u]", mO < stN ? (const char*)st + mO : "?", uO < stN ? (const char*)st + uO : "?", kd, pl, at);
                                    }
                                    printf("\n");
                                }
                                if (st && rs && rsN >= 8)
                                {
                                    UINT32 rc = RdU32(rs), rss = RdU32(rs + 4);
                                    printf("  RT res=%u stride=%u:", rc, rss);
                                    for (UINT32 k = 0; k < rc && 8 + (k + 1) * rss <= rsN; ++k)
                                    {
                                        const BYTE* r = rs + 8 + k * rss;
                                        UINT32 cls = RdU32(r), knd = RdU32(r + 4), sp = RdU32(r + 12), lo = RdU32(r + 16), hi = RdU32(r + 20), nm = RdU32(r + 24);
                                        printf(" [c%u k%u s%u %u..%u '%s']", cls, knd, sp, lo, hi, nm < stN ? (const char*)st + nm : "?");
                                    }
                                    printf("\n");
                                }
                            }
                            else printf(" NONE\n");
                        }
                        if (j.a && j.a->freq == F_CS)
                        {
                            std::vector<Bind> bs; Psv0(j.a->code.data(), j.a->code.size(), bs);
                            UINT32 fsz = 0; const BYTE* sfi = Part(j.a->code.data(), j.a->code.size(), "SFI0", fsz);
                            UINT32 psz = 0; const BYTE* psv = Part(j.a->code.data(), j.a->code.size(), "PSV0", psz);
                            if (psv && psz >= 28) printf("  CS wave lanes %u-%u\n", *(const UINT32*)(psv + 20), *(const UINT32*)(psv + 24));
                            printf("  CS sfi0 0x%llX binds:", sfi && fsz >= 8 ? (unsigned long long)*(const UINT64*)sfi : 0ull);
                            for (auto& b : bs) printf(" t%u s%u %u-%u", b.type, b.space, b.lo, b.hi);
                            printf("\n");
                        }
                        dump("VS", j.a, "ISG1"); dump("VS", j.a, "OSG1"); dump("PS", j.b, "ISG1"); dump("PS", j.b, "OSG1");
                    }
                }
                ++fin;
            }
        };
        std::vector<std::thread> th;
        for (int k = 0; k < threads; ++k) th.emplace_back(worker);
        while (fin.load() < jobs.size())
        {
            Sleep(250);
            size_t f = fin.load();
            size_t shown = shadersDone + (jobs.empty() ? 0 : (size_t)((double)L.shaders * f / jobs.size()));
            printf("PROGRESS %zu %zu %zu %zu %lld\n", shown, totalShaders, c.built.load(), c.failed.load(), (long long)(NowMs() - t0));
            fflush(stdout);
        }
        for (auto& x : th) x.join();
        shadersDone += L.shaders;
        done.Save();
        if (deviceLost) { printf("ERROR the graphics device was lost or ran out of memory: stopped (finished work is kept)\n"); fflush(stdout); break; }
        printf("LIBRARY %s: %u shaders, %zu builds\n", t.name.c_str(), L.shaders, jobs.size());
        fflush(stdout);
        // shaders of this library are released here, except vertex shaders kept for later partners
    }
    printf("SUMMARY pairs %zu, compute %zu, ray tracing %zu, mesh %zu, vertex-only %zu, pixel with a borrowed vertex shader %zu | already done %zu, DX11/SM5 skipped %zu | pixel shaders with no partner %zu (geometry-shader passes), vertex shaders for geometry shaders %zu, other kinds not built yet %zu, for another GPU's wave size %zu, no DXIL %zu, groups unreadable %zu, root signatures failed %zu\n",
        nPair, nCs, nRt, nMesh, nVsOnly, nPsBorrow, skippedDone, sm5Skipped, lonelyPs, vsForGs, skippedKinds, otherGpu, noDxil, groupFail, c.rsFailed.load());
    if (skippedKinds)
    {
        static const char* kn[17] = { "pixel", "vertex", "geometry", "hull", "domain", "compute", "ray tracing library", "raygen", "intersection", "any-hit", "closest-hit", "miss", "callable", "mesh", "amplification", "kind15", "no DXIL" };
        printf("NOT BUILT by kind:");
        for (int k = 0; k < 17; ++k) if (skippedByKind[k]) printf(" %s %zu", kn[k], skippedByKind[k]);
        printf("\n");
    }
    printf("DONE %zu %zu %zu %lld\n", c.built.load(), c.failed.load(), jobsTotal, (long long)(NowMs() - t0));
    fflush(stdout);
    for (auto& kv : c.rs) if (kv.second) kv.second->Release();
    if (c.dev5) c.dev5->Release();
    return deviceLost ? 15 : 0;
}

static std::string Describe(const BYTE* p, UINT32 n)
{
    ID3D12VersionedRootSignatureDeserializer* ds = NULL; const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* d = NULL;
    if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(p, n, IID_PPV_ARGS(&ds))) || FAILED(ds->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &d)))
    { if (ds) ds->Release(); return "?"; }
    char b[160]; std::string s;
    snprintf(b, sizeof(b), "flags 0x%X statics %u ", (unsigned)d->Desc_1_1.Flags, d->Desc_1_1.NumStaticSamplers); s += b;
    for (UINT k = 0; k < d->Desc_1_1.NumParameters; ++k)
    {
        const auto& q = d->Desc_1_1.pParameters[k];
        snprintf(b, sizeof(b), "[t%d v%d", (int)q.ParameterType, (int)q.ShaderVisibility); s += b;
        if (q.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
            for (UINT r = 0; r < q.DescriptorTable.NumDescriptorRanges; ++r)
            { const auto& g = q.DescriptorTable.pDescriptorRanges[r]; snprintf(b, sizeof(b), " r%d n%u b%u s%u f%u", (int)g.RangeType, g.NumDescriptors, g.BaseShaderRegister, g.RegisterSpace, (unsigned)g.Flags); s += b; }
        else if (q.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) { snprintf(b, sizeof(b), " b%u s%u n%u", q.Constants.ShaderRegister, q.Constants.RegisterSpace, q.Constants.Num32BitValues); s += b; }
        else { snprintf(b, sizeof(b), " r%u s%u f%u", q.Descriptor.ShaderRegister, q.Descriptor.RegisterSpace, (unsigned)q.Descriptor.Flags); s += b; }
        s += "]";
    }
    ds->Release();
    return s;
}

// --rule-check <glidepath_pipelines.bin>: does the rule give the game's own root signature bytes?
int RuleCheck(const std::wstring& path)
{
    std::vector<BYTE> f;
    if (!ReadAll(path, f) || f.size() < 16 || memcmp(f.data(), "GPPSO001", 8)) { printf("ERROR not a GPPSO001 file\n"); return 13; }
    std::unordered_map<std::string, std::pair<const BYTE*, UINT32>> shaders;
    std::unordered_map<UINT64, std::pair<const BYTE*, UINT32>> rsb;
    std::vector<std::pair<const BYTE*, UINT32>> pipes;
    for (size_t q = 16; q + 5 <= f.size(); )
    {
        char k = (char)f[q]; UINT32 len = *(const UINT32*)(f.data() + q + 1); const BYTE* p = f.data() + q + 5;
        if (q + 5 + len > f.size()) break;
        if (k == 'S' && len >= 16) shaders[std::string((const char*)p, 16)] = { p + 16, len - 16 };
        else if (k == 'R' && len >= 8) rsb[*(const UINT64*)p] = { p + 8, len - 8 };
        else if (k == 'P' && len >= 4) pipes.push_back({ p + 4, len - 4 });
        q += 5 + len;
    }
    size_t same = 0, diff = 0, ue = 0, other = 0; int shown = 0;
    for (auto& pp : pipes)
    {
        std::vector<Stage> st; UINT64 rh = 0;
        for (size_t q = 0; q + 8 <= pp.second; )
        {
            UINT type = *(const UINT*)(pp.first + q); UINT32 len = *(const UINT32*)(pp.first + q + 4); const BYTE* pay = pp.first + q + 8; q += 8 + len;
            if (type == 0 && len >= 8) rh = *(const UINT64*)pay;
            int fr = type == 1 ? F_VS : type == 2 ? F_PS : type == 5 ? F_GS : type == 6 ? F_CS : type == 24 ? F_AS : type == 25 ? F_MS : -1;
            if (fr < 0 || len < 20 || !*(const UINT32*)(pay + 16)) continue;
            auto it = shaders.find(std::string((const char*)pay, 16));
            if (it != shaders.end()) st.push_back({ fr, it->second.first, it->second.second });
        }
        auto r = rsb.find(rh);
        if (r == rsb.end() || st.empty()) continue;
        std::string mine = RuleRootSignature(st);
        bool eq = mine.size() == r->second.second && !memcmp(mine.data(), r->second.first, mine.size());
        (eq ? same : diff)++;
        if (!eq)
        {
            std::string real = Describe(r->second.first, r->second.second);
            bool engine = real.find("statics 6 ") != std::string::npos;
            (engine ? ue : other)++;
            if (engine && shown < 3) { ++shown; printf("  real %s\n  rule %s\n", real.c_str(), Describe((const BYTE*)mine.data(), (UINT32)mine.size()).c_str()); }
        }
    }
    printf("  misses: %zu with the engine's 6 fixed samplers, %zu from other code (plugins, upscalers)\n", ue, other);
    printf("RULECHECK %zu of %zu pipelines get the game's exact root signature (%.2f%%)\n", same, same + diff, same + diff ? 100.0 * same / (same + diff) : 0.0);
    return 0;
}

} // namespace shaderlib
