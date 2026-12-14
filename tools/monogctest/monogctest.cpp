// ============================================================================
//  monogctest.exe - does [Mono] GcLog find the collector's entry in a game, and
//  does its log count right? Offline: the exe is mapped as an image
//  (LoadLibraryEx with DONT_RESOLVE_DLL_REFERENCES: nothing in it runs) and the
//  same code the DLL runs at launch looks for Mono's g_setenv call and for the
//  one function every collection goes through. Nothing is changed in the mapped
//  exe: the hook is a stand-in that only notes the address. Then the detour is
//  called with a stand-in collector (sleeps as long as it is told) to check the
//  lines and the summary.
//
//    monogctest.exe <path\Game.exe> [expected entry, hex offset in the exe]
//  Exit 0: found (and the expected place, when one is given) and the log is
//  right; 1: not found or wrong.
// ============================================================================
#include "../../mono.cpp"
#include <stdarg.h>

LONGLONG GpQpc0() { static LARGE_INTEGER t0; if (!t0.QuadPart) QueryPerformanceCounter(&t0); return t0.QuadPart; }

static std::vector<std::string> g_lines;
static void TLog(const char* f, ...)
{
    char b[1024]; va_list a; va_start(a, f); vsnprintf_s(b, sizeof(b), _TRUNCATE, f, a); va_end(a);
    g_lines.push_back(b); printf("   %s\n", b);
}
static void* g_target = NULL;
static void FakeCollect(size_t ms, int, const char*, int, int)
{   // busy for exactly that long (Sleep is too coarse for 1 ms)
    LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
    do QueryPerformanceCounter(&b); while ((b.QuadPart - a.QuadPart) * 1000 < (LONGLONG)ms * f.QuadPart);
}
static bool FakeHook(void* target, void*, void** orig) { g_target = target; *orig = (void*)FakeCollect; return true; }
static int Count(const char* part) { int n = 0; for (auto& l : g_lines) if (l.find(part) != std::string::npos) ++n; return n; }

int main(int argc, char** argv)
{
    if (argc < 2) { printf("monogctest.exe <path\\Game.exe> [expected entry]\n"); return 2; }
    HMODULE m = LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES);
    if (!m) { printf("couldn't map %s (error %lu)\n", argv[1], GetLastError()); return 2; }
    BYTE* base = (BYTE*)((UINT_PTR)m & ~(UINT_PTR)3);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    int nsec = nt->FileHeader.NumberOfSections;
    s_log = TLog;

    char ini[MAX_PATH]; GetTempPathA(MAX_PATH, ini); strcat_s(ini, "monogctest.ini");
    WritePrivateProfileStringA("Mono", "GcLog", "3", ini);

    BYTE* str = FindData(base, sec, nsec, "MONO_GC_PARAMS");
    void* env = str ? FindSetEnv(base, sec, nsec, str) : NULL;
    if (!env) { printf("no Mono runtime with a g_setenv(\"MONO_GC_PARAMS\") call in this exe\n"); DeleteFileA(ini); return 1; }
    printf("g_setenv call target: exe+0x%llX\n", (unsigned long long)((BYTE*)env - base));
    GcLogInit(ini, base, sec, nsec, (BYTE*)env, FakeHook);
    DeleteFileA(ini);
    if (!g_target) { printf("FAIL: the collector's entry wasn't found\n"); return 1; }
    unsigned long long at = (unsigned long long)((BYTE*)g_target - base);
    printf("collector entry: exe+0x%llX, first bytes:", at);
    for (int i = 0; i < 24; ++i) printf(" %02X", ((BYTE*)g_target)[i]);
    printf("\n");
    int bad = 0;
    if (argc > 2 && strtoull(argv[2], NULL, 16) != at) { printf("FAIL: expected exe+0x%s\n", argv[2]); ++bad; }

    // the detour, with a stand-in collector: 3 minor collections of 5 ms, 1 of 1 ms (under the 3 ms line limit),
    // a major start of 12 ms and its finish of 9 ms
    static const char* nursery = "Nursery full"; static const char* allowance = "Minor allowance"; static const char* finish = "Finish concurrent collection";
    g_lines.clear();
    for (int i = 0; i < 3; ++i) h_collect(5, 0, nursery, 0, 1);
    h_collect(1, 0, nursery, 0, 1);
    h_collect(12, 1, allowance, 0, 1);
    h_collect(9, 0, finish, 0, 1);
    int lines = Count("ms collection ended at");
    GcLogSummary();
    if (lines != 5) { printf("FAIL: %d collection lines, expected 5 (the 1 ms one stays out)\n", lines); ++bad; }
    if (Count("generation 0, \"Nursery full\": 4 collections") != 1) { printf("FAIL: summary of the minor collections\n"); ++bad; }
    if (Count("generation 1, \"Minor allowance\": 1 collections") != 1) { printf("FAIL: summary of the major start\n"); ++bad; }
    if (Count("\"Finish concurrent collection\": 1 collections") != 1) { printf("FAIL: summary of the major finish\n"); ++bad; }
    printf(bad ? "FAILED (%d)\n" : "ok: entry found, 5 lines, summary right\n", bad);
    return bad ? 1 : 0;
}
