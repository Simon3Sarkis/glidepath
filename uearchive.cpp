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
//  written, and nothing leaves the PC. A compressed entry or an unknown version is left
//  alone. pso.cpp decides what is built (AheadLibrary).
//  Lies of P, 2026-12-13: the pak's index is encrypted, the archive itself isn't. Such a
//  pak is walked from its first file to the next instead (every file has a plain header
//  with its size in front), and the archive is told by what is in it. No key is used.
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

// the project's own shader archive (its materials')
bool IsProjectArchive(const std::string& fn)
{
    size_t sl = fn.rfind('/'); std::string n = sl == std::string::npos ? fn : fn.substr(sl + 1);
    return n.compare(0, 14, "ShaderArchive-") == 0 && n.compare(0, 21, "ShaderArchive-Global-") != 0 && n.size() >= 31 && n.compare(n.size() - 16, 16, ".ushaderbytecode") == 0 &&
        n.find("SM5") != std::string::npos;
}

// An unencrypted file that starts like a shader archive: is it the engine's own (global) one? Without the name, by its
// contents. Lies of P, 2026-12-13: the global one has 305 ray generation shaders, 59 % compute and no shader in two maps;
// the three with the game's materials have none, 10-41 % and 1.3-1.9 uses of each shader.
bool LooksGlobal(HANDLE f, UINT64 at, UINT64 size)
{
    UINT64 q = 0;
    auto count = [&](size_t each, UINT64& from) -> INT64        // an array: how many, where; -1 = it doesn't fit
    {
        UINT32 n = 0;
        if (q + 4 > size || !ReadAt(f, at + q, &n, 4)) return -1;
        q += 4; from = q;
        if (n > (size - q) / each) return -1;
        q += (UINT64)n * each; return n;
    };
    UINT32 ver = 0; UINT64 from = 0, ent = 0; INT64 n, maps = 0, uses = 0; size_t step = 17;
    if (size < 64 || !ReadAt(f, at, &ver, 4)) return false;
    q = 4;
    if (ver == 1) { step = 37; n = count(step, ent); }
    else if (ver == 2)
    {
        maps = count(20, from);
        INT64 hashes = maps < 0 ? -1 : count(20, from), maps2 = hashes < 0 ? -1 : count(16, from);
        n = maps2 < 0 ? -1 : count(step, ent);
        if (n < 0 || maps2 != maps || hashes != n || count(16, from) < 0) return false;
        uses = count(4, from);
        if (uses < 0) return false;
    }
    else return false;
    if (n < 32 || n > 1000000) return false;
    std::vector<BYTE> e((size_t)n * step);
    if (!ReadAt(f, at + ent, e.data(), e.size())) return false;
    INT64 stage[16] = {}; const UINT64 room = size - q;
    for (INT64 i = 0; i < n; ++i)
    {
        const BYTE* x = &e[(size_t)i * step + (ver == 1 ? 20 : 0)];
        UINT64 off; UINT32 sz; memcpy(&off, x, 8); memcpy(&sz, x + 8, 4);
        if (off > room || sz > room - off || x[16] > 15) return false;   // not an archive after all
        ++stage[x[16]];
    }
    const INT64 rayGen = stage[6], hitGroup = stage[8], compute = stage[5];   // EShaderFrequency
    if (rayGen || hitGroup) return rayGen > hitGroup;
    return compute * 100 >= n * 45 && (ver == 1 || (maps <= 2000 && uses * 10 <= n * 11));
}

// A pak whose index is encrypted: from the first file to the next. In front of each file's data: 0, its size in the pak,
// its full size, how it is compressed, a 20-byte hash, the compressed blocks if any, flags (1 = encrypted), block size;
// between files only zeros. 1 = read into out, 0 = not there, -1 = lost the way (why says it).
int WalkPak(HANDLE f, UINT64 end, ULONGLONG until, std::vector<BYTE>& out, std::string& why)
{
    struct Head { UINT64 data, stored, size; bool plain; };
    auto head = [&](UINT64 p, Head& h) -> bool
    {
        BYTE b[64]; const UINT64 fixed = 8 + 8 + 8 + 4 + 20, tail = 1 + 4;
        if (p > end || fixed + tail > end - p || !ReadAt(f, p, b, (size_t)std::min<UINT64>(sizeof(b), end - p))) return false;
        UINT64 zero, full; UINT32 method; memcpy(&zero, b, 8); memcpy(&h.size, b + 8, 8); memcpy(&full, b + 16, 8); memcpy(&method, b + 24, 4);
        static const BYTE none[20] = {};
        if (zero || method > 8 || h.size > end - p || !memcmp(b + 28, none, 20)) return false;
        UINT64 q = fixed; BYTE t[5];
        if (method)
        {
            UINT32 blocks; UINT64 first;
            if (end - p < sizeof(b)) return false;
            memcpy(&blocks, b + 48, 4); memcpy(&first, b + 52, 8);
            q += 4 + 16ull * blocks;
            if (!blocks || blocks > (1u << 20) || first != q + tail || q + tail > end - p || !ReadAt(f, p + q, t, 5)) return false;
        }
        else { if (h.size != full) return false; memcpy(t, b + q, 5); }
        if (t[0] > 7) return false;
        h.plain = !method && !(t[0] & 1);
        h.stored = t[0] & 1 ? (h.size + 15) & ~15ull : h.size;
        h.data = p + q + tail;
        return h.data <= end && h.stored <= end - h.data;
    };
    std::vector<BYTE> z(64 << 10); UINT64 p = 0;
    for (int files = 0; p < end; ++files)
    {
        if (files > 2000000 || GetTickCount64() > until) { why = "the pak's index is encrypted, and looking through the pak took too long"; return -1; }
        Head h;
        if (!head(p, h))
        {
            UINT64 at = p; bool data = false;                    // over the zeros to the next file
            while (at < end && !data)
            {
                size_t n = (size_t)std::min<UINT64>(z.size(), end - at), i = 0;
                if (!ReadAt(f, at, z.data(), n)) return 0;
                while (i < n && !z[i]) ++i;
                at += i; data = i < n;
            }
            if (!data) return 0;                                 // the end
            static const int back[] = { 8, 9, 10, 11, 28 };      // the size's first byte that isn't 0; 28 = the hash of an empty file
            bool found = false;
            for (int k : back) if (at >= p + k && head(at - k, h)) { found = true; break; }
            if (!found) { why = "the pak's index is encrypted, and its files can't be told apart"; return -1; }
        }
        if (h.plain && h.size >= 64 && h.size <= (512u << 20) && LooksGlobal(f, h.data, h.size))
        {
            out.resize((size_t)h.size);
            if (ReadAt(f, h.data, out.data(), out.size())) return 1;
            out.clear();
        }
        p = h.data + h.stored;
    }
    return 0;
}

// finds the global shader archive in one pak: 1 = read into out, 0 = not in this pak, -1 = can't be read (why says it)
// With at: the project's archive instead, and only where it is in the pak (it can be hundreds of MB).
struct Place { UINT64 off = 0, size = 0; };
int FromPak(const wchar_t* path, ULONGLONG until, std::vector<BYTE>& out, std::string& entry, std::string& why, Place* at = NULL)
{
    const auto wanted = at ? IsProjectArchive : IsGlobalArchive; const UINT64 most = at ? 8ull << 30 : 512ull << 20;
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
        if (foot[m - 1])
        {
            if (ver < 8 || ver > 12 || iOff > size || at) { why = "the pak's index is encrypted"; result = -1; break; }
            result = WalkPak(f, iOff, until, out, why);
            if (result == 1) entry = "the global shader archive (found without the pak's index, which is encrypted)";
            else if (!result) why = "the pak's index is encrypted, and no global shader archive was found in it";
            break;
        }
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
                if (!r.ok || !wanted(fn)) continue;
                if (method || (flags & 1)) { why = fn + " is stored compressed or encrypted"; result = -1; break; }
                if (bytes < 64 || bytes > most || off > size || HDR + bytes > size - off) continue;
                if (at) { at->off = off + HDR; at->size = bytes; entry = fn; result = 1; break; }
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
                std::string fn = d.Str(); INT32 packed = d.Get<INT32>();
                if (!wanted(fn)) continue;
                UINT64 off = 0, bytes = 0; bool plain = false;
                if (!DecodeEntry(enc, encSize, packed, off, bytes, plain)) continue;
                if (!plain) { why = fn + " is stored compressed or encrypted"; result = -1; break; }
                if (bytes < 64 || bytes > most || off > size || HDR + bytes > size - off) continue;
                if (at) { at->off = off + HDR; at->size = bytes; entry = dn + fn; result = 1; break; }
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

static std::vector<std::wstring> Paks(const wchar_t* paksDir)      // newest first
{
    std::vector<std::wstring> paks;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((std::wstring(paksDir) + L"\\*.pak").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return paks;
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
    return paks;
}

// a shader as it is stored -> its code and counts
static bool Unpack(const BYTE* p, UINT32 sz, UINT32 full, std::vector<BYTE>& raw, UeShader& s)
{
    if (full < 64 || full > (16u << 20)) return false;
    raw.resize(full);
    if (sz == full) memcpy(raw.data(), p, full);
    else if (!Lz4(p, sz, raw.data(), full) && !Inflate(p, sz, raw.data(), full).Run()) return false;
    size_t k = 0; bool hit = false;                              // the resource table comes first, then the code
    for (; k + 32 <= full && k < 8192; k += 4) if (!memcmp(&raw[k], "DXBC", 4)) { hit = true; break; }
    if (!hit) return false;
    UINT32 len; memcpy(&len, &raw[k + 24], 4);
    if (len < 32 || len > full - k) return false;
    if (!Counts(&raw[k + len], full - k - len, s.counts)) return false;
    s.code.assign(raw.begin() + k, raw.begin() + k + len);
    return true;
}

// One quad over the whole screen: a position per corner comes in (at most a texture coordinate with it), and nothing but the
// position and a texture coordinate goes out. Everything that draws an object has a vertex or instance number, and more outputs.
static bool DrawsFullScreen(const std::vector<BYTE>& c)
{
    const size_t size = c.size(); UINT32 chunks; memcpy(&chunks, &c[28], 4);
    int in = -1, out = -1;
    for (UINT32 k = 0; k < chunks && 36 + (size_t)k * 4 <= size; ++k)
    {
        UINT32 off; memcpy(&off, &c[32 + (size_t)k * 4], 4);
        if ((size_t)off + 16 > size) continue;
        const bool i = !memcmp(&c[off], "ISGN", 4), o = !memcmp(&c[off], "OSGN", 4);
        if (!i && !o) continue;
        UINT32 len, n; memcpy(&len, &c[off + 4], 4); memcpy(&n, &c[off + 8], 4);
        if ((size_t)off + 8 + len > size || n > 8 || 8 + (size_t)n * 24 > len) return false;
        const char* p = (const char*)&c[off + 8];
        for (UINT32 e = 0; e < n; ++e)
        {
            UINT32 name; memcpy(&name, p + 8 + (size_t)e * 24, 4);
            if (name >= len || !memchr(p + name, 0, len - name)) return false;
            if (i ? strcmp(p + name, "ATTRIBUTE") != 0 : _stricmp(p + name, "SV_Position") != 0 && strcmp(p + name, "TEXCOORD") != 0) return false;
        }
        (i ? in : out) = (int)n;
    }
    return in >= 1 && in <= 2 && out >= 1 && out <= 2;
}

static bool FullscreenShaders(const wchar_t* paksDir, std::vector<UeShader>& out, std::string& where, std::string& why)
{
    out.clear(); why.clear();
    Place at; std::string first; std::wstring pak; std::vector<BYTE> none;
    for (auto& p : Paks(paksDir))
    {
        std::string w, e;
        if (FromPak((std::wstring(paksDir) + L"\\" + p).c_str(), 0, none, e, w, &at) == 1) { where = e; pak = std::wstring(paksDir) + L"\\" + p; break; }
        if (first.empty() && !w.empty()) first = w;
    }
    if (pak.empty()) { why = first.empty() ? "no shader archive of the project in the paks" : first; return false; }
    HANDLE f = CreateFileW(pak.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) { why = "the pak can't be opened"; return false; }
    UINT64 q = 0;
    auto arr = [&](size_t each, std::vector<BYTE>* to) -> UINT32
    {
        UINT32 n = 0;
        if (why.size() || q + 4 > at.size || !ReadAt(f, at.off + q, &n, 4)) { why = "the shader archive's index doesn't read"; return 0; }
        q += 4;
        if (n > (at.size - q) / each || (UINT64)n * each > (256u << 20)) { why = "the shader archive's index doesn't read"; return 0; }
        if (to) { to->resize(n * each); if (n && !ReadAt(f, at.off + q, to->data(), to->size())) { why = "the shader archive's index doesn't read"; return 0; } }
        q += (UINT64)n * each; return n;
    };
    UINT32 ver = 0; std::vector<BYTE> mp, ent, ix;
    if (!ReadAt(f, at.off, &ver, 4) || ver != 2) why = "shader archive version " + std::to_string(ver);   // 1 doesn't say which shaders belong together
    q = 4; arr(20, NULL); arr(20, NULL);
    const UINT32 nm = arr(16, &mp), n = arr(17, &ent); arr(16, NULL); const UINT32 ni = arr(4, &ix);
    const UINT64 code = q;
    auto E = [&](UINT32 i, UINT64& off, UINT32& sz, UINT32& full) -> int { const BYTE* e = &ent[17 * (size_t)i]; memcpy(&off, e, 8); memcpy(&sz, e + 8, 4); memcpy(&full, e + 12, 4); return e[16]; };
    std::vector<BYTE> buf, raw;
    auto get = [&](UINT32 i, UeShader& s) -> bool
    {
        UINT64 off; UINT32 sz, full; E(i, off, sz, full);
        if (off > at.size - code || sz > at.size - code - off || sz > (16u << 20) || !sz) return false;
        buf.resize(sz);
        return ReadAt(f, at.off + code + off, buf.data(), sz) && Unpack(buf.data(), sz, full, raw, s);
    };
    if (why.empty())
    {
        std::vector<char> screen(n, 0); int vs = 0;
        for (UINT32 i = 0; i < n; ++i)                           // a full-screen vertex shader is tiny: the others aren't even read
        {
            UINT64 off; UINT32 sz, full; UeShader s;
            if (E(i, off, sz, full) == 0 && full <= 1024 && get(i, s) && DrawsFullScreen(s.code)) { screen[i] = 1; ++vs; }
        }
        std::vector<std::vector<int>> in(n); int maps = 0;
        for (UINT32 m = 0; m < nm; ++m)
        {
            UINT32 from, cnt; memcpy(&from, &mp[16 * (size_t)m], 4); memcpy(&cnt, &mp[16 * (size_t)m + 4], 4);
            if (from > ni || cnt > ni - from) continue;
            std::vector<UINT32> l(cnt); if (cnt) memcpy(l.data(), &ix[4 * (size_t)from], 4 * (size_t)cnt);
            bool any = false; for (UINT32 s : l) any |= s < n && screen[s];
            if (!any) continue;
            ++maps;
            for (UINT32 s : l) if (s < n && (screen[s] || ent[17 * (size_t)s + 16] == 3)) in[s].push_back(UE_PROJECT_MAP + (int)m);
        }
        for (UINT32 i = 0; i < n; ++i)
        {
            UeShader s;
            if (in[i].empty() || out.size() >= 20000 || !get(i, s)) continue;
            s.maps = in[i]; out.push_back(std::move(s));
        }
        where += " (" + std::to_string(maps) + " of " + std::to_string(nm) + " materials, " + std::to_string(vs) + " full-screen vertex shaders)";
        if (out.empty()) why = "no full-screen effect in " + where;
    }
    CloseHandle(f);
    return !out.empty();
}

static bool GlobalShaders(const wchar_t* paksDir, std::vector<UeShader>& out, std::string& where, std::string& why)
{
    out.clear(); why.clear();
    const std::vector<std::wstring> paks = Paks(paksDir);
    if (paks.empty()) { why = "no pak files"; return false; }
    std::vector<BYTE> a; std::string first;
    const ULONGLONG until = GetTickCount64() + 30000;            // for paks with an encrypted index, all together
    for (auto& p : paks)
    {
        std::string w, e;
        int r = FromPak((std::wstring(paksDir) + L"\\" + p).c_str(), until, a, e, w);
        if (r == 1) { where = e; break; }
        if (first.empty() && !w.empty()) first = w;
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
        UeShader s;
        if (off > room || sz > room - off || !Unpack(code + off, sz, full, raw, s)) continue;
        if (!in.empty()) s.maps = in[i];
        out.push_back(std::move(s));                             // every stage: the caller keeps the ones it knows
    }
    if (out.empty()) why = "no shader in the archive could be read";
    return !out.empty();
}

// An archive can take hundreds of MB to read. On a PC without that to spare it is skipped, the game must not go down over it.
static bool Guarded(bool (*read)(const wchar_t*, std::vector<UeShader>&, std::string&, std::string&),
                    const wchar_t* paksDir, std::vector<UeShader>& out, std::string& where, std::string& why)
{
    try { return read(paksDir, out, where, why); }
    catch (const std::exception&) { std::vector<UeShader>().swap(out); why = "not enough free memory to read the shader archive"; return false; }
}
bool UeGlobalShaders(const wchar_t* paksDir, std::vector<UeShader>& out, std::string& where, std::string& why) { return Guarded(GlobalShaders, paksDir, out, where, why); }
bool UeFullscreenShaders(const wchar_t* paksDir, std::vector<UeShader>& out, std::string& where, std::string& why) { return Guarded(FullscreenShaders, paksDir, out, where, why); }
