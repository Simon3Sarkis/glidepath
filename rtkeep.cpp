// ============================================================================
//  rtkeep.cpp - GLIDEPATH 0.7.9: [Shaders] RayTracingKeepPipeline
// ----------------------------------------------------------------------------
//  Cronos: The New Dawn (Unreal Engine 5), 2026-12-13: 20-40 ms frames while
//  walking around, each with one ray tracing pipeline built on a foreground
//  worker and the RHI thread waiting for it. In two runs every ray tracing
//  pipeline made from scratch in play was one of those frames, and no other
//  frame waited there.
//
//  Why it's made from scratch: the material ray tracing pipeline holds the
//  shaders of every light function material that is LOADED. When one is loaded
//  or unloaded - its light needn't be in view - that list changes, and the
//  engine's check whether the last pipeline can stand in compares the list's
//  hash. So it asks for the new pipeline in blocking mode and the frame waits
//  (9-11 ms when the graphics driver has the parts cached, far more when not),
//  although the last pipeline has all the frame needs. A new surface material
//  doesn't do that: there the last pipeline stays in use until the new one is
//  ready in the background.
//
//  The fix gives light function changes the same treatment. While the new
//  pipeline is being built, the request answers with the last finished one, as
//  long as it has the same ray generation and callable shaders, payload and
//  default hit shaders (the engine's own checks, without the light function
//  list). A light whose function shader isn't in that pipeline yet gets the
//  engine's default miss shader for those frames (the one the engine itself
//  puts in the list's empty places); it only concerns light seen by rays.
//
//  Found by code: one unique stretch of the material pipeline function (its
//  check and its request); everything else is what that stretch calls. If any
//  of it looks different, nothing is hooked.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <string.h>
#include "readable.h"
#pragma intrinsic(_ReturnAddress)

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
typedef void* (__fastcall* PFN_Get)(void* cmdList, BYTE* init, bool nonBlocking);
typedef BYTE* (__fastcall* PFN_BySig)(const BYTE* sig);               // the cached pipeline of a signature, or NULL (marks it used)
typedef int (__fastcall* PFN_Index)(BYTE* pipeline, BYTE* shader, bool required);

static PFN_Log s_log;
static PFN_Get o_Get;
static PFN_BySig s_bySig;
static PFN_Index s_findHit, o_FindMiss;
static BYTE *s_getRet, *s_missRet;       // return addresses in the material pipeline function: its request, its default miss check
static BYTE* volatile s_defMiss;         // the default miss shader
static BYTE* volatile s_served;          // the pipeline a frame is drawn with while the new one is built
static volatile LONG s_subst;            // light function lookups answered with the default miss shader
static double s_freq;
static double Now() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart * 1000.0 / s_freq; }

// The pipeline request (FRayTracingPipelineStateInitializer): +0 attribute size, +4 payload size, +8 flag, +10h ray
// generation hash, +18h miss hash, +20h hit group hash, +28h callable hash (those 30h bytes are the signature the engine
// keeps), +58h miss shaders {pointer, count}, +68h hit groups {pointer, count}; the two default hit groups are the last.
static const int SIG = 0x30;
static BYTE s_sig[SIG]; static bool s_haveSig;       // of the last pipeline that came back (render thread only)
static double s_t0; static int s_frames, s_episodes; static LONG s_subst0;

static bool CanStandIn(BYTE* pipe, const BYTE* init)
{
    // (+9..+Fh are never written by the engine)
    if (memcmp(init, s_sig, 9) != 0 || memcmp(init + 0x10, s_sig + 0x10, 8) != 0 || memcmp(init + 0x28, s_sig + 0x28, 8) != 0) return false;
    BYTE** hit = *(BYTE***)(init + 0x68); const int n = *(const int*)(init + 0x70);
    return hit && n >= 2 && hit[n - 1] && hit[n - 2] && s_findHit(pipe, hit[n - 1], false) != -1 && s_findHit(pipe, hit[n - 2], false) != -1;
}

static void* __fastcall h_Get(void* cmdList, BYTE* init, bool nonBlocking)
{
    if (_ReturnAddress() != s_getRet) return o_Get(cmdList, init, nonBlocking);
    BYTE* keep = NULL;
    if (!nonBlocking && s_haveSig && s_defMiss && memcmp(init + 0x18, s_sig + 0x18, 8) != 0)
    {
        BYTE* p = s_bySig(s_sig);
        if (p && CanStandIn(p, init)) keep = p;
    }
    if (keep) s_served = keep;                       // before anything of this frame can look a shader up in it
    void* r = o_Get(cmdList, init, nonBlocking || keep);
    if (r)
    {
        memcpy(s_sig, init, SIG); s_haveSig = true;
        if (s_frames)
        {
            if (s_episodes <= 200)
                s_log("RTKEEP: %d: the new ray tracing pipeline was ready after %.0f ms; %d frame(s) used the last one instead of waiting (%ld light function lookups answered with the default)",
                      s_episodes, Now() - s_t0, s_frames, s_subst - s_subst0);
            s_frames = 0;
        }
        return r;
    }
    if (!keep) return r;                             // the engine's own stand-in takes over
    if (!s_frames++) { ++s_episodes; s_t0 = Now(); s_subst0 = s_subst; }
    memcpy(init, s_sig, SIG);                        // the caller keeps this as its last pipeline's signature
    return keep;
}

static int __fastcall h_FindMiss(BYTE* pipeline, BYTE* shader, bool required)
{
    const int i = o_FindMiss(pipeline, shader, required);
    if (_ReturnAddress() == s_missRet) { if (i != -1) s_defMiss = shader; return i; }
    if (i == -1 && required && pipeline == s_served && s_defMiss && shader != s_defMiss)
    {
        InterlockedIncrement(&s_subst);
        return o_FindMiss(pipeline, s_defMiss, false);
    }
    return i;
}

// the material pipeline function, from its "is there a last pipeline" to what it does with the answer (Cronos: exe+0x282EE8F)
static const char SITE[] =
    "48 81 C1 28 1A 00 00 E8 ?? ?? ?? ?? 45 32 F6 48 8B D0 48 8B F8 48 85 C0 0F 84 ?? ?? ?? ?? 48 8B 0E 48 85 C9 0F 84 ?? ?? ?? ?? "
    "8B 81 2C 1A 00 00 39 45 44 0F 85 ?? ?? ?? ?? 48 8B 81 38 1A 00 00 48 39 45 50 0F 85 ?? ?? ?? ?? 48 8B 81 40 1A 00 00 48 39 45 58 "
    "0F 85 ?? ?? ?? ?? 48 8B 81 50 1A 00 00 48 39 45 68 75 7C 0F B6 85 58 02 00 00 48 8D 5D C0 88 85 58 02 00 00 0F 1F 84 00 00 00 00 00 "
    "48 8B 13 45 33 C0 48 8B CF E8 ?? ?? ?? ?? 83 F8 FF 74 50 48 83 C3 08 48 8D 45 D0 48 3B D8 75 E0 48 8B 54 24 40 45 33 C0 48 8B CF "
    "E8 ?? ?? ?? ?? 83 F8 FF 74 2E 44 38 B5 58 02 00 00 74 13 45 33 C0 49 8B D5 48 8B CF E8 ?? ?? ?? ?? 83 F8 FF 74 12 41 B6 01 EB 0D "
    "48 8D B7 F0 26 00 00 49 8B FE 45 32 F6 48 8B 4D 80 48 8D 55 40 45 0F B6 C6 E8 ?? ?? ?? ?? 48 89 44 24 40 4C 8B E8 48 85 C0 74 2B "
    "48 8B 0E 48 85 C9 74 2B 0F 28 45 40 0F 11 81 28 1A 00 00 0F 28 4D 50 0F 11 89 38 1A 00 00 0F 28 45 60 0F 11 81 48 1A 00 00 EB 08 "
    "4C 8B EF 48 89 7C 24 40";
static const int AT_BYSIG = 0x07, AT_HIT = 0x8A, AT_MISS = 0xAC, AT_GET = 0xF0;       // the calls in it
static const char GET[] = "48 89 4C 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 E8 48 81 EC 18 01 00 00 48 8B 3D ?? ?? ?? ?? 45 0F B6 F0 48 8B DA 4C 8B E9";
static const char BYSIG[] = "48 89 5C 24 08 57 48 83 EC 20 48 8B D9 33 FF 48 8D 0D ?? ?? ?? ?? FF 15 ?? ?? ?? ?? 48 8B 53 28 4C 8B 43 20";
static const char HIT[] = "40 53 48 83 EC 20 48 8D 59 40 4C 8D 82 88 00 00 00 48 8B CB 8B 92 88 00 00 00 E8";
static const char MISS[] = "40 53 48 83 EC 20 48 8D 99 E0 00 00 00 4C 8D 82 88 00 00 00 48 8B CB 8B 92 88 00 00 00 E8";

static int Parse(const char* s, BYTE* b, bool* m)
{
    int n = 0;
    for (; *s; s += s[2] ? 3 : 2) { m[n] = s[0] != '?'; unsigned v = 0; if (m[n]) sscanf_s(s, "%2x", &v); b[n++] = (BYTE)v; }
    return n;
}
static bool Is(const BYTE* p, const BYTE* b, const bool* m, int n) { for (int i = 0; i < n; ++i) if (m[i] && p[i] != b[i]) return false; return true; }

// f: the request, the cached pipeline of a signature, hit group index, miss shader index, the stretch itself.
// NULL, or what is different. (Also called by tools\rtkeeptest.)
const char* RtKeepFind(BYTE* base, BYTE* (&f)[5])
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER sec[256];
    const int nsec = GpReadableSections(base, IMAGE_FIRST_SECTION(nt), nt->FileHeader.NumberOfSections, sec, 256);
    BYTE b[400]; bool m[400]; const int n = Parse(SITE, b, m);
    BYTE* site = NULL; int hits = 0;
    for (int i = 0; i < nsec; ++i)
    {
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) || sec[i].Misc.VirtualSize <= (DWORD)n) continue;
        BYTE* p = base + sec[i].VirtualAddress; BYTE* e = p + sec[i].Misc.VirtualSize - n;
        while (p < e && (p = (BYTE*)memchr(p, b[0], e - p)) != NULL) { if (Is(p, b, m, n)) { site = p; ++hits; } ++p; }
    }
    static char why[120];
    if (hits != 1) { sprintf_s(why, "the material pipeline's request: %d places", hits); return why; }
    static const int at[4] = { AT_GET, AT_BYSIG, AT_HIT, AT_MISS };
    static const char* const pat[4] = { GET, BYSIG, HIT, MISS };
    for (int k = 0; k < 4; ++k)
    {
        if (site[at[k]] != 0xE8) return "a call isn't where it should be";
        BYTE* t = site + at[k] + 5 + *(const INT32*)(site + at[k] + 1);
        const int c = Parse(pat[k], b, m);
        bool in = false;
        for (int i = 0; i < nsec; ++i)
            in |= (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) && t >= base + sec[i].VirtualAddress && t + c <= base + sec[i].VirtualAddress + sec[i].Misc.VirtualSize;
        if (!in || !Is(t, b, m, c)) { sprintf_s(why, "what it calls (%d) is different", k); return why; }
        f[k] = t;
    }
    f[4] = site;
    return NULL;
}

void RtKeep4InitAt(BYTE* base, PFN_Log log, PFN_Hook hook);     // rtkeep4.cpp: the same for Unreal Engine 4 (The Medium)
const char* RtKeep4Find(BYTE* base, BYTE* (&f)[5]);

void RtKeepInitAt(BYTE* base, PFN_Log log, PFN_Hook hook)
{
    s_log = log;
    LARGE_INTEGER q; QueryPerformanceFrequency(&q); s_freq = (double)q.QuadPart;
    BYTE* f[5] = {};
    if (const char* why = RtKeepFind(base, f)) { log("RTKEEP: RayTracingKeepPipeline has no effect: %s", why); return; }
    s_bySig = (PFN_BySig)f[1]; s_findHit = (PFN_Index)f[2];
    s_getRet = f[4] + AT_GET + 5; s_missRet = f[4] + AT_MISS + 5;
    // the request last: it is what starts using the other
    const bool ok = hook(f[3], (void*)h_FindMiss, (void**)&o_FindMiss) && hook(f[0], (void*)h_Get, (void**)&o_Get);
    log("RTKEEP: RayTracingKeepPipeline %s (request exe+0x%llX, asked at exe+0x%llX)", ok ? "on - frames don't wait for a new ray tracing pipeline when a light function material is loaded or unloaded" : "could not be hooked",
        (unsigned long long)(f[0] - base), (unsigned long long)(f[4] + AT_GET - base));
}

void RtKeepInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    if (GetPrivateProfileIntA("Shaders", "RayTracingKeepPipeline", 0, ini) != 1) return;
    BYTE* base = (BYTE*)GetModuleHandleA(NULL); BYTE* f[5];
    if (RtKeepFind(base, f) && !RtKeep4Find(base, f)) RtKeep4InitAt(base, log, hook);   // only where the other one doesn't fit
    else RtKeepInitAt(base, log, hook);
}
