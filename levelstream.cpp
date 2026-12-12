// ============================================================================
//  levelstream.cpp - GLIDEPATH 0.6.9: [Streaming] time-sliced level streaming
// ----------------------------------------------------------------------------
//  Unreal adds a streamed-in level to the world in slices: UWorld::AddToWorld
//  registers a few components (s.LevelStreamingComponentsRegistrationGranularity),
//  checks the frame's time budget (s.LevelStreamingActorsUpdateTimeLimit) and
//  continues next frame. The budget is switched off - and the slice size set to
//  0 = "every component in one call" - unless ALL of these hold:
//    1. the caller passes bConsiderTimeLimit: ULevelStreaming::UpdateStreamingState
//       passes !bShouldBlockOnLoad;
//    2. the world is a game world;
//    3. the world's bMatchStarted is set ("don't consider the time limit if the
//       match hasn't started, as we need to ensure the levels are fully loaded").
//  Then the whole level registers in one frame, and the render thread adds all
//  of it to the scene in the next (scene info, distance fields, GPU resources).
//  Black Myth: Wukong's first cave crossing (WPR traces, runs 54-55): the load
//  finishes smoothly over ~20 frames, then the game thread registers 7.4 ms of
//  components in one frame and the render thread spends ~30 ms extra adding them.
//
//    [Streaming]
//    TimeSliceBlockingLevels = 1    ; 1. always pass "consider the time limit"
//    TimeSliceBeforeMatchStart = 1  ; 3. skip the bMatchStarted condition
//    LogAddToWorld = 1              ; log AddToWorld calls >= 1 ms: bMatchStarted,
//                                   ;   time, whether the level finished
//
//  Loading screens still finish their levels (a flush keeps calling until
//  done); in gameplay a level now appears over a few frames instead of one.
//  Both places are found by their code (Wukong's build) and changed in memory
//  only; each needs exactly one match, anything else is logged and skipped.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "readable.h"

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
static PFN_Log s_log = NULL;
static LONGLONG s_qpf = 1;

// -1 = any byte
// in ULevelStreaming::UpdateStreamingState: the call World->AddToWorld(Level, Transform, !bShouldBlockOnLoad)
static const short kCall[] = {
    0x45, 0x0F, 0xB6, 0x8C, 0x24, -1, -1, 0x00, 0x00,      // movzx r9d, byte ptr [r12 + flags]
    0x4D, 0x8D, 0x84, 0x24, -1, -1, 0x00, 0x00,            // lea r8, [r12 + LevelTransform]
    0x41, 0xC0, 0xE9, -1,                                  // shr r9b, bit (bShouldBlockOnLoad)
    0x49, 0x8B, 0xCA,                                      // mov rcx, r10 (World)
    0x41, 0xF6, 0xD1,                                      // not r9b
    0x41, 0x80, 0xE1, 0x01,                                // and r9b, 1   <- "mov r9b,1; nop"
    0xE8                                                   // call UWorld::AddToWorld
};
// in UWorld::AddToWorld: bConsiderTimeLimit &= World->bMatchStarted && IsGameWorld()
static const short kMatch[] = {
    0x41, 0xF6, 0x85, -1, -1, 0x00, 0x00, -1,              // test byte ptr [r13 + bMatchStarted byte], mask
    0x0F, 0x29, 0x74, 0x24, -1,                            // movaps [rsp+x], xmm6
    0x0F, 0x29, 0x7C, 0x24, -1,                            // movaps [rsp+x], xmm7
    0x74, -1,                                              // je no_time_limit   <- "nop; nop" (66 90)
    0x45, 0x84, 0xFF, 0x74                                 // test r15b, r15b (IsGameWorld); je no_time_limit
};

static BYTE* FindRaw(BYTE* lo, SIZE_T n, const short* pat, int len, int* hits)
{
    BYTE* hit = NULL; *hits = 0;
    for (SIZE_T i = 0; i + len <= n; ++i)
    {
        if (lo[i] != (BYTE)pat[0]) continue;
        int k = 1;
        for (; k < len; ++k) if (pat[k] >= 0 && lo[i + k] != (BYTE)pat[k]) break;
        if (k == len) { if (!hit) hit = lo + i; ++*hits; }
    }
    return hit;
}
// 0.7.7: only over readable pages (readable.h)
static BYTE* Find(BYTE* lo, SIZE_T n, const short* pat, int len, int* hits)
{
    BYTE* first = NULL; *hits = 0;
    GpForReadable(lo, n, [&](BYTE* p, size_t m) {
        int h = 0; BYTE* f = FindRaw(p, m, pat, len, &h);
        if (f && !first) first = f;
        *hits += h;
    });
    return first;
}
static bool Poke(BYTE* at, const BYTE* b, int n)
{
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, b, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

LONGLONG GpQpc0();   // glidepath.cpp: the hitch log's clock ("HITCH .. ends at N ms")
static double NowMs() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return (q.QuadPart - GpQpc0()) * 1000.0 / s_qpf; }

// ---- AddToWorld log --------------------------------------------------------------------------------------------
typedef void (*PFN_AddToWorld)(void* world, void* level, const void* transform, bool considerTimeLimit);
static PFN_AddToWorld o_AddToWorld = NULL;
static DWORD  s_matchOff = 0; static BYTE s_matchMask = 0;
static volatile LONG s_logged = 0;
static const float* s_limit = NULL; static const float* s_extra = NULL;   // the globals AddToWorld reads its budget from
static const short kLimit[] = { 0xF3, 0x0F, 0x10, 0x35, -1, -1, -1, -1, 0x0F, 0x5A, 0xF6 };   // movss xmm6,[rip+x]; cvtps2pd xmm6,xmm6
static const short kExtra[] = { 0xF3, 0x0F, 0x10, 0x05, -1, -1, -1, -1, 0x0F, 0x5A, 0xC0 };   // movss xmm0,[rip+x]; cvtps2pd xmm0,xmm0
static void h_AddToWorld(void* world, void* level, const void* transform, bool considerTimeLimit)
{
    int match = s_matchOff ? ((*((BYTE*)world + s_matchOff) & s_matchMask) ? 1 : 0) : -1;
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    o_AddToWorld(world, level, transform, considerTimeLimit);
    QueryPerformanceCounter(&b);
    double ms = (b.QuadPart - a.QuadPart) * 1000.0 / s_qpf;
    bool done = (*((BYTE*)level + 0x234) & 2) != 0;   // 0.6.9: the call that finishes a level is always logged (slices under 1 ms are not)
    if ((ms >= 1.0 || done) && InterlockedIncrement(&s_logged) <= 400)
        s_log("STREAMING: at %.1f ms AddToWorld level %p %.2f ms | time limit asked %d, match started %d, budget %.2f + %.2f ms | components all registered %d (level +0x234 = 0x%02X, +0x235 = 0x%02X)",
              NowMs(), level, ms, considerTimeLimit ? 1 : 0, match, s_limit ? *s_limit : -1.f, s_extra ? *s_extra : -1.f, (*((BYTE*)level + 0x234) & 2) ? 1 : 0,
              *((BYTE*)level + 0x234), *((BYTE*)level + 0x235));   // AddToWorld's loop ends on +0x234 bit 2
}

// ULevel::IncrementalUpdateComponents(NumComponentsToUpdate, bRerunConstructionScripts, Context): one registration
// step of AddToWorld's "updating components" loop; the time budget is checked only between steps
typedef void (*PFN_Step)(void* level, int num, bool rerun, void* context);
static PFN_Step o_Step = NULL;
static volatile LONG s_stepLogged = 0;
static void h_Step(void* level, int num, bool rerun, void* context)
{
    double t = NowMs();
    o_Step(level, num, rerun, context);
    double ms = NowMs() - t;
    if (ms >= 0.25 && InterlockedIncrement(&s_stepLogged) <= 4000)
        s_log("STREAMING: at %.1f ms register step level %p, up to %d components: %.2f ms%s", t + ms, level, num, ms,
              (*((BYTE*)level + 0x234) & 2) ? " - level done" : "");
}
static const short kStepCall[] = { 0x4C, 0x8B, 0xCE, 0x45, 0x33, 0xC0, 0x8B, 0xD3, 0x48, 0x8B, 0xCF, 0xE8 };   // mov r9,rsi; xor r8d,r8d; mov edx,ebx; mov rcx,rdi; call

void LevelStreamInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    s_log = log;
    int fixCall  = GetPrivateProfileIntA("Streaming", "TimeSliceBlockingLevels", 0, ini);
    int fixMatch = GetPrivateProfileIntA("Streaming", "TimeSliceBeforeMatchStart", 0, ini);
    int logCalls = GetPrivateProfileIntA("Streaming", "LogAddToWorld", 0, ini);
    if (!fixCall && !fixMatch && !logCalls) return;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpf = f.QuadPart;
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    DWORD t0 = GetTickCount();
    BYTE* call = NULL; int hits = 0;
    for (int s = 0; s < nt->FileHeader.NumberOfSections && !call; ++s)
        if (sec[s].Characteristics & IMAGE_SCN_CNT_CODE)
            call = Find(base + sec[s].VirtualAddress, sec[s].Misc.VirtualSize, kCall, sizeof(kCall) / sizeof(kCall[0]), &hits);
    if (!call || hits != 1)
    {
        log("STREAMING: the AddToWorld call was found %d times (need exactly 1) - [Streaming] not applied", hits);
        return;
    }
    BYTE* e8 = call + 31;
    BYTE* atw = e8 + 5 + *(INT32*)(e8 + 1);   // UWorld::AddToWorld
    // the bMatchStarted test sits within the first ~0x200 bytes of AddToWorld
    int mh = 0; BYTE* match = Find(atw, 0x400, kMatch, sizeof(kMatch) / sizeof(kMatch[0]), &mh);
    if (match && mh == 1) { s_matchOff = *(DWORD*)(match + 3); s_matchMask = match[7]; }
    int lh = 0, xh = 0;
    BYTE* lm = Find(atw, 0x400, kLimit, sizeof(kLimit) / sizeof(kLimit[0]), &lh);
    BYTE* xm = Find(atw, 0x400, kExtra, sizeof(kExtra) / sizeof(kExtra[0]), &xh);
    if (lm && lh == 1) s_limit = (const float*)(lm + 8 + *(INT32*)(lm + 4));
    if (xm && xh == 1) s_extra = (const float*)(xm + 8 + *(INT32*)(xm + 4));
    if (s_limit || s_extra)
        log("STREAMING: AddToWorld's budget globals: time limit exe+0x%llX = %.2f ms, priority extra exe+0x%llX = %.2f ms (now; [UE.Live.Set] changes them later)",
            s_limit ? (unsigned long long)((BYTE*)s_limit - base) : 0ull, s_limit ? *s_limit : -1.f,
            s_extra ? (unsigned long long)((BYTE*)s_extra - base) : 0ull, s_extra ? *s_extra : -1.f);
    log("STREAMING: AddToWorld at exe+0x%llX (called from exe+0x%llX); bMatchStarted test %s (world +0x%X mask 0x%X) - %lu ms",
        (unsigned long long)(atw - base), (unsigned long long)(e8 - base), match && mh == 1 ? "found" : "NOT found",
        s_matchOff, s_matchMask, GetTickCount() - t0);

    if (fixCall)
    {
        static const BYTE movR9b1[4] = { 0x41, 0xB1, 0x01, 0x90 };   // mov r9b, 1 ; nop
        log(Poke(call + 27, movR9b1, 4) ? "STREAMING: TimeSliceBlockingLevels on - block-on-load levels get the time budget too"
                                        : "STREAMING: TimeSliceBlockingLevels - VirtualProtect failed, not applied");
    }
    if (fixMatch)
    {
        static const BYTE nop2[2] = { 0x66, 0x90 };
        if (!s_matchOff) log("STREAMING: TimeSliceBeforeMatchStart - test not found, not applied");
        else log(Poke(match + 18, nop2, 2) ? "STREAMING: TimeSliceBeforeMatchStart on - the time budget no longer waits for bMatchStarted"
                                           : "STREAMING: TimeSliceBeforeMatchStart - VirtualProtect failed, not applied");
    }
    if (logCalls)
    {
        log(hook(atw, (void*)h_AddToWorld, (void**)&o_AddToWorld) ? "STREAMING: LogAddToWorld on - calls of 1 ms or more are logged"
                                                                   : "STREAMING: LogAddToWorld - hooking AddToWorld FAILED");
        int sh = 0; BYTE* sc = Find(atw, 0x600, kStepCall, sizeof(kStepCall) / sizeof(kStepCall[0]), &sh);
        if (sc && sh == 1)
        {
            BYTE* step = sc + 11 + 5 + *(INT32*)(sc + 12);
            log(hook(step, (void*)h_Step, (void**)&o_Step) ? "STREAMING: registration steps of 0.25 ms or more are logged (IncrementalUpdateComponents at exe+0x%llX)"
                                                           : "STREAMING: hooking IncrementalUpdateComponents at exe+0x%llX FAILED", (unsigned long long)(step - base));
        }
        else log("STREAMING: the registration step call was found %d times in AddToWorld - steps not logged", sh);
    }
}
