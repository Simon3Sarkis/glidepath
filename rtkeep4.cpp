// ============================================================================
//  rtkeep4.cpp - GLIDEPATH 0.7.10: [Shaders] RayTracingKeepPipeline, Unreal Engine 4
// ----------------------------------------------------------------------------
//  The Medium (Unreal Engine 4.25 Plus), 2026-12-13, run 3, mark 4: a 44 ms
//  frame that waited for one new material's ray tracing shader, although the
//  engine's own "don't wait" switch (r.RayTracing.NonBlockingPipelineCreation)
//  was on. The recorded pipelines show why: in that frame a patterned light (a
//  "light function") was unloaded, and the engine's check whether the last
//  pipeline can stand in compares the list of those lights' shaders too. It
//  differed, so the request was made in blocking mode. Cronos has the same
//  thing in Unreal Engine 5 (rtkeep.cpp); the code here is another one.
//
//  The fix: when only that list is different (same ray generation and miss
//  shaders, payload, and the three default hit groups are in the last
//  pipeline - the engine's own checks), the request is made without waiting.
//  The engine then draws with the last finished pipeline, as it does for a new
//  surface material.
//
//  What must not go wrong: this engine gives each light its shader by the
//  light's PLACE in the list, not by looking the shader up. With the last
//  pipeline standing in, the places can be different ones. So while it does,
//  each light's place is translated: its own shader's place in the last
//  pipeline, and a light whose shader isn't in it is left out (its slot stays
//  empty, which Direct3D defines as "no shader runs").
//
//  Found by code: the stretch of the material pipeline function with its check
//  and its request, what that calls, and the light binding function. If any of
//  it looks different, nothing is hooked.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <string.h>
#include "codescan.h"
#pragma intrinsic(_ReturnAddress)

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
typedef BYTE* (__fastcall* PFN_Get)(void* cmdList, BYTE* init, UINT32 flags);     // flags: 1 = don't wait
typedef BYTE* (__fastcall* PFN_BySig)(const BYTE* sig);                           // the cached pipeline of a signature, or NULL
typedef int (__fastcall* PFN_Index)(BYTE* pipeline, BYTE* shader, bool required);
typedef void (__fastcall* PFN_Bind)(void* self, void* cmdList, void* scene, BYTE* pipeline, UINT32 index, UINT32 slot);

static PFN_Log s_log;
static PFN_Get o_Get; static PFN_BySig o_BySig; static PFN_Index s_findHit; static PFN_Bind o_Bind;
static BYTE *s_getRet, *s_sigRet;        // return addresses in the material pipeline function
static double s_freq;
static double Now() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart * 1000.0 / s_freq; }

// The request (FRayTracingPipelineStateInitializer): +0 payload size, +4 flag, +8 ray generation hash, +10h miss hash,
// +18h hit group hash, +20h callable hash (28h bytes: the signature), +28h partial, then {pointer, count} of the ray
// generation +38h, miss +48h, hit group +58h and callable +68h shaders. A shader's hash: 20 bytes at +18h.
static const int MAXC = 64;
struct Names { UINT64 hash; int n; BYTE h[MAXC][20]; };
static Names s_names[32]; static int s_nextName;                 // callable lists asked for lately (render thread only)
static const Names* FindNames(UINT64 hash) { for (const Names& k : s_names) if (k.n > 0 && k.hash == hash) return &k; return NULL; }
static const Names* Remember(const BYTE* init)                   // NULL: can't be told apart by name
{
    const UINT64 hash = *(const UINT64*)(init + 0x20);
    if (const Names* k = FindNames(hash)) return k;
    BYTE** t = *(BYTE***)(init + 0x68); const int n = *(const int*)(init + 0x70);
    if (n < 0 || n > MAXC || (n && !t)) return NULL;
    Names& k = s_names[s_nextName]; s_nextName = (s_nextName + 1) % 32;
    k.hash = hash; k.n = -1;
    for (int i = 0; i < n; ++i) { if (!t[i]) return NULL; memcpy(k.h[i], t[i] + 0x18, 20); }
    k.n = n ? n : 1; if (!n) memset(k.h[0], 0xFF, 20);           // (an empty list: one name nothing has)
    return &k;
}

static thread_local BYTE* t_pipe; static thread_local const BYTE* t_sig;   // the engine's own look for a stand-in, just before its request
static BYTE* s_served; static int s_map[MAXC]; static int s_mapN;          // the pipeline standing in now, and each light's place in it
static double s_t0; static int s_frames, s_episodes; static LONG s_left;

static BYTE* __fastcall h_BySig(const BYTE* sig)
{
    BYTE* p = o_BySig(sig);
    if (_ReturnAddress() == s_sigRet) { t_pipe = p; t_sig = sig; }
    return p;
}
static bool CanStandIn(BYTE* pipe, const BYTE* sig, const BYTE* init)
{
    if (*(const UINT32*)init != *(const UINT32*)sig || init[4] != sig[4] || memcmp(init + 8, sig + 8, 16) != 0 || init[0x28]) return false;
    if (*(const UINT64*)(init + 0x20) == *(const UINT64*)(sig + 0x20)) return false;      // not the lights: the engine has another reason
    BYTE** hit = *(BYTE***)(init + 0x58); const int n = *(const int*)(init + 0x60);
    if (!hit || n < 3) return false;
    for (int i = n - 3; i < n; ++i) if (!hit[i] || s_findHit(pipe, hit[i], false) == -1) return false;
    return true;
}
static BYTE* __fastcall h_Get(void* cmdList, BYTE* init, UINT32 flags)
{
    if (_ReturnAddress() != s_getRet) return o_Get(cmdList, init, flags);
    BYTE* const pipe = t_pipe; const BYTE* const sig = t_sig; t_pipe = NULL; t_sig = NULL;
    const Names* want = Remember(init);
    const Names* have = sig ? FindNames(*(const UINT64*)(sig + 0x20)) : NULL;
    const bool keep = !(flags & 1) && pipe && want && have && want != have && CanStandIn(pipe, sig, init);
    s_served = NULL;
    BYTE* r = o_Get(cmdList, init, keep ? flags | 1 : flags);
    if (keep && !r)
    {
        s_mapN = want->n; int missing = 0;
        for (int i = 0; i < want->n; ++i)
        {
            s_map[i] = -1;
            for (int j = 0; j < have->n && s_map[i] < 0; ++j) if (!memcmp(want->h[i], have->h[j], 20)) s_map[i] = j;
            missing += s_map[i] < 0;
        }
        s_served = pipe;
        if (!s_frames++)
        {
            s_t0 = Now(); s_left = 0;
            if (++s_episodes <= 200) s_log("RTKEEP: %d: light functions changed (%d now, %d of them new) - drawing with the last ray tracing pipeline while the new one is built", s_episodes, want->n, missing);
        }
    }
    else if (r && s_frames)
    {
        if (s_episodes <= 200) s_log("RTKEEP: %d: the new pipeline was ready after %.0f ms; %d frame(s) used the last one instead of waiting (a new light's shader was left out %ld times)", s_episodes, Now() - s_t0, s_frames, s_left);
        s_frames = 0;
    }
    return r;
}
static void __fastcall h_Bind(void* self, void* cmdList, void* scene, BYTE* pipeline, UINT32 index, UINT32 slot)
{
    if (s_served && pipeline == s_served)
    {
        const int j = index < (UINT32)s_mapN ? s_map[index] : -1;
        if (j < 0) { ++s_left; return; }
        index = (UINT32)j;
    }
    o_Bind(self, cmdList, scene, pipeline, index, slot);
}

// the material pipeline function, from its "is there a last pipeline" to what it keeps of the answer (The Medium: exe+0x1939D7E)
static const char SITE[] =
    "8B 05 ?? ?? ?? ?? 4C 8B 6C 24 38 4C 89 65 E8 85 C0 74 23 49 8B 8D C0 15 00 00 48 85 C9 74 17 48 81 C1 20 0D 00 00 E8 ?? ?? ?? ?? 48 8B F8 "
    "8B 05 ?? ?? ?? ?? EB 03 48 8B FB 44 8B FB 85 C0 0F 84 ?? ?? ?? ?? 48 85 FF 0F 84 ?? ?? ?? ?? 49 8B 8D C0 15 00 00 8B 81 20 0D 00 00 39 45 D0 "
    "75 71 0F B6 81 24 0D 00 00 38 45 D4 75 65 48 8B 81 28 0D 00 00 48 39 45 D8 75 58 48 8B 81 30 0D 00 00 48 39 45 E0 75 4B 48 8B 81 40 0D 00 00 "
    "48 39 45 F0 75 3E 48 8D 9D 08 02 00 00 66 0F 1F 84 00 00 00 00 00 48 8B 13 45 33 C0 48 8B CF E8 ?? ?? ?? ?? 83 F8 FF 74 1B 48 83 C3 08 "
    "48 8D 85 20 02 00 00 48 3B D8 75 DD 41 BC 01 00 00 00 45 8B FC EB 06 41 BC 01 00 00 00 48 8B 4D 88 48 8D 55 D0 45 8B C7 E8 ?? ?? ?? ?? "
    "48 89 44 24 40 48 8B D8 48 85 C0 74 31 49 8B 8D C0 15 00 00 48 85 C9 74 2D 0F 28 45 D0 0F 11 81 20 0D 00 00 0F 28 4D E0 0F 11 89 30 0D 00 00 "
    "F2 0F 10 45 F0 F2 0F 11 81 40 0D 00 00 EB 08 48 8B DF 48 89 5C 24 40";
static const int AT_BYSIG = 0x26, AT_HIT = 0xAB, AT_GET = 0xE1;       // the calls in it
static const char GET[] = "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 D0 48 81 EC 30 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 45 20 45 8B E0 48 89 4C 24 58 48 8B DA 48 8B F1 E8 ?? ?? ?? ?? 41 80 E4 01 88 44 24 20";
static const char BYSIG[] = "48 89 5C 24 08 57 48 83 EC 20 48 8B D9 33 FF 48 8D 0D ?? ?? ?? ?? FF 15 ?? ?? ?? ?? 4C 8B C3 48 8D 54 24 38 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 63 44 24 38";
static const char HIT[] = "48 83 EC 28 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 18 0F 10 42 18 8B 41 38 45 33 DB 4C 8B C9 44 8B 52 28 0F 11 04 24 3B 41 64 74 5D 48 63 04 24 4C 8D 41 68 48 8B 49 70 49 63 51 78 48 FF CA";
// the binding function for callable shaders, and the one for miss shaders right after it: the same code but for the kind
static const char BIND[] = "40 53 55 56 57 41 54 41 55 41 57 48 81 EC B0 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 90 00 00 00 66 83 79 72 50 48 8D 79 20 4D 8B E1 4D 8B F8 48 8B EA 76 03 48 8B 3F 48 8B 41 10 48 85 C0 48 0F 45 C8 33 D2 48 8B 19";
// index from [rsp+110h] to +30h, slot from [rsp+118h] to +24h, scene +10h, kind 1 (callable) +18h, pipeline +28h
static const char KIND[] = "8B 84 24 18 01 00 00 89 41 24 8B 84 24 10 01 00 00 89 41 30 4C 89 79 10 48 C7 41 18 01 00 00 00 44 89 69 20 4C 89 61 28";

// f: the request, the cached pipeline of a signature, hit group index, the light binding, the stretch itself.
// NULL, or what is different. (Also called by tools\rtkeep4test.)
const char* RtKeep4Find(BYTE* base, BYTE* (&f)[5])
{
    static char why[120];
    CodeScan c(base);
    BYTE* at[8];
    int n = c.Find(SITE, at, 8);
    if (n != 1) { sprintf_s(why, "the material pipeline's request: %d places", n); return why; }
    f[4] = at[0];
    static const int off[3] = { AT_GET, AT_BYSIG, AT_HIT }; static const char* const pat[3] = { GET, BYSIG, HIT };
    for (int k = 0; k < 3; ++k)
    {
        f[k] = c.Call(f[4] + off[k]);
        if (!f[k] || !c.Is(f[k], pat[k])) { sprintf_s(why, "what it calls (%d) is different", k); return why; }
    }
    n = c.Find(BIND, at, 8); f[3] = NULL;
    for (int i = 0; i < n && i < 8; ++i)
        for (BYTE* p = at[i]; p < at[i] + 0x1E0; ++p)
            if (c.Is(p, KIND)) { if (f[3]) return "the light binding: more than one"; f[3] = at[i]; }
    return f[3] ? NULL : "the light binding is different";
}

void RtKeep4InitAt(BYTE* base, PFN_Log log, PFN_Hook hook)
{
    s_log = log;
    LARGE_INTEGER q; QueryPerformanceFrequency(&q); s_freq = (double)q.QuadPart;
    BYTE* f[5] = {};
    if (const char* why = RtKeep4Find(base, f)) { log("RTKEEP: RayTracingKeepPipeline has no effect: %s", why); return; }
    s_findHit = (PFN_Index)f[2];
    s_getRet = f[4] + AT_GET + 5; s_sigRet = f[4] + AT_BYSIG + 5;
    // the request's look for a stand-in last: without it nothing changes
    const bool ok = hook(f[3], (void*)h_Bind, (void**)&o_Bind) && hook(f[0], (void*)h_Get, (void**)&o_Get) && hook(f[1], (void*)h_BySig, (void**)&o_BySig);
    log("RTKEEP: RayTracingKeepPipeline %s (Unreal Engine 4; request exe+0x%llX, asked at exe+0x%llX)", ok ?
        "on - frames don't wait for a new ray tracing pipeline when a light function comes or goes (needs r.RayTracing.NonBlockingPipelineCreation=1)" : "could not be hooked",
        (unsigned long long)(f[0] - base), (unsigned long long)(f[4] + AT_GET - base));
}
