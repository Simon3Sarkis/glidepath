// postmattest <Content\Paks folder> [list.txt] - what uearchive.cpp finds in a UE 4 game's paks: the engine's own shaders (AheadLibrary) and
// the full-screen effects of the game's materials (AheadPostMaterials). list.txt: one line per shader of the latter - V or P, its DXBC digest,
// constant buffers, its materials - to compare with a recording. Only reads; the code itself goes nowhere.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>
#include "../../uearchive.h"
static int Stage(const std::vector<BYTE>& c)      // 0 pixel, 1 vertex, 5 compute, from the code's own version word
{
    UINT32 n; memcpy(&n, &c[28], 4);
    for (UINT32 k = 0; k < n && 36 + (size_t)k * 4 <= c.size(); ++k)
    {
        UINT32 o; memcpy(&o, &c[32 + (size_t)k * 4], 4);
        if ((size_t)o + 12 <= c.size() && (!memcmp(&c[o], "SHEX", 4) || !memcmp(&c[o], "SHDR", 4))) { UINT32 v; memcpy(&v, &c[o + 8], 4); return (int)(v >> 16); }
    }
    return -1;
}
int wmain(int c, wchar_t** v)
{
    if (c < 2) { printf("postmattest <Content\\Paks> [list.txt]\n"); return 2; }
    std::vector<UeShader> a; std::string where, why; int bad = 0;
    for (int k = 0; k < 2; ++k)
    {
        const ULONGLONG t = GetTickCount64();
        const bool ok = k ? UeFullscreenShaders(v[1], a, where, why) : UeGlobalShaders(v[1], a, where, why);
        int st[6] = {}; for (auto& s : a) { int x = Stage(s.code); if (x >= 0 && x < 6) ++st[x]; }
        printf("%s: %s | %zu shaders (%d vertex, %d pixel, %d compute) from %s in %llu ms %s\n", k ? "full-screen effects" : "the engine's own", ok ? "read" : "NOTHING", a.size(), st[1], st[0], st[5], where.c_str(),
               GetTickCount64() - t, why.c_str());
        bad += !ok;
    }
    FILE* f = NULL;
    if (c > 2 && !_wfopen_s(&f, v[2], L"w"))
    {
        for (auto& s : a)
        {
            fprintf(f, "%c ", Stage(s.code) == 1 ? 'V' : 'P'); for (int i = 4; i < 20; ++i) fprintf(f, "%02x", s.code[i]);
            fprintf(f, " %d", s.counts.cbs); for (int m : s.maps) fprintf(f, " %d", m - UE_PROJECT_MAP); fprintf(f, "\n");
        }
        fclose(f);
    }
    return bad;
}
