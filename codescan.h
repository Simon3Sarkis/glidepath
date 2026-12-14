// GLIDEPATH 0.7.10: finding a game's own code by its bytes ("48 8B ?? ..." - ?? is any byte), only in executable pages
// that can be read. rtkeep4.cpp and reflspread.cpp.
#pragma once
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "readable.h"

struct CodeScan
{
    BYTE* base; IMAGE_SECTION_HEADER sec[256]; int nsec;
    BYTE b[512]; bool m[512];
    explicit CodeScan(BYTE* at) : base(at)
    {
        IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(at + ((IMAGE_DOS_HEADER*)at)->e_lfanew);
        nsec = GpReadableSections(at, IMAGE_FIRST_SECTION(nt), nt->FileHeader.NumberOfSections, sec, 256);
    }
    int Parse(const char* s)
    {
        int n = 0;
        for (; *s && n < 512; s += s[2] ? 3 : 2) { m[n] = s[0] != '?'; unsigned v = 0; if (m[n]) sscanf_s(s, "%2x", &v); b[n++] = (BYTE)v; }
        return n;
    }
    bool Same(const BYTE* p, int n) const { for (int i = 0; i < n; ++i) if (m[i] && p[i] != b[i]) return false; return true; }
    bool Code(const BYTE* p, int n) const
    {
        for (int i = 0; i < nsec; ++i)
            if ((sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) && p >= base + sec[i].VirtualAddress && p + n <= base + sec[i].VirtualAddress + sec[i].Misc.VirtualSize) return true;
        return false;
    }
    bool Is(const BYTE* p, const char* s) { const int n = Parse(s); return Code(p, n) && Same(p, n); }
    // how many places have it; the first `max` of them in `at` (the pattern's first byte must not be ??)
    int Find(const char* s, BYTE** at, int max)
    {
        const int n = Parse(s); int hits = 0;
        for (int i = 0; i < nsec; ++i)
        {
            if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) || sec[i].Misc.VirtualSize < (DWORD)n) continue;
            BYTE* p = base + sec[i].VirtualAddress; BYTE* e = p + sec[i].Misc.VirtualSize - n + 1;
            while (p < e && (p = (BYTE*)memchr(p, b[0], e - p)) != NULL) { if (Same(p, n)) { if (hits < max) at[hits] = p; ++hits; } ++p; }
        }
        return hits;
    }
    BYTE* Call(BYTE* p) const { if (*p != 0xE8) return NULL; BYTE* t = p + 5 + *(const INT32*)(p + 1); return Code(t, 16) ? t : NULL; }
    static BYTE* Rip(BYTE* p, int dispAt, int size) { return p + size + *(const INT32*)(p + dispAt); }   // what a [rip+x] instruction points to
};
