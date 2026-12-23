// ============================================================================
//  nvext.cpp - GLIDEPATH 0.8.0: NVIDIA's shader extensions in pipelines
//  Glidepath builds itself
// ----------------------------------------------------------------------------
//  A shader that uses NVIDIA's HLSL extensions (shader execution reordering,
//  for one) writes to a made-up buffer called g_NvidiaExt. The game tells the
//  driver which register that is, with NvAPI_D3D12_SetNvShaderExtnSlotSpace-
//  LocalThread, right before it creates the pipeline on that thread. The
//  driver then turns those writes into the extension's instructions. Without
//  the call they are compiled as ordinary writes to a buffer nobody bound, and
//  D3D12 reports no error.
//
//  Glidepath built its own copies (preload, stand-ins, repairs) without the
//  call. Black Myth: Wukong, 2026-12-14: the first launch that got preloaded
//  ray tracing pipelines hung the graphics card as soon as the world appeared
//  (DXGI_ERROR_DEVICE_HUNG, twice). 11 of its 417 ray tracing libraries use the
//  extension (u0, space1001), and 10 of them come out different with and
//  without the call. CONTROL Resonant has 62 such compute and pixel shaders
//  (u0, space5), The Witcher 3 four libraries.
//
//  The register is read from the shader itself, so recordings made before this
//  work too: a library names its resources in RDAT; other shaders list them
//  without names in PSV0, where the extension's buffer is a structured UAV with
//  a counter - a kind few shaders use.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "nvext.h"
#include <string.h>
#include <emmintrin.h>
#include <intrin.h>

static void (*s_log)(const char*, ...) = NULL;
void NvExtInit(void (*log)(const char*, ...)) { s_log = log; }

static const char NAME[] = "g_NvidiaExt";
static const size_t NAME_N = sizeof(NAME) - 1;

static UINT32 U32(const BYTE* p) { UINT32 v; memcpy(&v, p, 4); return v; }

// The name anywhere in the container. DXIL is a bit stream: text in it can start at any of the 8 bits of a byte.
static bool HasName(const BYTE* p, size_t n)
{
    BYTE pat[8][NAME_N]; size_t len[8];
    for (int s = 0; s < 8; ++s)
    {
        len[s] = s ? NAME_N - 1 : NAME_N;   // shifted: only the bytes that are wholly the name's
        for (size_t i = 0; i < len[s]; ++i)
            pat[s][i] = s ? (BYTE)(((BYTE)NAME[i] >> (8 - s)) | ((BYTE)NAME[i + 1] << s)) : (BYTE)NAME[i];
    }
    for (int s = 0; s < 8; ++s)
    {
        const __m128i a = _mm_set1_epi8((char)pat[s][0]), b = _mm_set1_epi8((char)pat[s][1]);
        size_t i = 0;
        for (; i + 17 <= n; i += 16)
        {
            int m = _mm_movemask_epi8(_mm_and_si128(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(p + i)), a),
                                                    _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(p + i + 1)), b)));
            while (m)
            {
                unsigned long bit; _BitScanForward(&bit, (unsigned long)m); m &= m - 1;
                if (i + bit + len[s] <= n && memcmp(p + i + bit, pat[s], len[s]) == 0) return true;
            }
        }
        for (; i + len[s] <= n; ++i) if (memcmp(p + i, pat[s], len[s]) == 0) return true;
    }
    return false;
}

// A library's resource table (RDAT): every resource with its name. 1 found, 0 not there, -1 unreadable.
static int FindInRdat(const BYTE* d, size_t n, UINT& slot, UINT& space)
{
    if (n < 8) return -1;
    UINT32 parts = U32(d + 4);
    if (parts > 64 || 8 + (size_t)parts * 4 > n) return -1;
    const BYTE *str = NULL, *res = NULL; size_t strN = 0, resN = 0;
    for (UINT32 i = 0; i < parts; ++i)
    {
        size_t o = U32(d + 8 + i * 4);
        if (o > n || n - o < 8) return -1;
        UINT32 type = U32(d + o); size_t sz = U32(d + o + 4);
        if (sz > n - o - 8) return -1;
        if (type == 1) { str = d + o + 8; strN = sz; }        // strings
        else if (type == 3) { res = d + o + 8; resN = sz; }   // resources
    }
    if (!res || resN < 8) return 0;
    size_t count = U32(res), stride = U32(res + 4);
    if (!str || stride < 28 || count > (resN - 8) / stride) return count ? -1 : 0;
    for (size_t i = 0; i < count; ++i)
    {
        const BYTE* r = res + 8 + i * stride;   // class, kind, id, space, first register, last register, name
        size_t name = U32(r + 24);
        if (U32(r) != 1 || name >= strN || strN - name < NAME_N + 1 || memcmp(str + name, NAME, NAME_N + 1) != 0) continue;
        space = U32(r + 12); slot = U32(r + 16);
        return 1;
    }
    return 0;
}

// Any other shader: its bindings have no names (PSV0). 1 found, 0 not there, -1 there but not clear where.
static int FindInPsv(const BYTE* d, size_t n, const BYTE* all, size_t allN, UINT& slot, UINT& space)
{
    if (n < 8) return 0;
    size_t o = U32(d);
    if (o > n - 4 || n - 4 - o < 4) return 0;
    const BYTE* p = d + 4 + o; size_t left = n - 4 - o;
    UINT32 count = U32(p);
    if (!count || left < 8) return 0;
    size_t stride = U32(p + 4);
    if (stride < 16 || count > (left - 8) / stride) return 0;
    int found = 0, spaced = 0;
    UINT sl = 0, sp = 0;
    for (UINT32 i = 0; i < count; ++i)
    {
        const BYTE* r = p + 8 + i * stride;   // type, space, first register, last register
        if (U32(r) != 9) continue;            // structured UAV with a counter
        UINT s = U32(r + 4), lo = U32(r + 8);
        ++found;
        if (s) ++spaced;
        if (found == 1 || s) { sp = s; sl = lo; }
    }
    if (!found) return 0;
    // no name left (debug parts stripped): a counter in register space 0 is a game's own; elsewhere it can't be told
    if (!HasName(all, allN)) return spaced ? -1 : 0;
    if (found > 1 && spaced != 1) return -1;
    slot = sl; space = sp;
    return 1;
}

// Older SM 5.0 / 5.1 DXBC resource table (RDEF): every binding carries its name.
static int FindInRdef(const BYTE* d, size_t n, UINT& slot, UINT& space)
{
    if (n < 28) return 0;
    UINT32 count = U32(d + 8), off = U32(d + 12);
    UINT16 minor = d[16], major = d[17];
    size_t stride = (major > 5 || (major == 5 && minor >= 1)) ? 40 : 32;   // RD11 (SM 5.1) adds Space and ID
    if (!count || off > n || count > (n - off) / stride) return 0;
    for (UINT32 i = 0; i < count; ++i)
    {
        const BYTE* r = d + off + i * stride;
        size_t name = U32(r);
        UINT32 type = U32(r + 4);   // D3D_SIT_UAV_* = 4, 6, 8, 10, 11
        if (type != 4 && type != 6 && type != 8 && type != 10 && type != 11) continue;
        if (name >= n || n - name < NAME_N + 1 || memcmp(d + name, NAME, NAME_N + 1) != 0) continue;
        slot = U32(r + 20);          // +16 is the sample count (a structured buffer: its stride, 256 for NVIDIA's)
        space = stride == 40 ? U32(r + 32) : 0;
        return 1;
    }
    return 0;
}

void NvExtMerge(NvExt& e, const NvExt& o)
{
    if (!o.state || e.state < 0) return;
    if (!e.state) { e = o; return; }
    if (o.state < 0 || o.slot != e.slot || o.space != e.space) e.state = -1;   // one call covers one place
}

void NvExtAdd(NvExt& e, const void* code, size_t n)
{
    const BYTE* c = (const BYTE*)code;
    if (!c || n < 32 || memcmp(c, "DXBC", 4) != 0) return;
    size_t size = U32(c + 24); UINT32 parts = U32(c + 28);
    if (size > n || size < 32 || parts > (size - 32) / 4) return;
    NvExt f;
    // The parts with names (RDAT, RDEF) first, whatever the order in the file: a list without names (PSV0) that can't say
    // which binding it is must not end the search before the part that can.
    for (int pass = 0; pass < 2 && !f.state; ++pass)
        for (UINT32 i = 0; i < parts && !f.state; ++i)
        {
            size_t o = U32(c + 32 + i * 4);
            if (o > size || size - o < 8) return;
            size_t sz = U32(c + o + 4);
            if (sz > size - o - 8) return;
            const BYTE* d = c + o + 8;
            if (pass == 0)
            {
                if (memcmp(c + o, "RDAT", 4) == 0) f.state = FindInRdat(d, sz, f.slot, f.space);
                else if (memcmp(c + o, "RDEF", 4) == 0) f.state = FindInRdef(d, sz, f.slot, f.space);
            }
            else if (memcmp(c + o, "PSV0", 4) == 0) f.state = FindInPsv(d, sz, c, size, f.slot, f.space);
        }
    NvExtMerge(e, f);
}

typedef void* (__cdecl* PFN_QI)(unsigned);
typedef int (__cdecl* PFN_NvInit)();
typedef int (__cdecl* PFN_NvSlot)(IUnknown*, UINT, UINT);

// NULL: no NVIDIA driver here, or one without the call. The game can't switch the extension on either then.
static PFN_NvSlot SlotCall()
{
    static PFN_NvSlot fn = []() -> PFN_NvSlot {
        HMODULE m = LoadLibraryExW(L"nvapi64.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        PFN_QI qi = m ? (PFN_QI)GetProcAddress(m, "nvapi_QueryInterface") : NULL;
        PFN_NvInit init = qi ? (PFN_NvInit)qi(0x0150E828) : NULL;   // NvAPI_Initialize (counted: the game's own calls don't mind)
        if (!init || init() != 0) return NULL;
        return (PFN_NvSlot)qi(0x43D867C0);                          // NvAPI_D3D12_SetNvShaderExtnSlotSpaceLocalThread
    }();
    return fn;
}

// The driver turned the switch down once (a device it doesn't know as its own, a card it isn't driving): from then on
// such pipelines are left to the game's own thread, where the game has set it.
static volatile LONG s_slotFails;

NvExtScope::NvExtScope(ID3D12Device* d, const NvExt& e) : dev(d), ok(true), on(false)
{
    if (!e.state) return;
    PFN_NvSlot fn = SlotCall();
    if (!fn) return;
    int r = -1;
    if (e.state > 0) { r = fn(dev, e.slot, e.space); on = r == 0; if (!on) InterlockedExchange(&s_slotFails, 1); }
    ok = on;
    static volatile LONG said, left;
    if (on) { if (InterlockedIncrement(&said) == 1 && s_log) s_log("SHADERS: some of this game's shaders use NVIDIA's extensions (u%u, space%u) - switched on for the ones Glidepath builds", e.slot, e.space); }
    else if (InterlockedIncrement(&left) == 1 && s_log)
        s_log("SHADERS: a shader uses NVIDIA's extensions and Glidepath can't switch them on (%s %d) - left to the game (more are not logged)", e.state < 0 ? "register not clear," : "driver's answer", r);
}
NvExtScope::~NvExtScope() { if (on) SlotCall()(dev, ~0u, 0); }

// For the game's own threads: trying the switch there would turn off the one the game has just set.
bool NvExtKnown(const NvExt& e)
{
    if (!SlotCall() || !e.state) return true;
    return e.state > 0 && !s_slotFails;
}
