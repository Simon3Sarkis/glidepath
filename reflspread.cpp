// ============================================================================
//  reflspread.cpp - GLIDEPATH 0.7.10: [Fix] ReflectionUploadsPerFrame
// ----------------------------------------------------------------------------
//  The Medium (Unreal Engine 4.25 Plus), 2026-12-13, run 3, marks 1 and 3:
//  22-25 ms frames (10 ms is normal there) while a new area loads. In each one
//  the render thread was in UploadReflectionCapture_RenderingThread: a level
//  brings its reflection captures (pictures of the surroundings, about 5 MB
//  each), and the engine uploads every one that arrived in the same frame. Each
//  begins by waiting until the other render thread has done all its work, then
//  48 pieces are copied and the capture's own copy is freed.
//
//  The fix: at most this many in one frame; the others go back to the engine's
//  own waiting list and come in the next frames. Until then a capture isn't
//  used for drawing (the engine skips captures without a picture), for a few
//  frames at the far end of a level that is still loading. A long list gets
//  through in half a second at most, and the first captures of a world (behind
//  a loading screen) all go at once.
//
//  Safe with levels that unload: a capture on the waiting list carries the
//  engine's "needs an upload" mark, and with it the engine takes it off the
//  list itself when the capture is destroyed. Only marked ones are put back.
//
//  The pictures are kept in one big texture that the engine makes again, half as
//  big again, when it is full (89, 133, 200 MB in that run), and each time the
//  render thread waited 3-8 ms for its memory. It now comes from a block of
//  graphics memory the mod has ready ([Fix] Suballocate; glidepath.cpp,
//  GpWholeBlockTexture), if one is.
//
//  Found by code: the function that takes the list's captures (for the list and
//  the way it grows) and the one that uploads them. If either looks different,
//  nothing is hooked.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "codescan.h"

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
struct Arr { BYTE** p; int num, max; };                                                    // TArray<UReflectionCaptureComponent*>
typedef void (__fastcall* PFN_Alloc)(BYTE* scene, Arr* caps, const wchar_t* why, bool verifyOnly);   // FScene::AllocateReflectionCaptures
typedef void (__fastcall* PFN_Grow)(Arr* a, int oldNum);                                   // TArray::ResizeGrow

static PFN_Log s_log; static PFN_Alloc o_Alloc; static PFN_Grow s_grow; static Arr* s_list;
void GpWholeBlockTexture(bool on);                                                          // glidepath.cpp
typedef void (__fastcall* PFN_Store)(BYTE* store); static PFN_Store o_Store;                // FReflectionEnvironmentCubemapArray::InitDynamicRHI
static void __fastcall h_Store(BYTE* store) { GpWholeBlockTexture(true); o_Store(store); GpWholeBlockTexture(false); }
static int s_most = 1, s_batch, s_batches, s_frames;
static const int MARK = 0x238, SLOTS = 0x1440;     // bNeedsRecaptureOrUpload of a capture; how many the scene has room for

static void __fastcall h_Alloc(BYTE* scene, Arr* caps, const wchar_t* why, bool verifyOnly)
{
    const int n = caps ? caps->num : 0;
    int now = n;
    if (!verifyOnly && n > s_most && *(int*)(scene + SLOTS) > 0)
    {
        now = (n + 29) / 30 > s_most ? (n + 29) / 30 : s_most;
        for (int i = now; i < n; ++i) if (!caps->p[i] || !caps->p[i][MARK]) { now = n; break; }
    }
    if (now >= n)
    {
        o_Alloc(scene, caps, why, verifyOnly);
        if (s_batch && n)
        {
            if (++s_batches <= 100) s_log("REFLSPREAD: %d reflection captures of a new area uploaded over %d frames instead of one", s_batch, s_frames + 1);
            s_batch = s_frames = 0;
        }
        return;
    }
    if (!s_batch) s_batch = n;
    ++s_frames;
    caps->num = now;
    o_Alloc(scene, caps, why, verifyOnly);
    caps->num = n;
    // back on the list in reverse: the engine takes them from its end, so the next frame's order is this one's
    for (int i = n - 1; i >= now; --i)
    {
        BYTE* c = caps->p[i];
        if (!c[MARK]) continue;                      // it was also among those just done
        const int at = s_list->num++;
        if (s_list->num > s_list->max) s_grow(s_list, at);
        s_list->p[at] = c;
    }
}

// UReflectionCaptureComponent::UpdateReflectionCaptureContents, where it takes this world's captures off the list (The Medium: exe+0x24EDB09)
static const char TAKE[] =
    "8B 1D ?? ?? ?? ?? 83 EB 01 48 C7 44 24 28 00 00 00 00 48 C7 44 24 30 00 00 00 00 0F 88 ?? ?? ?? ?? 48 63 C3 4C 8D 3C C5 00 00 00 00 8D 43 01 "
    "4D 8B E7 4C 63 F0 49 C1 E6 03 48 8B 05 ?? ?? ?? ?? 49 8B 34 07 48 8B 86 A8 00 00 00 48 85 C0 75 08 48 8B CE E8 ?? ?? ?? ?? 48 3B C7 75 70 "
    "48 63 7C 24 30 8D 47 01 89 44 24 30 3B 44 24 34 7E 0C 8B D7 48 8D 4C 24 28 E8 ?? ?? ?? ?? 48 8B 44 24 28 48 89 34 F8 8B 05 ?? ?? ?? ?? "
    "8B C8 2B CB 83 E9 01 74 21 48 8B 05 ?? ?? ?? ?? 4C 63 C1 49 C1 E0 03 49 8D 14 06 49 8D 0C 04 E8 ?? ?? ?? ?? 8B 05 ?? ?? ?? ?? FF C8 "
    "48 8D 0D ?? ?? ?? ?? 89 05 ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8B 7C 24 38 49 83 EE 08 49 83 EC 08 49 83 EF 08 83 EB 01 0F 89 ?? ?? ?? ??";
static const int AT_LISTNUM = 0x00, AT_LIST = 0x39, AT_GROW = 0x76;
// and where it hands them over: scene->vtable[D0h](captures, reason, verify only)
static const char HAND[] = "48 8B 8F D0 01 00 00 48 8D 54 24 28 44 0F B6 4C 24 20 4D 8B C5 48 8B 01 FF 90 D0 00 00 00";
// FScene::AllocateReflectionCaptures: its beginning, the room it has, the mark it takes off
static const char ALLOC[] =
    "48 8B C4 44 88 48 20 4C 89 40 18 48 89 50 10 48 89 48 08 55 56 41 54 48 8D 68 A8 48 81 EC 40 01 00 00 44 8B 52 08 4C 8B E2 48 8B F1 45 85 D2 0F 8E ?? ?? ?? ?? "
    "48 89 58 E0 4C 89 78 C0 45 33 FF 83 79 08 03 0F 8C ?? ?? ?? ?? 66 0F 6E 0D ?? ?? ?? ?? 45 8D 5F 01 48 89 78 D8 41 8B FF 4C 89 68 D0 45 8D 6F FF 4C 89 70 C8 41 BE 55 01 00 00";
static const char ROOM[] = "44 39 BE 40 14 00 00 7E 32 66 0F 6E C0 0F 5B C0";                                        // cmp [scene+1440h],0
static const char DONE[] = "49 8B 04 24 48 8B 0C 03 48 83 B9 30 02 00 00 00 C6 81 38 02 00 00 00 74 09 48 8B 01 FF 90 D8 02 00 00";   // [capture+238h] = 0

// FReflectionEnvironmentCubemapArray::InitDynamicRHI, which makes the big texture: its beginning, and a plain cube map array
// (no render target, not GPU-written: flags 0Ah) in its description
static const char STORE[] =
    "41 56 48 81 EC B0 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 90 00 00 00 0F B6 41 0C 4C 8B F1 3C 04 75 08 8B 05 ?? ?? ?? ?? EB 03 0F B6 C0 "
    "83 F8 03 0F 8C ?? ?? ?? ?? 8B 41 14 0F BD C8 48 89 9C 24 C8 00 00 00 48 89 AC 24 D0 00 00 00 BD 20 00 00 00 48 89 B4 24 A8 00 00 00";
static const char STORE2[] = "66 C7 44 24 64 01 01 66 89 6C 24 66 48 C7 44 24 6C 0A 00 00 00 E8";
BYTE* ReflStoreFind(BYTE* base)
{
    CodeScan c(base); BYTE* at[2];
    if (c.Find(STORE, at, 2) != 1) return NULL;
    for (BYTE* p = at[0]; p < at[0] + 0x180; ++p) if (c.Is(p, STORE2)) return at[0];
    return NULL;
}

// f: the upload function, the list, the way it grows. NULL, or what is different. (Also called by tools\reflspreadtest.)
const char* ReflSpreadFind(BYTE* base, BYTE* (&f)[3])
{
    static char why[120];
    CodeScan c(base);
    BYTE* at[4];
    int n = c.Find(TAKE, at, 4);
    if (n != 1) { sprintf_s(why, "taking the captures off the list: %d places", n); return why; }
    BYTE* take = at[0]; bool hand = false;
    for (BYTE* p = take; p < take + 0x240 && !hand; ++p) hand = c.Is(p, HAND);
    if (!hand) return "the captures are handed over in another way";
    f[1] = CodeScan::Rip(take + AT_LIST, 3, 7);
    f[2] = c.Call(take + AT_GROW);
    if (!f[2] || CodeScan::Rip(take + AT_LISTNUM, 2, 6) != f[1] + 8) return "the list is different";
    n = c.Find(ALLOC, at, 4);
    if (n != 1) { sprintf_s(why, "the upload function: %d places", n); return why; }
    f[0] = at[0]; bool room = false, done = false;
    for (BYTE* p = f[0]; p < f[0] + 0x7C0; ++p) { if (!room) room = c.Is(p, ROOM); if (!done) done = c.Is(p, DONE); }
    return room && done ? NULL : "the upload function is different";
}
void ReflSpreadInitAt(BYTE* base, int most, PFN_Log log, PFN_Hook hook)
{
    s_log = log; s_most = most;
    BYTE* f[3] = {};
    if (const char* why = ReflSpreadFind(base, f)) { log("REFLSPREAD: ReflectionUploadsPerFrame has no effect: %s", why); return; }
    s_list = (Arr*)f[1]; s_grow = (PFN_Grow)f[2];
    const bool ok = hook(f[0], (void*)h_Alloc, (void**)&o_Alloc);
    log("REFLSPREAD: ReflectionUploadsPerFrame %s (%d a frame, exe+0x%llX)", ok ? "on - a new area's reflection captures are uploaded a few at a time" : "could not be hooked", most, (unsigned long long)(f[0] - base));
    BYTE* st = ok ? ReflStoreFind(base) : NULL;
    if (ok) log("REFLSPREAD: the texture that holds them %s", st && hook(st, (void*)h_Store, (void**)&o_Store) ? "comes from memory made ready ahead" : "is made the normal way (its code is different)");
}
void ReflSpreadInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    const int most = (int)GetPrivateProfileIntA("Fix", "ReflectionUploadsPerFrame", 0, ini);
    if (most > 0) ReflSpreadInitAt((BYTE*)GetModuleHandleA(NULL), most, log, hook);
}
