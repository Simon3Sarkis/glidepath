// ============================================================================
//  uearchive.cpp - GLIDEPATH 0.7.8: the engine's own compute shaders, read from
//  the game's files (Unreal Engine 4 with pak files)
// ----------------------------------------------------------------------------
//  A UE 4 game that ships a pipeline list builds it at the title screen, but the
//  list often leaves out the engine's global compute shaders (lighting, upscaling,
//  post-processing): they are built the moment the first frame of the world needs
//  them, on the thread that feeds the graphics card. FF7 Rebirth, 2026-12-12: 12 of
//  them in one 665 ms frame after loading a save, one more (65 ms) at the first menu.
//  Their code is in <Project>/Content/ShaderArchive-Global-*.ushaderbytecode inside a
//  pak. This file only reads it (the pak's index, then that one entry); nothing is
//  written, and nothing leaves the PC. An encrypted index, a compressed entry or an
//  unknown version is left alone. pso.cpp decides what is built (AheadLibrary).
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <string.h>
#include <stdio.h>
#include <algorithm>
#include <string>
#include <vector>
#include "uearchive.h"

namespace {
// a bounds-checked reader: every read past the end fails instead of running on
struct Rd
{
    const BYTE* b; size_t n, q; bool ok;
    Rd(const BYTE* p, size_t len) : b(p), n(len), q(0), ok(true) {}
    bool Need(size_t k) { if (!ok || k > n - q) { ok = false; return false; } return true; }
    template <class T> T Get() { T v = T(); if (Need(sizeof(T))) { memcpy(&v, b + q, sizeof(T)); q += sizeof(T); } return v; }
    void Skip(size_t k) { if (Need(k)) q += k; }
    const BYTE* Arr(size_t count, size_t each)   // an array in place
    {
        if (!ok || (each && count > (n - q) / each)) { ok = false; return NULL; }
        const BYTE* p = b + q; q += count * each; return p;
    }
    std::string Str()
    {
        INT32 len = Get<INT32>(); std::string s;
        if (!ok || !len) return s;
        if (len > 0 && len < 65536) { const BYTE* p = Arr((size_t)len, 1); if (p) s.assign((const char*)p, (size_t)len - 1); }
        else if (len < 0 && len > -65536)
        {
            const BYTE* p = Arr((size_t)-len, 2);
            if (p) for (INT32 i = 0; i < -len - 1; ++i) { WCHAR c; memcpy(&c, p + 2 * i, 2); s.push_back(c < 128 ? (char)c : '?'); }
        }
        else ok = false;
        return s;
    }
};

bool ReadAt(HANDLE f, UINT64 off, void* out, size_t n)
{
    BYTE* d = (BYTE*)out;
    while (n)
    {
        OVERLAPPED ov = {}; ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
        DWORD want = n > (16u << 20) ? (16u << 20) : (DWORD)n, got = 0;
        if (!ReadFile(f, d, want, &got, &ov) || !got) return false;
        d += got; off += got; n -= got;
    }
    return true;
}

// a pak entry's packed form (FPakFile::DecodePakEntry); only what an uncompressed entry needs
bool DecodeEntry(const BYTE* enc, size_t size, INT32 at, UINT64& off, UINT64& bytes, bool& plain)
{
    if (at < 0 || (size_t)at >= size) return false;
    Rd r(enc + at, size - (size_t)at);
    UINT32 v = r.Get<UINT32>();
    if ((v & 0x3F) == 0x3F) r.Get<UINT32>();
    off = (v >> 31 & 1) ? r.Get<UINT32>() : r.Get<UINT64>();
    bytes = (v >> 30 & 1) ? r.Get<UINT32>() : r.Get<UINT64>();
    plain = (v >> 23 & 0x3F) == 0 && (v >> 22 & 1) == 0;   // stored as is, not encrypted
    return r.ok;
}

// the global shader archive's name, Direct3D only
bool IsGlobalArchive(const std::string& fn)
{
    size_t sl = fn.rfind('/'); std::string n = sl == std::string::npos ? fn : fn.substr(sl + 1);
    return n.compare(0, 21, "ShaderArchive-Global-") == 0 && n.size() >= 37 && n.compare(n.size() - 16, 16, ".ushaderbytecode") == 0 &&
        (n.find("SM5") != std::string::npos || n.find("SM6") != std::string::npos);
}

// finds the global shader archive in one pak: 1 = read into out, 0 = not in this pak, -1 = can't be read (why says it)
int FromPak(const wchar_t* path, std::vector<BYTE>& out, std::string& entry, std::string& why)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    int result = 0;
    do
    {
        LARGE_INTEGER li = {}; GetFileSizeEx(f, &li);
        UINT64 size = (UINT64)li.QuadPart;
        BYTE foot[300];
        if (size < sizeof(foot) || !ReadAt(f, size - sizeof(foot), foot, sizeof(foot))) break;
        int m = -1;
        for (int i = (int)sizeof(foot) - 44; i >= 17; --i) if (*(const UINT32*)(foot + i) == 0x5A6F12E1) { m = i; break; }
        if (m < 0) break;
        UINT32 ver = *(const UINT32*)(foot + m + 4);
        UINT64 iOff = *(const UINT64*)(foot + m + 8), iSize = *(const UINT64*)(foot + m + 16);
        if (foot[m - 1]) { why = "the pak's index is encrypted"; result = -1; break; }
        if (ver < 6 || ver > 12) { why = "pak version " + std::to_string(ver); result = -1; break; }
        if (iSize > (256u << 20) || iOff > size || iSize > size - iOff) break;
        std::vector<BYTE> idx((size_t)iSize);
        if (!ReadAt(f, iOff, idx.data(), idx.size())) break;
        Rd r(idx.data(), idx.size());
        const UINT64 HDR = 8 + 8 + 8 + 4 + 20 + 1 + 4;          // an entry's own header in front of its data
        if (ver < 10)                                            // Unreal 4.20-4.25: every name with its entry, one after the other
        {
            r.Str(); UINT32 n = r.Get<UINT32>();
            for (UINT32 i = 0; i < n && r.ok; ++i)
            {
                std::string fn = r.Str();
                UINT64 off = r.Get<UINT64>(); r.Get<UINT64>(); UINT64 bytes = r.Get<UINT64>();
                UINT32 method = r.Get<UINT32>(); r.Skip(20);
                if (method) r.Arr(r.Get<UINT32>(), 16);          // compressed blocks
                BYTE flags = r.Get<BYTE>(); r.Get<UINT32>();
                if (!r.ok || !IsGlobalArchive(fn)) continue;
                if (method || (flags & 1)) { why = fn + " is stored compressed or encrypted"; result = -1; break; }
                if (bytes < 64 || bytes > (512u << 20) || off > size || HDR + bytes > size - off) continue;
                out.resize((size_t)bytes);
                if (!ReadAt(f, off + HDR, out.data(), out.size())) { out.clear(); continue; }
                entry = fn; result = 1; break;
            }
            break;
        }
        r.Str(); r.Get<UINT32>(); r.Get<UINT64>();               // mount point, entries, path hash seed
        if (r.Get<UINT32>()) r.Skip(8 + 8 + 20);                 // the path hash index
        if (!r.Get<UINT32>()) break;                             // no directory index: names unknown
        UINT64 dOff = r.Get<UINT64>(), dSize = r.Get<UINT64>(); r.Skip(20);
        UINT32 encSize = r.Get<UINT32>();
        const BYTE* enc = r.Arr(encSize, 1);
        if (!r.ok || dSize > (256u << 20) || dOff > size || dSize > size - dOff) break;
        std::vector<BYTE> dir((size_t)dSize);
        if (!ReadAt(f, dOff, dir.data(), dir.size())) break;
        Rd d(dir.data(), dir.size());
        UINT32 dirs = d.Get<UINT32>();
        for (UINT32 i = 0; i < dirs && d.ok && !result; ++i)
        {
            std::string dn = d.Str(); UINT32 files = d.Get<UINT32>();
            for (UINT32 k = 0; k < files && d.ok; ++k)
            {
                std::string fn = d.Str(); INT32 at = d.Get<INT32>();
                if (!IsGlobalArchive(fn)) continue;
                UINT64 off = 0, bytes = 0; bool plain = false;
                if (!DecodeEntry(enc, encSize, at, off, bytes, plain)) continue;
                if (!plain) { why = fn + " is stored compressed or encrypted"; result = -1; break; }
                if (bytes < 64 || bytes > (512u << 20) || off > size || HDR + bytes > size - off) continue;
                out.resize((size_t)bytes);
                if (!ReadAt(f, off + HDR, out.data(), out.size())) { out.clear(); continue; }
                entry = dn + fn; result = 1; break;
            }
        }
    } while (false);
    CloseHandle(f);
    return result;
}

// one LZ4 block into exactly n bytes
bool Lz4(const BYTE* s, size_t sn, BYTE* d, size_t n)
{
    size_t i = 0, o = 0;
    while (i < sn)
    {
        BYTE t = s[i++]; size_t l = t >> 4;
        if (l == 15) { BYTE c; do { if (i >= sn) return false; c = s[i++]; l += c; } while (c == 255); }
        if (l > sn - i || l > n - o) return false;
        memcpy(d + o, s + i, l); i += l; o += l;
        if (i >= sn) break;
        if (sn - i < 2) return false;
        size_t back = s[i] | (size_t)s[i + 1] << 8; i += 2;
        l = t & 15;
        if (l == 15) { BYTE c; do { if (i >= sn) return false; c = s[i++]; l += c; } while (c == 255); }
        l += 4;
        if (!back || back > o || l > n - o) return false;
        for (size_t k = 0; k < l; ++k, ++o) d[o] = d[o - back];
    }
    return o == n;
}

// one zlib stream into exactly n bytes (Unreal 4.2x compresses its shaders this way)
struct Inflate
{
    const BYTE* s; size_t sn, i = 0; UINT32 buf = 0; int cnt = 0; BYTE* d; size_t n, o = 0; bool ok = true;
    struct Huff { UINT16 count[16], sym[288]; };
    Inflate(const BYTE* src, size_t len, BYTE* dst, size_t size) : s(src), sn(len), d(dst), n(size) {}
    UINT32 Bits(int k)
    {
        while (cnt < k) { if (i >= sn) { ok = false; return 0; } buf |= (UINT32)s[i++] << cnt; cnt += 8; }
        UINT32 v = buf & ((1u << k) - 1); buf >>= k; cnt -= k; return v;
    }
    static void Build(Huff& h, const BYTE* len, int num)
    {
        UINT16 at[16] = {}; memset(h.count, 0, sizeof(h.count));
        for (int k = 0; k < num; ++k) ++h.count[len[k]];
        for (int k = 1; k < 15; ++k) at[k + 1] = at[k] + h.count[k];
        for (int k = 0; k < num; ++k) if (len[k]) h.sym[at[len[k]]++] = (UINT16)k;
        h.count[0] = 0;
    }
    int Sym(const Huff& h)
    {
        int code = 0, first = 0, index = 0;
        for (int l = 1; l <= 15; ++l)
        {
            code |= (int)Bits(1); if (!ok) return -1;
            int c = h.count[l];
            if (code - c < first) return h.sym[index + (code - first)];
            index += c; first = (first + c) << 1; code <<= 1;
        }
        ok = false; return -1;
    }
    bool Codes(const Huff& lc, const Huff& dc)
    {
        static const UINT16 LB[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
        static const BYTE LX[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
        static const UINT16 DB[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
        static const BYTE DX[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
        for (;;)
        {
            int y = Sym(lc);
            if (y < 0) return false;
            if (y < 256) { if (o >= n) return false; d[o++] = (BYTE)y; continue; }
            if (y == 256) return true;
            if ((y -= 257) >= 29) return false;
            size_t l = LB[y] + Bits(LX[y]); int ds = Sym(dc);
            if (ds < 0 || ds >= 30) return false;
            size_t back = DB[ds] + Bits(DX[ds]);
            if (!ok || back > o || l > n - o) return false;
            for (; l; --l, ++o) d[o] = d[o - back];
        }
    }
    bool Run()
    {
        if (sn < 6 || (s[0] & 15) != 8 || ((s[0] << 8) | s[1]) % 31 || (s[1] & 32)) return false;
        i = 2;
        for (bool last = false; !last; )
        {
            last = Bits(1) != 0; UINT32 type = Bits(2);
            if (!ok || type == 3) return false;
            if (type == 0)
            {
                buf = 0; cnt = 0;
                if (sn - i < 4) return false;
                size_t l = s[i] | (size_t)s[i + 1] << 8; i += 4;
                if (l > sn - i || l > n - o) return false;
                memcpy(d + o, s + i, l); i += l; o += l; continue;
            }
            Huff lc, dc; BYTE len[320] = {};
            if (type == 1)
            {
                for (int k = 0; k < 288; ++k) len[k] = k < 144 ? 8 : k < 256 ? 9 : k < 280 ? 7 : 8;
                Build(lc, len, 288); for (int k = 0; k < 30; ++k) len[k] = 5; Build(dc, len, 30);
            }
            else
            {
                static const BYTE ORD[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
                int nl = (int)Bits(5) + 257, nd = (int)Bits(5) + 1, nc = (int)Bits(4) + 4;
                if (!ok || nl > 286 || nd > 30) return false;
                for (int k = 0; k < nc; ++k) len[ORD[k]] = (BYTE)Bits(3);
                Huff cl; Build(cl, len, 19); BYTE all[320] = {};
                for (int k = 0; k < nl + nd; )
                {
                    int y = Sym(cl);
                    if (y < 0) return false;
                    if (y < 16) { all[k++] = (BYTE)y; continue; }
                    BYTE v = 0; int rep;
                    if (y == 16) { if (!k) return false; v = all[k - 1]; rep = 3 + (int)Bits(2); }
                    else rep = y == 17 ? 3 + (int)Bits(3) : 11 + (int)Bits(7);
                    if (!ok || k + rep > nl + nd) return false;
                    while (rep--) all[k++] = v;
                }
                Build(lc, all, nl); Build(dc, all + nl, nd);
            }
            if (!Codes(lc, dc)) return false;
        }
        return ok && o == n;
    }
};

// the resource counts the engine keeps after a shader's code ('p' in its optional data, a list that ends with its size)
bool Counts(const BYTE* t, size_t n, UeCounts& c)
{
    if (n < 4) return false;
    INT32 len; memcpy(&len, t + n - 4, 4);
    if (len < 4 || (size_t)len > n) return false;
    const BYTE* p = t + n - len; size_t end = (size_t)len - 4, q = 0; bool have = false;
    while (q + 5 <= end)
    {
        char k = (char)p[q]; UINT32 sz; memcpy(&sz, p + q + 1, 4); q += 5;
        if (sz > end - q) return false;
        if (k == 'p')
        {
            if (sz < 5) return false;
            const BYTE* v = p + q;
            c.samplers = v[1]; c.srvs = v[2]; c.cbs = v[3]; c.uavs = v[4]; c.nSpaces = 0;
            // FF7 Rebirth (40 bytes) also lists the register spaces of unbounded arrays. In the standard 4.27 the five
            // counts are followed by 3 bytes of padding, never set (0x7F in High on Life): not a count
            if (sz > 8 && v[5])
            {
                if (v[5] > 32 || 8u + v[5] > sz) return false;
                c.nSpaces = v[5]; memcpy(c.spaces, v + 8, v[5]);
            }
            have = true;
        }
        if (k == 'v' && sz) c.vendor = true;   // FShaderCodeVendorExtension
        q += sz;
    }
    return have;
}
}

bool UeGlobalShaders(const wchar_t* paksDir, std::vector<UeShader>& out, std::string& where, std::string& why)
{
    out.clear(); why.clear();
    std::vector<std::wstring> paks;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((std::wstring(paksDir) + L"\\*.pak").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) { why = "no pak files"; return false; }
    do { paks.push_back(fd.cFileName); } while (FindNextFileW(h, &fd));
    FindClose(h);
    // a patch pak (_P, _1_P, _2_P ...) replaces what the ones before it hold: newest first
    auto patch = [](const std::wstring& n) -> int
    {
        if (n.size() < 6 || _wcsicmp(n.c_str() + n.size() - 6, L"_P.pak") != 0) return 0;
        size_t e = n.size() - 6, b = e;
        while (b > 0 && n[b - 1] >= L'0' && n[b - 1] <= L'9') --b;
        return b < e && b > 0 && n[b - 1] == L'_' ? 2 + _wtoi(n.c_str() + b) : 1;
    };
    std::stable_sort(paks.begin(), paks.end(), [&](const std::wstring& x, const std::wstring& y) { return patch(x) > patch(y); });
    std::vector<BYTE> a; std::string first;
    for (auto& p : paks)
    {
        std::string w, e;
        int r = FromPak((std::wstring(paksDir) + L"\\" + p).c_str(), a, e, w);
        if (r == 1) { where = e; break; }
        if (r < 0 && first.empty()) first = w;
    }
    if (a.empty()) { why = first.empty() ? "no global shader archive in the paks" : first; return false; }

    Rd r(a.data(), a.size());
    UINT32 ver = r.Get<UINT32>();
    if (ver != 1 && ver != 2) { why = "shader archive version " + std::to_string(ver); return false; }
    UINT32 n = 0; const BYTE* ent = NULL; size_t step = 17;
    std::vector<std::vector<int>> in;                            // shader -> the maps it is in
    if (ver == 1)                                                // Unreal 4.2x: each shader's hash and entry together, then the code
    {
        step = 37; n = r.Get<UINT32>(); ent = r.Arr(n, step);
        if (ent) ent += 20;
    }
    else
    {
        r.Arr(r.Get<UINT32>(), 20);                              // shader map hashes
        r.Arr(r.Get<UINT32>(), 20);                              // shader hashes
        UINT32 nm = r.Get<UINT32>(); const BYTE* mp = r.Arr(nm, 16);   // shader maps: first index, how many, ...
        n = r.Get<UINT32>(); ent = r.Arr(n, step);               // offset, size, uncompressed size, frequency
        r.Arr(r.Get<UINT32>(), 16);                              // preload entries
        UINT32 ni = r.Get<UINT32>(); const BYTE* ix = r.Arr(ni, 4);    // shader indices
        if (r.ok && mp && ix)
        {
            in.resize(n);
            for (UINT32 m = 0; m < nm; ++m)
            {
                UINT32 from, cnt; memcpy(&from, mp + 16 * (size_t)m, 4); memcpy(&cnt, mp + 16 * (size_t)m + 4, 4);
                if (from > ni || cnt > ni - from) continue;
                for (UINT32 k = 0; k < cnt; ++k) { UINT32 s; memcpy(&s, ix + 4 * ((size_t)from + k), 4); if (s < n) in[s].push_back((int)m); }
            }
        }
    }
    if (!r.ok || !ent) { why = "the shader archive's index doesn't read"; return false; }
    const BYTE* code = a.data() + r.q; size_t room = a.size() - r.q;
    std::vector<BYTE> raw;
    for (UINT32 i = 0; i < n; ++i)
    {
        UINT64 off; UINT32 sz, full; const BYTE* e = ent + step * i;
        memcpy(&off, e, 8); memcpy(&sz, e + 8, 4); memcpy(&full, e + 12, 4);
        if (off > room || sz > room - off || full < 64 || full > (16u << 20)) continue;
        raw.resize(full);
        if (sz == full) memcpy(raw.data(), code + off, full);
        else if (!Lz4(code + off, sz, raw.data(), full) && !Inflate(code + off, sz, raw.data(), full).Run()) continue;
        size_t k = 0; bool hit = false;                          // the resource table comes first, then the code
        for (; k + 32 <= full && k < 8192; k += 4) if (!memcmp(&raw[k], "DXBC", 4)) { hit = true; break; }
        if (!hit) continue;
        UINT32 len; memcpy(&len, &raw[k + 24], 4);
        if (len < 32 || len > full - k) continue;
        UeShader s;
        if (!Counts(&raw[k + len], full - k - len, s.counts)) continue;
        s.code.assign(raw.begin() + k, raw.begin() + k + len);
        if (!in.empty()) s.maps = in[i];
        out.push_back(std::move(s));                             // every stage: the caller keeps the ones it knows
    }
    if (out.empty()) why = "no shader in the archive could be read";
    return !out.empty();
}
