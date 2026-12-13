// GLIDEPATH 0.7.9: [Fix] SkyLightNoWait - Unreal's sky light captures without stopping for the GPU.
//
// When a game asks for a new sky light capture (USkyLightComponent::RecaptureSky, or a level with a sky light of its own
// streams in), the render thread draws the sky into a small cube map and then needs two tiny results of it back on the
// CPU: one average brightness and the nine light coefficients (spherical harmonics). The engine reads each with
// ReadSurfaceFloatData, which waits until the GPU has finished EVERYTHING handed to it so far (RHIBlockUntilGPUIdle).
// With the GPU busy that is the rest of the frame before: the frames then come 10-17 ms late. In Cronos (run of
// 2026-12-13, 0.7.8) these were the 27-39 ms frames at 133.4, 133.7, 137.3, 137.5, 174.3, 191.6 and 200.1 s - five of the
// player's eight marks - and the same places in the cold run before it.
//
// Here the copy to the CPU is still made, but nobody waits for it: the light coefficients the sky light had so far (or the
// ones last on screen, for a brand new sky light) stay in use for the 1-3 frames the GPU needs, and the new ones replace
// them as soon as they are there. The cube map itself (reflections) is new at once, as before.
//
// How the late values get in: the component the engine reads them from may be gone by then, so it is never written later.
// Instead the coefficients left in it carry a number in their lowest bits (an error of ~1e-6 of the value); the engine
// hands them on to the render thread's copy, and that copy is read once per frame by the one function that uploads them
// (the buffer SkyIrradianceEnvironmentMap). That function is hooked: coefficients with a known number are replaced by the
// real ones there, every time they turn up again.
//
// It only starts after a check on real data: one capture done the normal way has to give, from our own look at the
// readback buffer, exactly the engine's values, and exactly those have to turn up in the upload function.
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "readable.h"

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
static PFN_Log s_log;

__declspec(thread) int t_skyCapture;        // 0 no, 1 normal capture being checked, 2 capture without the wait
static __declspec(thread) ID3D12Resource* t_buf;
static __declspec(thread) UINT16* t_map;
static __declspec(thread) int t_skipped;
static __declspec(thread) BYTE* t_obj;      // the engine's object around t_buf (FD3D12Resource), kept alive by us

static double s_freq;
static double Now() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart * 1000.0 / s_freq; }

static const int NCOEF = 9;                 // per colour; FSHVectorRGB3: 12 floats per colour, 9 used
static const UINT16 EMPTY = 0xFFFF;         // what the buffer is filled with: a NaN no render target write leaves

struct Entry
{
    float key[6];                           // the first 6 red coefficients as left in the component (with the number in them)
    float base[36], final[36];
    int state;                              // 0 free, 1 waiting for the GPU, 2 ready, 3 given up
    ID3D12Resource* buf; UINT16* map; BYTE* obj;
    UINT16 last[NCOEF * 4]; int same;
    double t0; int reads;
};
static const int NENT = 1024;
static Entry s_e[NENT];
static int s_next, s_waiting; static unsigned s_num;
static SRWLOCK s_lock = SRWLOCK_INIT;
static float s_shown[36]; static bool s_haveShown;
static float s_check[36]; static bool s_checkSet; static int s_checkReads;
static bool s_bufOk, s_showOk, s_off;
static float s_avg; static bool s_haveAvg;
static int s_nSync, s_nFast, s_nDone; static double s_syncMs;

static float Half(UINT16 h)
{
    UINT32 m = (UINT32)(h & 0x7FFF) << 13, e = m & 0x0F800000; union { UINT32 u; float f; } v;
    v.u = m + 0x38000000;
    if (e == 0x0F800000) v.u = m + 0x70000000;
    else if (!e) { v.u = m + 0x38800000; v.f -= 6.10351562e-05f; }
    v.u |= (UINT32)(h & 0x8000) << 16;
    return v.f;
}
static void Coefs(const UINT16* px, float* sh)
{
    memset(sh, 0, 36 * sizeof(float));
    for (int i = 0; i < NCOEF; ++i) for (int c = 0; c < 3; ++c) sh[c * 12 + i] = Half(px[i * 4 + c]);
}
static bool Same(const float* a, const float* b)
{
    for (int c = 0; c < 3; ++c) if (memcmp(a + c * 12, b + c * 12, NCOEF * sizeof(float))) return false;
    return true;
}
static bool Zero(const float* a)
{
    for (int c = 0; c < 3; ++c) for (int i = 0; i < NCOEF; ++i) if (a[c * 12 + i] != 0) return false;
    return true;
}
static void Put(float* dst, const float* src) { for (int c = 0; c < 3; ++c) memcpy(dst + c * 12, src + c * 12, NCOEF * sizeof(float)); }
static Entry* Find(const float* sh)
{
    for (int i = 0; i < NENT; ++i) if (s_e[i].state && s_e[i].key[0] == sh[0] && !memcmp(s_e[i].key, sh, sizeof(s_e[i].key))) return &s_e[i];
    return NULL;
}
// the capture's number: 4 bits in each of the first 6 red coefficients
static void Tag(float* sh, unsigned n)
{
    for (int i = 0; i < 6; ++i) { UINT32 u; memcpy(&u, sh + i, 4); u = (u & ~15u) | ((n >> (i * 4)) & 15); memcpy(sh + i, &u, 4); }
}

// With the GPU idle the engine frees the copy's buffer at once, on the CPU. Without the wait the copy may not even have
// been handed in yet, so the engine's object keeps one more reference (its counter at +8) until the values are there, and
// is then freed the way ReadSurfaceFloatData does it (the function table's first entry, with 1).
static void FreeObj(BYTE* o)
{
    if (o && InterlockedExchangeAdd((volatile LONG*)(o + 8), -1) == 1) (*(void (***)(BYTE*, int))o)[0](o, 1);
}
static void Drop(Entry& e)
{
    if (e.buf) { e.buf->Unmap(0, NULL); e.buf->Release(); }
    FreeObj(e.obj);
    e.buf = NULL; e.map = NULL; e.obj = NULL;
}
struct Kept { ID3D12Resource* buf; UINT16* map; BYTE* obj; int seen; };   // brightness copies: only waited for to be freed
static Kept s_kept[64];
static void Keep()
{
    for (Kept& k : s_kept) if (!k.buf) { k.buf = t_buf; k.map = t_map; k.obj = t_obj; k.seen = 0; t_buf = NULL; t_map = NULL; t_obj = NULL; return; }
    t_buf = NULL; t_map = NULL; t_obj = NULL;   // 64 on their way: never freed rather than too early
}
static void PollKept()
{
    for (Kept& k : s_kept) if (k.buf && *(volatile UINT16*)k.map != EMPTY && ++k.seen > 2)
    {
        k.buf->Unmap(0, NULL); k.buf->Release(); FreeObj(k.obj); k.buf = NULL;
    }
}

// The copy's buffer, seen when it is made on the capturing thread (glidepath.cpp's creation hooks).
void SkyLightBuffer(const D3D12_HEAP_PROPERTIES* hp, void* obj)
{
    if (!t_skyCapture || t_buf || !hp || hp->Type != D3D12_HEAP_TYPE_READBACK || !obj) return;
    ID3D12Resource* r = NULL;
    if (FAILED(((IUnknown*)obj)->QueryInterface(IID_PPV_ARGS(&r))) || !r) return;
    void* p = NULL;
    if (r->GetDesc().Width < NCOEF * 8 || FAILED(r->Map(0, NULL, &p)) || !p) { r->Release(); return; }
    for (int i = 0; i < NCOEF * 4; ++i) ((volatile UINT16*)p)[i] = EMPTY;
    t_buf = r; t_map = (UINT16*)p;
}
static void FreeT() { if (t_buf) { t_buf->Unmap(0, NULL); t_buf->Release(); } FreeObj(t_obj); t_buf = NULL; t_map = NULL; t_obj = NULL; }

// ---- the two passes that read back, the wait, and the per-frame upload ----
typedef void (*PFN_Pass)(BYTE* pass, void* cmd);
typedef void (*PFN_Idle)(void* rhi);
typedef void* (*PFN_Upload)(void* builder, void* flags, BYTE* sky, void* ref);
static PFN_Pass o_Irr, o_Avg; static PFN_Idle o_Idle; static PFN_Upload o_Upload;

static void h_Idle(void* rhi)
{
    if (t_skyCapture == 2 && t_buf && !t_obj)
    {
        // the caller (ReadSurfaceFloatData) holds the buffer's object in rbx, its Direct3D resource at +20h: only if that is
        // our buffer the wait is left out
        CONTEXT c; RtlCaptureContext(&c);
        DWORD64 ib = 0, est = 0; void* hd = NULL;
        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(c.Rip, &ib, NULL);
        if (rf)
        {
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, c.Rip, rf, &c, &hd, &est, NULL);
            BYTE* o = (BYTE*)c.Rbx;
            MEMORY_BASIC_INFORMATION mbi;
            if (o && !((UINT_PTR)o & 7) && VirtualQuery(o, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT && GpPageReadable(mbi.Protect) &&
                o + 0x28 <= (BYTE*)mbi.BaseAddress + mbi.RegionSize && *(void**)(o + 0x20) == (void*)t_buf && *(LONG*)(o + 8) > 0)
            {
                InterlockedIncrement((volatile LONG*)(o + 8));
                t_obj = o; ++t_skipped;
                return;
            }
        }
        static volatile LONG told;
        if (InterlockedIncrement(&told) <= 3) s_log("SKY: the engine's buffer object was not recognized - waited for the GPU");
    }
    o_Idle(rhi);
}

static void h_Avg(BYTE* pass, void* cmd)
{
    float* out = *(float**)(pass + 0x1C0);
    bool fast = s_bufOk && s_showOk && !s_off && s_haveAvg && s_haveShown;
    if (!fast) { o_Avg(pass, cmd); s_avg = *out; s_haveAvg = true; return; }
    float old = *out != 0 ? *out : s_avg;
    t_skyCapture = 2; t_buf = NULL; t_obj = NULL; t_skipped = 0;
    o_Avg(pass, cmd);
    t_skyCapture = 0;
    if (t_skipped)
    {
        *out = old;                         // the sky light's previous brightness stays (mobile renderers use it)
        AcquireSRWLockExclusive(&s_lock); Keep(); ReleaseSRWLockExclusive(&s_lock);
    }
    else { s_avg = *out; FreeT(); }
}

static void h_Irr(BYTE* pass, void* cmd)
{
    float* out = *(float**)(pass + 0x1C0);
    AcquireSRWLockExclusive(&s_lock);
    float base[36]; memcpy(base, out, sizeof(base));
    Entry* prev = Zero(base) ? NULL : Find(base);
    if (prev) memcpy(base, prev->state == 2 ? prev->final : prev->base, sizeof(base));
    bool haveBase = !Zero(base); const bool fresh = !haveBase;
    if (!haveBase && s_haveShown) { memcpy(base, s_shown, sizeof(base)); haveBase = true; }
    bool fast = s_bufOk && s_showOk && !s_off && haveBase;
    ReleaseSRWLockExclusive(&s_lock);

    double t0 = Now();
    t_skyCapture = fast ? 2 : 1; t_buf = NULL; t_obj = NULL; t_skipped = 0;
    o_Irr(pass, cmd);
    t_skyCapture = 0;
    double ms = Now() - t0;

    AcquireSRWLockExclusive(&s_lock);
    if (fast && t_skipped && t_buf)
    {
        Entry& e = s_e[s_next]; s_next = (s_next + 1) % NENT;
        if (e.state != 1 && e.state != 3) Drop(e);   // still on its way after 1024 captures: never freed rather than too early
        if (e.state == 1) --s_waiting;
        memset(&e, 0, sizeof(e));
        memcpy(e.base, base, sizeof(base));
        if (!++s_num || s_num > 0xFFFFFF) s_num = 1;
        Tag(base, s_num);
        Put(out, base);
        memcpy(e.key, out, sizeof(e.key));
        e.buf = t_buf; e.map = t_map; e.obj = t_obj; e.t0 = Now(); e.state = 1; ++s_waiting;
        t_buf = NULL; t_map = NULL; t_obj = NULL;
        ++s_nFast;
        if (s_nFast <= 40 || s_nFast % 50 == 0)
            s_log("SKY: capture #%d read back without waiting for the GPU (%.1f ms on the render thread)%s", s_nFast, ms,
                  fresh ? " - a sky light without a light of its own yet: the last one shown until then" : "");
    }
    else
    {
        ++s_nSync; s_syncMs += ms;
        bool zero = Zero(out);
        if (!s_bufOk && !zero)
        {
            float sh[36]; const char* why = NULL;
            if (!t_buf) why = "the readback buffer was not seen";
            else { Coefs(t_map, sh); if (!Same(sh, out)) why = "the buffer's values differ from the engine's"; }
            if (why) { static int told; if (++told <= 3) s_log("SKY: check failed: %s - captures stay as the engine makes them", why); }
            else s_bufOk = true;
        }
        if (!zero && !s_showOk) { Put(s_check, out); s_checkSet = true; s_checkReads = 0; }
        if (s_nSync <= 20) s_log("SKY: capture done the normal way: %.1f ms on the render thread, waiting for the GPU%s%s", ms,
                                 s_bufOk ? "" : " | not checked yet", zero ? " | all zero" : "");
        FreeT();
    }
    ReleaseSRWLockExclusive(&s_lock);
}

static void Poll(Entry& e)
{
    UINT16 now[NCOEF * 4];
    for (int i = 0; i < NCOEF * 4; ++i) now[i] = ((volatile UINT16*)e.map)[i];
    ++e.reads;
    bool full = true;
    for (int i = 0; i < NCOEF * 4; ++i) if (now[i] == EMPTY) { full = false; break; }
    if (!full)
    {
        if (e.reads < 600) return;
        e.state = 3; --s_waiting; s_off = true;
        s_log("SKY: a capture's values never came - off for this session");
        return;
    }
    if (!memcmp(now, e.last, sizeof(now))) ++e.same; else { memcpy(e.last, now, sizeof(now)); e.same = 0; }
    if (!e.same) return;                    // complete and unchanged since the frame before
    Coefs(now, e.final);
    e.state = 2; --s_waiting; Drop(e);
    ++s_nDone;
    if (s_nDone <= 40 || s_nDone % 50 == 0)
        s_log("SKY: capture's new light in use after %.1f ms, %d frames (first coefficients %.4f %.4f %.4f, before %.4f %.4f %.4f)",
              Now() - e.t0, e.reads, e.final[0], e.final[12], e.final[24], e.base[0], e.base[12], e.base[24]);
}

static void* h_Upload(void* builder, void* flags, BYTE* sky, void* ref)
{
    if (sky)
    {
        float* sh = (float*)(sky + 0x30);
        AcquireSRWLockExclusive(&s_lock);
        if (s_checkSet && !s_showOk)
        {
            if (Same(sh, s_check)) { s_showOk = true; s_checkSet = false; s_log("SKY: check passed - %s", s_bufOk ? "captures no longer wait for the GPU" : "waiting for the buffer check"); }
            else if (++s_checkReads == 600) s_log("SKY: a capture's light has not been seen in use yet - captures keep waiting for the GPU until then");
        }
        PollKept();
        if (s_waiting > 0) for (Entry& w : s_e) if (w.state == 1) Poll(w);   // all: one that was replaced before it was shown too
        bool placeholder = false;
        if (Entry* e = Find(sh))
        {
            if (e->state == 2) Put(sh, e->final); else placeholder = true;
        }
        if (!placeholder && !Zero(sh)) { memcpy(s_shown, sh, sizeof(s_shown)); s_haveShown = true; }
        ReleaseSRWLockExclusive(&s_lock);
    }
    return o_Upload(builder, flags, sky, ref);
}

// ---- finding the functions ----
// 'at' bytes into the pattern's function when 'start', else anywhere in it (its start from the unwind table)
struct Pat { const char* name; const char* hex; bool start; const char* also; };
static const Pat PATS[4] = {
    // the 9-texel loop over the light coefficients: mov ebx,60h / lea esi,[rbx-57h]; its output pointer at pass+1C0h
    { "light coefficients",  "BB 60 00 00 00 8D 73 A9", false, "48 8B 85 C0 01 00 00" },
    // mov rax,[rdi+1C0h] / movss xmm0,[rsp+40h] / movss [rax],xmm0
    { "average brightness",  "48 8B 87 C0 01 00 00 F3 0F 10 44 24 40 F3 0F 11 00", false, "FF 90 A8 04 00 00" },
    { "wait for the GPU",    "40 55 41 57 48 83 EC 38 48 63 A9 A8 01 00 00 4C 8B F9 48 85 ED 0F 8E", true, "48 8B 80 A0 01 00 00|49 8B 87 A0 01 00 00" },
    { "upload of the light", "48 8B C4 41 57 48 81 EC B0 01 00 00 48 89 58 08 4D 8B F9 48 89 68 10 48 89 70 20 49 8B F0", true, NULL },
};
static int Hex(const char* h, BYTE* out)
{
    int n = 0;
    for (; *h && *h != '|' && n < 64; ++h) if (*h != ' ') { out[n++] = (BYTE)strtoul(h, NULL, 16); while (h[1] && h[1] != ' ' && h[1] != '|') ++h; }
    return n;
}
static BYTE* FnStart(BYTE* p, BYTE** end)
{
    DWORD64 ib = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)p, &ib, NULL);
    if (!rf) return NULL;
    if (end) *end = (BYTE*)ib + rf->EndAddress;
    for (int i = 0; i < 8; ++i)             // a part of a split function: back to its first part
    {
        BYTE* ui = (BYTE*)ib + rf->UnwindData;
        if (!((ui[0] >> 3) & 4)) break;
        rf = (PRUNTIME_FUNCTION)(ui + 4 + ((ui[2] + 1) & ~1) * 2);
    }
    return (BYTE*)ib + rf->BeginAddress;
}
// Finds all four in a mapped exe; NULL or the first problem's text. (Also called by tools\skytest.)
const char* SkyLightFind(BYTE* base, BYTE* (&f)[4])
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER sec[256];
    const int nsec = GpReadableSections(base, IMAGE_FIRST_SECTION(nt), nt->FileHeader.NumberOfSections, sec, 256);
    static char why[160];
    for (int k = 0; k < 4; ++k)
    {
        BYTE pat[64], also[64]; const int n = Hex(PATS[k].hex, pat);
        BYTE* hit = NULL; int hits = 0;
        for (int i = 0; i < nsec; ++i)
        {
            if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
            BYTE* p = base + sec[i].VirtualAddress; BYTE* e = p + sec[i].Misc.VirtualSize - n;
            while (p < e && (p = (BYTE*)memchr(p, pat[0], e - p)) != NULL) { if (!memcmp(p, pat, n)) { hit = p; ++hits; } ++p; }
        }
        if (hits != 1) { sprintf_s(why, "%s: %d places", PATS[k].name, hits); return why; }
        BYTE* end = NULL; BYTE* s = FnStart(hit, &end);
        if (!s || (PATS[k].start && s != hit)) { sprintf_s(why, "%s: not at a function's start", PATS[k].name); return why; }
        if (PATS[k].also)
        {
            bool ok = false;
            for (const char* a = PATS[k].also; a && !ok; a = strchr(a, '|') ? strchr(a, '|') + 1 : NULL)
            {
                const int m = Hex(a, also);
                for (BYTE* p = s; p + m <= s + 0x400 && !ok; ++p) if (!memcmp(p, also, m)) ok = true;
            }
            if (!ok) { sprintf_s(why, "%s: its code is different", PATS[k].name); return why; }
        }
        f[k] = s;
    }
    // the wait has to be what ReadSurfaceFloatData calls: that one is looked up by its error text's neighbour, the call
    // through the RHI's function table - checked at run time by the first capture without a wait (t_skipped)
    return NULL;
}

void SkyLightInitAt(BYTE* base, PFN_Log log, PFN_Hook hook)   // (tools\skytest passes a game's exe it has only mapped)
{
    s_log = log;
    LARGE_INTEGER q; QueryPerformanceFrequency(&q); s_freq = (double)q.QuadPart;
    BYTE* f[4] = {};
    if (const char* why = SkyLightFind(base, f)) { log("SKY: SkyLightNoWait has no effect: the engine's functions were not found (%s)", why); return; }
    // the passes last: they are what switches the others on
    bool ok = hook(f[3], (void*)h_Upload, (void**)&o_Upload) && hook(f[2], (void*)h_Idle, (void**)&o_Idle) &&
              hook(f[0], (void*)h_Irr, (void**)&o_Irr) && hook(f[1], (void*)h_Avg, (void**)&o_Avg);
    log("SKY: SkyLightNoWait %s (game exe +0x%llX, +0x%llX, +0x%llX, +0x%llX)", ok ? "on - sky light captures won't wait for the GPU once the first one has been checked" : "could not be hooked",
        (unsigned long long)(f[0] - base), (unsigned long long)(f[1] - base), (unsigned long long)(f[2] - base), (unsigned long long)(f[3] - base));
}
void SkyLightInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    if (GetPrivateProfileIntA("Fix", "SkyLightNoWait", 0, ini)) SkyLightInitAt((BYTE*)GetModuleHandleA(NULL), log, hook);
}
