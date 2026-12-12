// GLIDEPATH 0.7.7: scanning the game's exe only where its pages can be read. Some exes have pages inside their
// sections that are not committed or not readable at startup (S.T.A.L.K.E.R. 2, 2026-12-10: an access violation
// in a section scan 1 s into the launch). widgetlog.cpp has its own copy of the same check.
#pragma once
#include <windows.h>

static inline bool GpPageReadable(DWORD prot)
{
    if (prot & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    return (prot & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

// f(start, size) for each run of committed, readable memory in [p, p + n); neighbouring readable regions are
// one run, so a pattern across a region boundary is still found
template <class F> static void GpForReadable(BYTE* p, size_t n, F f)
{
    BYTE* end = p + n;
    BYTE* run = NULL;
    while (p < end)
    {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(p, &mbi, sizeof(mbi))) break;
        BYTE* rend = (BYTE*)mbi.BaseAddress + mbi.RegionSize;
        if (rend > end) rend = end;
        bool ok = mbi.State == MEM_COMMIT && GpPageReadable(mbi.Protect);
        if (ok && !run) run = p;
        if (!ok && run) { f(run, (size_t)(p - run)); run = NULL; }
        p = rend;
    }
    if (run && p > run) f(run, (size_t)(p - run));
}

// the sections' readable runs as section headers of their own (same characteristics): code that walks
// s_sec / NumberOfSections then reads only what can be read
static inline int GpReadableSections(BYTE* base, const IMAGE_SECTION_HEADER* sec, int nsec, IMAGE_SECTION_HEADER* out, int max)
{
    int n = 0;
    for (int i = 0; i < nsec; ++i)
        GpForReadable(base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, [&](BYTE* p, size_t m) {
            if (n >= max) return;
            out[n] = sec[i];
            out[n].VirtualAddress = (DWORD)(p - base);
            out[n].Misc.VirtualSize = (DWORD)m;
            ++n;
        });
    return n;
}
