// ============================================================================
//  findertest.exe - GLIDEPATH 0.7.7 offline self-test of the game-code finders
// ----------------------------------------------------------------------------
//  Maps a game exe as an image (LoadLibraryEx, DONT_RESOLVE_DLL_REFERENCES:
//  nothing in it runs) and runs the same finders the DLL runs at launch
//  (widgetlog.cpp WidgetFindersTest). With expected.txt, each result is
//  compared with the offsets last confirmed in that game, so a finder that
//  breaks is caught before a build goes into a game.
//
//    findertest.exe <path\Game.exe> [...]          print what is found
//    findertest.exe --check expected.txt <exe>...  compare, exit 1 on a mismatch
//
//  expected.txt: one line per exe file name: <Game.exe> <the printed line>
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <map>

int WidgetFindersTest(BYTE* img, char* out, int cap);   // widgetlog.cpp

// what widgetlog.cpp needs from the rest of the DLL (never called by the finders)
bool DiagnoseOn(const char*) { return false; }
void DiagScreenBuilt(double, double, const char*) {}
bool PreloadNamesReady() { return false; }
bool PreloadDescribeObject(void*, char*, int) { return false; }
bool PreloadObjectsReady() { return false; }
bool PreloadObjectName(void*, wchar_t*, int) { return false; }
bool PreloadSetRoot(void*, bool) { return false; }
bool PreloadObjectAlive(void*) { return false; }
int PreloadFindClasses(const wchar_t* const*, int, void**) { return 0; }
void PreloadWatchPackages(const wchar_t* const*, int) {}
LONG GpSubmits() { return 0; }
LONGLONG GpQpc0() { return 0; }

int main(int argc, char** argv)
{
    std::map<std::string, std::string> want;
    int first = 1;
    if (argc > 3 && !strcmp(argv[1], "--check"))
    {
        FILE* f = NULL;
        if (fopen_s(&f, argv[2], "r") || !f) { printf("can't read %s\n", argv[2]); return 2; }
        char line[1024];
        while (fgets(line, sizeof(line), f))
        {
            char* sp = strchr(line, ' ');
            if (line[0] == '#' || !sp) continue;
            *sp = 0;
            std::string v = sp + 1;
            while (!v.empty() && (v.back() == '\n' || v.back() == '\r')) v.pop_back();
            want[_strlwr(line)] = v;
        }
        fclose(f);
        first = 3;
    }
    int bad = 0;
    for (int i = first; i < argc; ++i)
    {
        HMODULE m = LoadLibraryExA(argv[i], NULL, DONT_RESOLVE_DLL_REFERENCES);
        const char* name = strrchr(argv[i], '\\'); name = name ? name + 1 : argv[i];
        const char* n2 = strrchr(name, '/'); name = n2 ? n2 + 1 : name;
        if (!m) { printf("%s: can't map it (error %lu)\n", name, GetLastError()); ++bad; continue; }
        char out[512];
        WidgetFindersTest((BYTE*)m, out, sizeof(out));
        FreeLibrary(m);
        char low[260]; strcpy_s(low, name); _strlwr_s(low);
        if (want.empty()) printf("%s %s\n", name, out);
        else if (!want.count(low)) printf("%s: no expected line - found %s\n", name, out);
        else if (want[low] != out) { printf("%s: MISMATCH\n  expected %s\n  found    %s\n", name, want[low].c_str(), out); ++bad; }
        else printf("%s: OK\n", name);
    }
    return bad ? 1 : 0;
}
