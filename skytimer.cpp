// GLIDEPATH 0.7.10: [Fix] SkyRecaptureOnChange - The Medium (UE 4.25): no new picture of the sky while the sky is the same.
//
// The game's sky light takes its light from a picture of the sky: the scene drawn six times into a small cube map, with
// the render thread waiting for the GPU after every face and again for the two results. The game's atmosphere controller
// (AMediumAtmosphereCtrl) has two reasons to take a new one: the sky's values changed a lot since the last picture
// (FSkyBoxData::IsDrasticChange), or simply that 3 seconds have passed (SkyRecaptureFrequency, "IsInPlay"). Run 1
// (2026-12-13): a 22-36 ms frame every 3.0 s between 9 ms ones, for as long as the player played.
//
// Here the 3 second timer only counts when the picture could come out different: the sky's values differ from those of the
// last picture (a fifth of what the game calls drastic), the camera moved further than the distance from which on things
// are in the picture at all (SkyDistanceThreshold), or a level was added or removed - then one picture, once the levels have
// stayed the same from one timer to the next. If shaders were being built when a picture was taken (objects waiting for one
// are missing from it), one more follows when they are done. The game's own check for big changes stays as it is.
// Run 2 (2026-12-13) still had five pictures too many: two for 20 m walked with a sky that starts at 150 m, and three
// "once more after a change". How much light each one really changed is now in the log.
//
// No code of the game is changed beyond the hook at the function's start: when the timer is due for nothing, the time of
// the last picture (FLocalSkylightData::LastSkyRecapture) is set to now, so the game's timer starts over.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stddef.h>
#include "readable.h"

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
int PsoStandInsBuilding();                  // pso.cpp: objects not drawn right now because their shaders are being built

static PFN_Log s_log;
static double s_secPerTick;
long long GpQpc0();                        // glidepath.cpp: when Glidepath started, as all times in the log
static double NowMs() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return (q.QuadPart - GpQpc0()) * 1000.0 * s_secPerTick; }

// offsets from the game's own debug file; the code patterns below hold the ones that matter
struct Sky { UINT64 hash; float inner, outer, alpha, sun, colours[12]; int vols, material; };   // FSkyBoxData
static_assert(sizeof(Sky) == 0x50, "FSkyBoxData is 80 bytes");
struct Light                                // FLocalSkylightData
{
    double last;                            // LastSkyRecapture
    float at[3], moved[3];                  // where the last picture was taken | where the component is
    BYTE recapture, known; BYTE pad[6];     // RecaptureSkyLight, LocationUpdated
    Sky then, now;                          // SkyBoxPrevious, SkyBoxNow
};
static_assert(offsetof(Light, recapture) == 0x20 && offsetof(Light, then) == 0x28 && offsetof(Light, now) == 0x78, "FLocalSkylightData");

typedef void (*PFN_Set)(BYTE* ctrl, BYTE* comp, BYTE* set, Light* l, float* loc, BYTE* all, bool hide);
static PFN_Set o_Set;

struct State { Light* l; UINT64 levels, settling; int extra; LONG skipped; double shot; float sh[36]; };
static State s_st[16]; static int s_nst;
static int s_made, s_left;

static State& Get(Light* l)
{
    for (int i = 0; i < s_nst && i < 16; ++i) if (s_st[i].l == l) return s_st[i];
    State& s = s_st[s_nst++ % 16];
    s = {}; s.l = l;
    return s;
}
// the loaded levels of the component's world, as one number (0 = can't tell)
static UINT64 Levels(BYTE* comp)
{
    __try
    {
        BYTE* w = *(BYTE**)(comp + 0xA8);                       // UActorComponent::WorldPrivate
        if (!w) return 0;
        void** d = *(void***)(w + 0x148); const int n = *(int*)(w + 0x150);   // UWorld::Levels
        if (!d || n < 1 || n > 20000) return 0;
        UINT64 h = n;
        for (int i = 0; i < n; ++i) h += (UINT64)d[i] * 0x9E3779B97F4A7C15ull;   // a sum: the order doesn't matter
        return h;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
static bool Rel(float a, float b, float least) { return !(fabsf(a - b) <= 0.02f * max(min(a, b), least)); }   // (true for NaN)
static const char* SkyDiffers(const Sky& a, const Sky& b)
{
    if (a.hash != b.hash || a.vols != b.vols || a.material != b.material) return "another sky";
    if (Rel(a.inner, b.inner, 5) || Rel(a.outer, b.outer, 5) || Rel(a.sun, b.sun, 50) || !(fabsf(a.alpha - b.alpha) <= 0.05f)) return "the sky's brightness changed";
    for (int i = 0; i < 12; ++i) if (!(fabsf(a.colours[i] - b.colours[i]) <= 0.025f)) return "the sky's colours changed";
    return NULL;
}

// the light the component had before its last picture against what that one gave (nine coefficients per colour at +280h)
static bool ReadLight(BYTE* comp, float* sh)
{
    __try { memcpy(sh, comp + 0x280, 36 * sizeof(float)); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static void TellLight(State& s, BYTE* comp, double nowMs)
{
    if (!s.shot || nowMs - s.shot < 1000) return;
    s.shot = 0;
    float n[36]; if (!ReadLight(comp, n)) return;
    float most = 0, size = 1e-6f;
    for (int c = 0; c < 3; ++c) for (int i = 0; i < 9; ++i) { size = max(size, fabsf(s.sh[c * 12 + i])); most = max(most, fabsf(n[c * 12 + i] - s.sh[c * 12 + i])); }
    s_log("SKYTIMER: picture #%d changed the sky's light by %.1f%% (overall %.3f %.3f %.3f, before %.3f %.3f %.3f)", s_made, 100 * most / size, n[0], n[12], n[24], s.sh[0], s.sh[12], s.sh[24]);
}

static void h_Set(BYTE* ctrl, BYTE* comp, BYTE* set, Light* l, float* loc, BYTE* all, bool hide)
{
    const bool flagged = l->recapture != 0, first = !l->known;
    const char* why = NULL; bool due = false;
    State* s = NULL; UINT64 lv = 0; int building = 0; float dist = 0;
    if (set[0] && !hide && ctrl[0x239] && comp[0x228] == 0 && set[1] == 0)   // visible, in play, light from a picture (not from a fixed cube map)
    {
        s = &Get(l);
        lv = Levels(comp);
        TellLight(*s, comp, NowMs());
        LARGE_INTEGER q; QueryPerformanceCounter(&q);
        const double now = q.QuadPart * s_secPerTick + 16777216.0;   // FPlatformTime::Seconds()
        due = l->known && now - l->last > *(float*)(ctrl + 0xB68);
        if (due)
        {
            const float far_ = *(float*)(set + 0x14);                  // SkyDistanceThreshold
            const float dx = loc[0] - l->at[0], dy = loc[1] - l->at[1], dz = loc[2] - l->at[2];
            dist = sqrtf(dx * dx + dy * dy + dz * dz);
            building = PsoStandInsBuilding();
            why = SkyDiffers(l->then, l->now);
            if (!why && !lv) why = "the levels can't be read";
            if (!why && !(dist <= max(far_, 100.f))) why = "moved far";
            if (!why && lv != s->levels && lv == s->settling) why = "a level was added or removed";   // and nothing more since the last timer
            if (!why && s->extra > 0 && (building == 0 || ++s->extra > 10)) why = "once more, the shaders are built";
            s->settling = lv;
            if (!why)
            {
                l->last = now;                                         // the game's timer starts over
                ++s->skipped; ++s_left;
                if (s_left <= 5 || s_left % 50 == 0)
                    s_log("SKYTIMER: sky is the same - no new picture of it (%d left out so far, %d taken; moved %.0f since the last, sky starts at %.0f)", s_left, s_made, dist, far_);
            }
        }
    }
    o_Set(ctrl, comp, set, l, loc, all, hide);
    if (s && !flagged && l->recapture)                                 // a picture will be taken this frame
    {
        ++s_made;
        s->levels = first ? 0 : lv;                                // a new sky light's first picture: one more when its levels are all there
        s->settling = lv;
        s->extra = due && building > 0 && s->extra <= 10 ? 1 : 0;
        s->shot = ReadLight(comp, s->sh) ? NowMs() : 0;
        if (s_made <= 300)
            s_log("SKYTIMER: new picture of the sky #%d at %.0f ms: %s%s (moved %.0f, shaders building %d, %d left out before it)", s_made, NowMs(),
                  why ? why : "the game found a big change", due ? "" : " [not the timer]", dist, building, (int)s->skipped);
        s->skipped = 0;
    }
}

struct Pat { const char* name; BYTE b[24]; int n; };
static const Pat ALSO[] = {
    { "in play",            { 0x45, 0x38, 0xA7, 0x39, 0x02, 0x00, 0x00 }, 7 },                                  // cmp [r15+239h],r12b
    { "3 second timer",     { 0xF3, 0x41, 0x0F, 0x10, 0x87, 0x68, 0x0B, 0x00, 0x00 }, 9 },                      // movss xmm0,[r15+0B68h]
    { "last picture's time",{ 0xF2, 0x0F, 0x5C, 0x0B }, 4 },                                                    // subsd xmm1,[rbx]
    { "sky's values",       { 0x0F, 0x10, 0x43, 0x78, 0x0F, 0x10, 0x8B, 0x88, 0x00, 0x00, 0x00, 0x0F, 0x11, 0x43, 0x28 }, 15 },
    { "place",              { 0xF2, 0x0F, 0x11, 0x43, 0x08 }, 5 },                                              // movsd [rbx+8],xmm0
    { "picture wanted",     { 0x66, 0xC7, 0x43, 0x20, 0x01, 0x01 }, 6 },                                        // mov word [rbx+20h],101h
};
static const BYTE HEAD[24] = { 0x48, 0x8B, 0xC4, 0x57, 0x48, 0x83, 0xEC, 0x70, 0x41, 0x80, 0x38, 0x00, 0x48, 0x8B, 0xFA, 0x48, 0x89, 0x58, 0x08, 0x49, 0x8B, 0xD9, 0x48, 0x89 };

const char* SkyTimerFind(BYTE* base, BYTE** fn)      // NULL or what is wrong
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER sec[256];
    const int nsec = GpReadableSections(base, IMAGE_FIRST_SECTION(nt), nt->FileHeader.NumberOfSections, sec, 256);
    BYTE* hit = NULL; int hits = 0;
    for (int i = 0; i < nsec; ++i)
    {
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) || sec[i].Misc.VirtualSize < 0x800) continue;
        BYTE* p = base + sec[i].VirtualAddress; BYTE* e = p + sec[i].Misc.VirtualSize - 0x600;
        while (p < e && (p = (BYTE*)memchr(p, HEAD[0], e - p)) != NULL) { if (!memcmp(p, HEAD, sizeof(HEAD))) { hit = p; ++hits; } ++p; }
    }
    static char why[120];
    if (hits != 1) { sprintf_s(why, "%d places with its code", hits); return why; }
    for (const Pat& a : ALSO)
    {
        bool ok = false;
        for (BYTE* p = hit; p + a.n <= hit + 0x5C4 && !ok; ++p) ok = !memcmp(p, a.b, a.n);
        if (!ok) { sprintf_s(why, "its code is different: %s", a.name); return why; }
    }
    *fn = hit;
    return NULL;
}
void SkyTimerInitAt(BYTE* base, PFN_Log log, PFN_Hook hook)      // (tools\skytimertest passes an exe it has only mapped)
{
    s_log = log;
    LARGE_INTEGER q; QueryPerformanceFrequency(&q); s_secPerTick = 1.0 / (double)q.QuadPart;
    BYTE* f = NULL;
    if (const char* why = SkyTimerFind(base, &f)) { log("SKYTIMER: SkyRecaptureOnChange has no effect: the game's function was not found (%s)", why); return; }
    const bool ok = hook(f, (void*)h_Set, (void**)&o_Set);
    log("SKYTIMER: SkyRecaptureOnChange %s (game exe +0x%llX)", ok ? "on - a new picture of the sky only when something in it changed" : "could not be hooked", (unsigned long long)(f - base));
}
void SkyTimerInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    if (GetPrivateProfileIntA("Fix", "SkyRecaptureOnChange", 0, ini)) SkyTimerInitAt((BYTE*)GetModuleHandleA(NULL), log, hook);
}
