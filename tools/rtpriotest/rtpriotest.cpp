// ============================================================================
//  rtpriotest.exe - does [Shaders] RayTracingBuildPriority find its place in a
//  game? Offline: the exe is mapped as an image (LoadLibraryEx with
//  DONT_RESOLVE_DLL_REFERENCES: nothing in it runs) and the same code the DLL
//  runs at launch looks for the ray tracing collection build launch and changes
//  it, in this process's private copy only. The file on disk is not touched.
//
//    rtpriotest.exe <path\Game.exe> [level 1-3, default 2]
//  Exit 0: changed (the line says where), 1: nothing found or changed.
// ============================================================================
#include "../../rtnowait.cpp"

int main(int argc, char** argv)
{
    if (argc < 2) { printf("rtpriotest.exe <path\\Game.exe> [level]\n"); return 2; }
    int level = argc > 2 ? atoi(argv[2]) : 2;
    HMODULE m = LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES);
    if (!m) { printf("couldn't map %s (error %lu)\n", argv[1], GetLastError()); return 2; }
    s_base = (BYTE*)((UINT_PTR)m & ~(UINT_PTR)3);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(s_base + ((IMAGE_DOS_HEADER*)s_base)->e_lfanew);
    ReadableSecs(nt);
    s_end = s_base + nt->OptionalHeader.SizeOfImage;
    char info[400] = "";
    int n = PatchBuildPriority(level, info, sizeof(info));
    printf("RayTracingBuildPriority = %d: %s (%d)\n", level, info[0] ? info : "no high-priority collection build launch was found", n);
    if (n > 0)
    {   // read the changed places back
        const char* at = info; int shown = 0;
        while ((at = strstr(at, "exe+0x")) != NULL && shown < 4)
        {
            unsigned long long rva = strtoull(at + 6, NULL, 16); BYTE* p = s_base + rva; at += 6; ++shown;
            printf("   exe+0x%llX:", rva); for (int i = 0; i < 0x30; ++i) printf(" %02X", p[i]); printf("\n");
        }
    }
    return n > 0 ? 0 : 1;
}
