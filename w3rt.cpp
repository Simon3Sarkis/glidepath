// GLIDEPATH 0.7.2: The Witcher 3 (REDengine 3, DX12 build 5.0.1145604) - ray-tracing frame research.
//
// [Witcher3] RtTimeline = 1: hooks the functions of the ray-tracing part of a frame (list below) and, when the file
// glidepath_w3tl.go appears in the game folder (the bench runner makes it at the start of its measurement), records
// every call's start and end (time-stamp counter, thread, first two arguments) for RtTimelineSec seconds (default 3),
// then writes glidepath_w3timeline.txt and deletes the .go file. Also logs, once, the render-thread number and GPU
// context of the thread that runs the ray-tracing data job. Measurement only: every hook calls the original with
// the same arguments. Every address is checked against the exe's build before anything is hooked.
#include <windows.h>
#include <stdio.h>
#include <intrin.h>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
typedef UINT64 (*Fn8)(UINT64, UINT64, UINT64, UINT64, UINT64, UINT64, UINT64, UINT64);

// cap: what the event's b field holds instead of the 2nd argument
//   1 = the u32 count of the {pointer, count} list the 4th argument points to
//   2 = the 4 ints the 4th argument points to (an RT item: type, list, pass, variant), 16 bits each
//   3 = the 4 ints the 3rd argument points to, 16 bits each
struct Target { DWORD rva; const char* name; int cap; };
static const Target s_targets[] = {
    { 0x1C41270, "RenderFrame" },          // render thread: frame function
    { 0x1C771C0, "RenderScene" },          // render thread: scene part before the RT wait
    { 0x1D05C90, "WaitJob" },              // spin wait on a job counter (arg 2 = handle)
    { 0x1C261A0, "BuildAccel" },           // render thread: BuildAccelerationStructures
    { 0x1C22AD0, "PrepareFrame" },         // frame preparation that launches the RT jobs
    { 0x1D3E4D0, "LaunchJobs" },           // creates the RT task batches
    { 0x1C2B550, "RtData" },               // RT data job (main part)
    { 0x1CAA0E0, "RtDataStartWait" },      // RT data job: first call, waits for an object state 3
    { 0x1C02050, "RtAdvance" },            // RT data job: advance object to state arg2 (3 after the ring, 4 later)
    { 0x1BFD330, "RtBfd330" },
    { 0x1BFD110, "RtItem", 3 },               // sorted item loop: one item
    { 0x1BFD850, "RtMeshItem", 2 },           // mesh item (ring path and sorted loop)
    { 0x1CF0DF0, "RtOtherItem" },          // apex / speedtree item
    { 0x1C2B390, "RtFinish" },             // RT data job: finish part
    { 0x1D6C980, "RtEpilogue" },           // epilogue batch Run
    { 0x1D6D070, "RtDispatch" },           // dispatch batch Run
    { 0x1D6BE30, "NormalBatch" },          // RenderNormalTaskBatch Run (the normal frame's draw recording)
    { 0x1D6AFA0, "NormalEpilogue" },       // RenderNormalEpilogueTaskBatch Run (render thread frame)
    { 0x1C33B40, "NormalRecord" },         // called by the normal batch
    { 0x1D6C0B0, "UberSampleBatch" },      // RenderUberSampleNormalTaskBatch Run
    { 0x1F1CB00, "RtB_Instances" },        // DxRayTracing slot 26 part 1 (this+0xAD00)
    { 0x1EFC440, "RtB_Part2" },            // DxRayTracing slot 26 part 2
    { 0x0510C40, "RtB_510C40" },
    { 0x0510920, "RtB_510920" },
    { 0x1EF8330, "RtB_EF8330" },
    { 0x1F30AB0, "RtB_F30AB0" },
    { 0x1EF09D0, "RtB_CreateBuf" },
    { 0x1EFB0A0, "RtB_Slot27" },
    { 0x1C8DD90, "RtMeshList", 1 },        // RT mesh item, variant 1: one element list (count captured)
    { 0x1C8DCB0, "RtMeshList0", 1 },       // RT mesh item, variant 0: one element list (count captured)
    { 0x1C90A40, "RtMeshList1", 1 },       // RT mesh item, type 1: one element list (count captured)
    { 0x1C01860, "RtStateStep" },          // RT scene object: runs its next state steps (any thread that gets the lock)
    { 0x1CED320, "RtStProximity" },        // state step 1: SpeedTree proximity update
};
static const int NT = sizeof(s_targets) / sizeof(s_targets[0]);

struct Ev { UINT64 tsc, a, b; DWORD tid; WORD id; BYTE exit, cpu; };
static const LONG CAP = 1 << 20;
static Ev* s_ev;
static volatile LONG s_nev;
static volatile LONG s_on;
static Fn8 s_orig[NT];
static PFN_Log s_log;
static BYTE* s_exe;
static DWORD s_tlsIndex;
static char s_dir[MAX_PATH];
static int s_sec = 3;
static volatile LONG s_infoDone;
static volatile LONG s_rtJobs;   // RT data jobs since the last W3RtTakeJobs() (the status file's rt= field)

// GLIDEPATH 0.7.2: RT data jobs run only while the world is drawn (not in the menu, the intro or a loading screen):
// the bench runner reads this per second from glidepath_status.txt to know the game is in play.
long W3RtTakeJobs() { return InterlockedExchange(&s_rtJobs, 0); }

// integer work only, so the hooked function's floating-point arguments and return value stay untouched
static __declspec(noinline) void Rec(int id, int exit, UINT64 a, UINT64 b)
{
    LONG k = InterlockedIncrement(&s_nev) - 1;
    if (k >= CAP) return;
    Ev* e = &s_ev[k];
    unsigned aux = 0;
    e->tsc = __rdtscp(&aux); e->a = a; e->b = b; e->tid = __readgsdword(0x48); e->id = (WORD)id; e->exit = (BYTE)exit;
    e->cpu = (BYTE)(aux & 0xFFF);   // Windows keeps the processor number in TSC_AUX
}

static __declspec(noinline) void Info()
{
    void** arr = (void**)__readgsqword(0x58);
    BYTE* tls = arr ? (BYTE*)arr[s_tlsIndex] : NULL;
    if (!tls) return;
    s_log("W3RT: RT data job on thread %lu: render-thread number %u, GPU context #%d", GetCurrentThreadId(),
          *(USHORT*)(tls + 0x1A0), *(int*)(tls + 0x1D0));
}

template <int I>
static UINT64 Det(UINT64 a, UINT64 b, UINT64 c, UINT64 d, UINT64 e, UINT64 f, UINT64 g, UINT64 h)
{
    if (I == 6)
    {
        InterlockedIncrement(&s_rtJobs);
        if (!s_infoDone && InterlockedExchange(&s_infoDone, 1) == 0) Info();
    }
    if (!s_on) return s_orig[I](a, b, c, d, e, f, g, h);
    UINT64 cb = b;
    if (s_targets[I].cap == 1 && d) cb = *(const DWORD*)(d + 8);
    else if (s_targets[I].cap >= 2)
    {
        const int* v = (const int*)(s_targets[I].cap == 2 ? d : c);
        if (v) cb = (UINT64)(WORD)v[0] | ((UINT64)(WORD)v[1] << 16) | ((UINT64)(WORD)v[2] << 32) | ((UINT64)(WORD)v[3] << 48);
    }
    Rec(I, 0, a, cb);
    UINT64 r = s_orig[I](a, b, c, d, e, f, g, h);
    Rec(I, 1, s_targets[I].cap == 1 ? d : a, cb);
    return r;
}
static void* const s_det[] = { (void*)Det<0>, (void*)Det<1>, (void*)Det<2>, (void*)Det<3>, (void*)Det<4>, (void*)Det<5>,
                               (void*)Det<6>, (void*)Det<7>, (void*)Det<8>, (void*)Det<9>, (void*)Det<10>, (void*)Det<11>,
                               (void*)Det<12>, (void*)Det<13>, (void*)Det<14>, (void*)Det<15>, (void*)Det<16>, (void*)Det<17>,
                               (void*)Det<18>, (void*)Det<19>, (void*)Det<20>, (void*)Det<21>, (void*)Det<22>, (void*)Det<23>,
                               (void*)Det<24>, (void*)Det<25>, (void*)Det<26>, (void*)Det<27>,
                               (void*)Det<28>, (void*)Det<29>, (void*)Det<30>,
                               (void*)Det<31>, (void*)Det<32> };

static void ThreadName(DWORD tid, char* out, size_t n)
{
    _snprintf_s(out, n, _TRUNCATE, "thread %lu", tid);
    typedef HRESULT (WINAPI *PFN_GTD)(HANDLE, PWSTR*);
    static PFN_GTD gtd = (PFN_GTD)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");
    if (!gtd) return;
    HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    if (!h) return;
    PWSTR w = NULL;
    if (SUCCEEDED(gtd(h, &w)) && w && w[0]) WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n, NULL, NULL);
    if (w) LocalFree(w);
    CloseHandle(h);
}

static DWORD WINAPI Recorder(void*)
{
    char go[MAX_PATH], out[MAX_PATH];
    _snprintf_s(go, sizeof(go), _TRUNCATE, "%s\\glidepath_w3tl.go", s_dir);
    _snprintf_s(out, sizeof(out), _TRUNCATE, "%s\\glidepath_w3timeline.txt", s_dir);
    for (;;)
    {
        Sleep(200);
        if (GetFileAttributesA(go) == INVALID_FILE_ATTRIBUTES) continue;
        LARGE_INTEGER qf, q0, q1; QueryPerformanceFrequency(&qf);
        QueryPerformanceCounter(&q0); UINT64 c0 = __rdtsc();
        s_nev = 0; s_on = 1;
        Sleep(s_sec * 1000);
        s_on = 0;
        QueryPerformanceCounter(&q1); UINT64 c1 = __rdtsc();
        Sleep(100);   // let calls in flight finish writing
        double tscPerMs = (double)(c1 - c0) / ((double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart);
        LONG n = s_nev < CAP ? s_nev : CAP;
        FILE* f = NULL;
        if (fopen_s(&f, out, "w") == 0 && f)
        {
            fprintf(f, "# tscPerMs %.3f events %ld%s\n", tscPerMs, n, s_nev > CAP ? " (buffer full)" : "");
            for (int i = 0; i < NT; ++i) fprintf(f, "# fn %d %s witcher3.exe+0x%lX\n", i, s_targets[i].name, s_targets[i].rva);
            DWORD seen[64]; int ns = 0;
            for (LONG k = 0; k < n && ns < 64; ++k)
            {
                bool have = false;
                for (int j = 0; j < ns; ++j) if (seen[j] == s_ev[k].tid) { have = true; break; }
                if (!have) { seen[ns++] = s_ev[k].tid; char nm[64]; ThreadName(s_ev[k].tid, nm, sizeof(nm)); fprintf(f, "# thread %lu %s\n", s_ev[k].tid, nm); }
            }
            for (LONG k = 0; k < n; ++k)
                fprintf(f, "%llu %lu %u %u %llX %llX %u\n", s_ev[k].tsc - c0, s_ev[k].tid, s_ev[k].id, s_ev[k].exit, s_ev[k].a, s_ev[k].b, s_ev[k].cpu);
            fclose(f);
            s_log("W3RT: timeline of %d s written: %ld events -> glidepath_w3timeline.txt", s_sec, n);
        }
        DeleteFileA(go);
    }
}

void W3RtInit(const char* ini, const char* dir, PFN_Log log, PFN_Hook hook)
{
    s_log = log;
    // [Witcher3] InGameSignal = 1: hook only the RT data job, to count it (status file rt=); RtTimeline = 1 hooks all
    bool timeline = GetPrivateProfileIntA("Witcher3", "RtTimeline", 0, ini) > 0;
    bool signal = GetPrivateProfileIntA("Witcher3", "InGameSignal", 0, ini) > 0;
    if (!timeline && !signal) return;
    s_sec = GetPrivateProfileIntA("Witcher3", "RtTimelineSec", 3, ini);
    if (s_sec < 1) s_sec = 1;
    if (s_sec > 20) s_sec = 20;
    strncpy_s(s_dir, sizeof(s_dir), dir, _TRUNCATE);
    s_exe = (BYTE*)GetModuleHandleA("witcher3.exe");
    if (!s_exe) return;
    // this build only: the RT data job's first instructions
    static const BYTE sig[] = { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x50, 0x10, 0x48, 0x89, 0x48, 0x08 };
    if (memcmp(s_exe + 0x1C2B550, sig, sizeof(sig)) != 0) { log("W3RT: witcher3.exe is not build 5.0.1145604 - timeline off"); return; }
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(s_exe + ((IMAGE_DOS_HEADER*)s_exe)->e_lfanew);
    IMAGE_DATA_DIRECTORY d = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (d.VirtualAddress) s_tlsIndex = *(DWORD*)((IMAGE_TLS_DIRECTORY64*)(s_exe + d.VirtualAddress))->AddressOfIndex;
    if (timeline)
    {
        s_ev = (Ev*)VirtualAlloc(NULL, sizeof(Ev) * CAP, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!s_ev) return;
    }
    int ok = 0;
    for (int i = 0; i < NT; ++i)
    {
        if (!timeline && i != 6) continue;   // signal only: the RT data job
        BYTE* t = s_exe + s_targets[i].rva;
        DWORD64 base = 0;
        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)t, &base, NULL);
        if (!rf || (BYTE*)base + rf->BeginAddress != t) { log("W3RT: %s (+0x%lX) is not a function start - not hooked", s_targets[i].name, s_targets[i].rva); continue; }
        if (hook(t, s_det[i], (void**)&s_orig[i])) ++ok;
        else log("W3RT: %s (+0x%lX) could not be hooked", s_targets[i].name, s_targets[i].rva);
    }
    if (!timeline) { log("W3RT: in-game signal on (RT data jobs per second -> glidepath_status.txt rt=)%s", ok ? "" : " - NOT hooked"); return; }
    CreateThread(NULL, 0, Recorder, NULL, 0, NULL);
    log("W3RT: timeline ready, %d of %d functions hooked; records %d s when glidepath_w3tl.go appears", ok, NT, s_sec);
}
