// GLIDEPATH 0.7.0: [Fix] BatchAccelBuilds - lets bottom-level ray tracing acceleration structure (BLAS)
// builds that a game records one after another run together on the GPU.
//
// Why: Black Myth: Wukong (UE 5.0) builds the ray tracing geometry of newly streamed meshes the moment each
// mesh is created, and puts a full UAV barrier after every single build, with the mesh data uploads in between:
//   upload (8 copies) | build LOD | barrier | build | barrier | upload | build | barrier ...
// Each build then runs alone on an otherwise idle GPU and costs a fixed ~0.15-0.2 ms however small it is
// (run 88, route +167 s: 74 builds = 16 ms in one frame; a 548-triangle build took 0.17 ms).
//
// What: a full (not update) BLAS build is held back instead of recorded. While builds are held, only the calls
// that cannot touch them are let through ahead of them: buffer copies from CPU-visible (upload) memory into
// bytes the held builds neither read nor write, transition barriers of resources the held builds do not write,
// and global UAV barriers (dropped while builds are held; one is recorded after the held builds).
// Any other GPU call on that command list - a draw, dispatch, other copy, query, clear, ray dispatch, top-level
// build, Close - first records the held builds back to back, then that one barrier, then the call itself.
// A held build whose scratch or result memory overlaps another held build's is recorded only after the earlier
// ones and a barrier (the same order and separation the game asked for).
//
// BatchAccelBuilds = 2 (The Medium, UE 4.25Plus): that engine also reads every build's compacted size back, right after the build:
//   size buffer to copy source | copy 8 bytes to a CPU-readable buffer | (size buffer back to unordered access) | next build ...
// With 1 each of those copies ends the hold after a single build (run 2: 159 builds = 28 ms, 291 = 37 ms, one at a time). With 2 the copy
// and its two transitions are held too and recorded behind the builds and their barrier, and texture uploads from CPU-visible memory
// go ahead of held builds like buffer uploads do. Everything else is as with 1.
#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

typedef void (*PFN_Log)(const char*, ...);
extern "C" { extern const int VT_AB[36]; extern const int VT_L7_Barrier; }   // vtindex.c: the slots below, from the SDK's own interface layout

enum
{
    AB_Close, AB_Reset, AB_ClearState, AB_Draw, AB_DrawIdx, AB_Dispatch, AB_CopyTex, AB_CopyRes, AB_CopyTiles, AB_Resolve,
    AB_ExecBundle, AB_ClearDSV, AB_ClearRTV, AB_ClearUAVU, AB_ClearUAVF, AB_Discard, AB_BeginQuery, AB_EndQuery, AB_ResolveQuery,
    AB_SetPred, AB_ExecInd, AB_Atomic32, AB_Atomic64, AB_ResolveRegion, AB_WriteImm, AB_BeginRP, AB_EndRP, AB_InitMeta, AB_ExecMeta,
    AB_EmitInfo, AB_CopyAS, AB_Rays, AB_Mesh,
    AB_Barrier, AB_CopyBuf, AB_Build,
    AB_N
};
static_assert(AB_N == 36, "VT_AB in vtindex.c lists one slot per AB_");
static const char* const AB_NAME[AB_N] = { "Close", "Reset", "ClearState", "draw", "draw", "dispatch", "texture copy", "resource copy",
    "tile copy", "resolve", "bundle", "clear", "clear", "clear", "clear", "discard", "query", "query", "query resolve", "predication",
    "indirect", "atomic copy", "atomic copy", "resolve", "immediate write", "render pass", "render pass", "meta command", "meta command",
    "postbuild info", "AS copy", "ray dispatch", "mesh dispatch", "barrier", "buffer copy", "other AS build" };

static PFN_Log s_log;
static bool s_on;
static bool s_two;   // BatchAccelBuilds = 2
static ID3D12Device5* s_dev5;
static volatile LONG s_pend;   // command lists holding builds right now (the fast path of every hook reads only this)

struct VtB { void** vt; void* o[AB_N]; void* oBarrier7; };
static VtB s_vt[4];
static volatile LONG s_nvt;

static inline void* Orig(void* l, int op)
{
    void** vt = *(void***)l;
    for (LONG i = 0; i < s_nvt; ++i) if (s_vt[i].vt == vt) return s_vt[i].o[op];
    return ((void**)s_vt[0].o)[op];   // not reached: only listed vtables were patched
}

// ---- per command list state ------------------------------------------------------------------------------
struct Rg { UINT64 lo, hi; };
enum { MAXB = 96, MAXG = 384, MAXP = 96, MAXR = 1152, MAXW = 288, MAXT = 96, MAXC = 96 };
struct LS
{
    int n, ng, np, nr, nw;
    bool swallowed, lastWasBuild;
    struct PB { D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC d; int g0, np, p0; } b[MAXB];
    D3D12_RAYTRACING_GEOMETRY_DESC g[MAXG];
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC p[MAXP];
    Rg rd[MAXR];   // bytes the held builds read (vertices, indices, transforms, boxes)
    Rg wr[MAXW];   // bytes they write (result, scratch, postbuild info)
    // BatchAccelBuilds = 2: what is recorded behind the builds
    int nt, nc;
    struct Tail { ID3D12Resource* r; bool src, used; } t[MAXT];   // a buffer the builds write, in unordered access when they run. src: the game has it as copy source now
    struct SizeCopy { ID3D12Resource* d; UINT64 dof; ID3D12Resource* s; UINT64 sof, nb; } c[MAXC];
};
enum { TAB = 2048 };
static void* volatile s_key[TAB];
static LS* volatile s_val[TAB];

// a command list is recorded by one thread at a time, so only that thread ever adds or reads its own entry
static LS* Find(void* l, bool make)
{
    size_t h = ((size_t)l >> 4) * 2654435761u;
    for (int i = 0; i < TAB; ++i)
    {
        size_t k = (h + i) & (TAB - 1);
        void* cur = s_key[k];
        if (cur == l) return s_val[k];
        if (cur) continue;
        if (!make) return NULL;
        if (InterlockedCompareExchangePointer((void* volatile*)&s_key[k], l, NULL) != NULL) continue;   // another list took the slot
        LS* v = (LS*)VirtualAlloc(NULL, sizeof(LS), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        s_val[k] = v;
        return v;
    }
    return NULL;
}
static inline bool Over(UINT64 lo, UINT64 hi, const Rg* r, int n)
{
    for (int i = 0; i < n; ++i) if (lo < r[i].hi && r[i].lo < hi) return true;
    return false;
}

// ---- statistics -----------------------------------------------------------------------------------------------
static volatile LONG s_lines, s_heldTotal, s_batches, s_why[AB_N + 3], s_why1[AB_N + 3], s_alone, s_sumLines;
static volatile LONG s_sizeCopies;             // BatchAccelBuilds = 2: size copies held with their builds
static volatile LONG s_notHeld[3], s_bLines;   // full BLAS builds recorded at once: over 32 geometries, over 4 postbuild infos, no table
enum { WHY_CONFLICT = AB_N, WHY_FULL = AB_N + 1, WHY_COPYSRC = AB_N + 2 };
static const char* WhyName(int why)
{
    return why == WHY_CONFLICT ? "build sharing memory" : why == WHY_FULL ? "full table" : why == WHY_COPYSRC ? "copy from GPU memory" : AB_NAME[why];
}
static void Totals(LONG batches)
{
    char t[900]; int p = 0;
    for (int i = 0; i < AB_N + 3 && p < 800; ++i)
        if (s_why1[i]) p += _snprintf_s(t + p, sizeof(t) - p, _TRUNCATE, "%s%s %ld", p ? ", " : "", WhyName(i), (long)s_why1[i]);
    t[p] = 0;
    s_log("AS BATCH totals: %ld builds held in %ld batches, %ld of them alone - a lone one ended by: %s | full BLAS builds not held: "
          "%ld with over 32 geometries, %ld with over 4 postbuild infos, %ld without a table", (long)s_heldTotal, (long)batches,
          (long)s_alone, p ? t : "-", (long)s_notHeld[0], (long)s_notHeld[1], (long)s_notHeld[2]);
    if (s_two)
    {
        p = 0; t[0] = 0;
        for (int i = 0; i < AB_N + 3 && p < 800; ++i)
            if (s_why[i]) p += _snprintf_s(t + p, sizeof(t) - p, _TRUNCATE, "%s%s %ld", p ? ", " : "", WhyName(i), (long)s_why[i]);
        s_log("AS BATCH totals: %ld size copies held with their builds | all batches ended by: %s", (long)s_sizeCopies, p ? t : "-");
    }
}

typedef void (STDMETHODCALLTYPE* PFN_Build)(void*, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC*, UINT,
                                             const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*);
typedef void (STDMETHODCALLTYPE* PFN_Barrier)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
typedef void (STDMETHODCALLTYPE* PFN_CopyBuf)(void*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);

// the held transitions, all in one direction: unordered access -> copy source, or back
static void TailBarriers(void* l, LS* s, int n, bool toSrc)
{
    D3D12_RESOURCE_BARRIER b[MAXT]; UINT k = 0;
    for (int i = 0; i < n; ++i)
    {
        const LS::Tail& t = s->t[i];
        if (toSrc ? !(t.used || t.src) : !(t.used && !t.src)) continue;
        memset(&b[k], 0, sizeof(b[k]));
        b[k].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[k].Transition.pResource = t.r; b[k].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[k].Transition.StateBefore = toSrc ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_SOURCE;
        b[k].Transition.StateAfter = toSrc ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ++k;
    }
    if (k) ((PFN_Barrier)Orig(l, AB_Barrier))(l, k, b);
}

static void Flush(void* l, LS* s, int why, bool barrier)
{
    if (!s || !s->n) return;
    // emptied first: what the calls below do may come back through these hooks on this list (GpuListOps
    // puts a timestamp before each build), and must find nothing held (run 89: endless recursion at 8 s)
    int n = s->n;
    const int nt = s->nt, nc = s->nc;
    bool bar = s->swallowed || barrier || nt > 0;
    s->nt = s->nc = 0;
    s->n = s->ng = s->np = s->nr = s->nw = 0;
    s->swallowed = s->lastWasBuild = false;
    InterlockedDecrement(&s_pend);
    PFN_Build build = (PFN_Build)Orig(l, AB_Build);
    for (int i = 0; i < n; ++i)
    {
        LS::PB& b = s->b[i];
        b.d.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        b.d.Inputs.pGeometryDescs = s->g + b.g0;
        build(l, &b.d, b.np, b.np ? s->p + b.p0 : NULL);
    }
    if (bar)
    {
        D3D12_RESOURCE_BARRIER u = {};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ((PFN_Barrier)Orig(l, AB_Barrier))(l, 1, &u);
    }
    if (nt)                                                      // the size copies the game put right after each build
    {
        TailBarriers(l, s, nt, true);
        for (int i = 0; i < nc; ++i) ((PFN_CopyBuf)Orig(l, AB_CopyBuf))(l, s->c[i].d, s->c[i].dof, s->c[i].s, s->c[i].sof, s->c[i].nb);
        TailBarriers(l, s, nt, false);
        InterlockedExchangeAdd(&s_sizeCopies, nc);
    }
    InterlockedExchangeAdd(&s_heldTotal, n);
    InterlockedIncrement(&s_why[why]);
    if (n == 1) { InterlockedIncrement(&s_alone); InterlockedIncrement(&s_why1[why]); }
    LONG b = InterlockedIncrement(&s_batches);
    if ((b % 2000 == 0 || (s_two && b % 200 == 0)) && InterlockedIncrement(&s_sumLines) <= 60) Totals(b);
    if (n >= 8 && InterlockedIncrement(&s_lines) <= 400)
        s_log("AS BATCH: %d held BLAS builds recorded together before a %s%s (%ld builds held in %ld batches so far)", n,
              WhyName(why), why < AB_N ? " call" : "",
              (long)s_heldTotal, (long)b);
}
static __declspec(thread) int t_quiet;   // GpuListOps' own timestamps: recorded ahead of held builds, end nothing
void AsBatchQuiet(int d) { t_quiet += d; }
static inline void Pre(void* l, int op)
{
    if (s_pend && !t_quiet) { LS* s = Find(l, false); if (s && s->n) Flush(l, s, op, false); }
}

// ---- the calls that end the hold -------------------------------------------------------------------------------
#define CALL(op, T) ((T)Orig(l, op))
typedef HRESULT (STDMETHODCALLTYPE* PFN_Close)(void*);
static HRESULT STDMETHODCALLTYPE ab_Close(void* l) { Pre(l, AB_Close); return CALL(AB_Close, PFN_Close)(l); }
typedef HRESULT (STDMETHODCALLTYPE* PFN_Reset)(void*, ID3D12CommandAllocator*, ID3D12PipelineState*);
static HRESULT STDMETHODCALLTYPE ab_Reset(void* l, ID3D12CommandAllocator* a, ID3D12PipelineState* p)
{
    if (s_pend) { LS* s = Find(l, false); if (s && s->n) { s->n = s->nt = s->nc = 0; s->swallowed = s->lastWasBuild = false; InterlockedDecrement(&s_pend); } }   // cannot happen: Close records them
    return CALL(AB_Reset, PFN_Reset)(l, a, p);
}
#define FWD0(name, op) \
    typedef void (STDMETHODCALLTYPE* PFN_##name)(void*); \
    static void STDMETHODCALLTYPE ab_##name(void* l) { Pre(l, op); CALL(op, PFN_##name)(l); }
#define FWD(name, op, params, args) \
    typedef void (STDMETHODCALLTYPE* PFN_##name) params; \
    static void STDMETHODCALLTYPE ab_##name params { Pre(l, op); CALL(op, PFN_##name) args; }

FWD(ClearState, AB_ClearState, (void* l, ID3D12PipelineState* p), (l, p))
FWD(Draw, AB_Draw, (void* l, UINT a, UINT b, UINT c, UINT d), (l, a, b, c, d))
FWD(DrawIdx, AB_DrawIdx, (void* l, UINT a, UINT b, UINT c, INT d, UINT e), (l, a, b, c, d, e))
FWD(Dispatch, AB_Dispatch, (void* l, UINT x, UINT y, UINT z), (l, x, y, z))
static bool CpuVisible(ID3D12Resource* r)                         // upload memory: no GPU work writes it
{
    D3D12_HEAP_PROPERTIES hp = {}; D3D12_HEAP_FLAGS hf;
    return SUCCEEDED(r->GetHeapProperties(&hp, &hf)) && (hp.Type == D3D12_HEAP_TYPE_UPLOAD ||
           (hp.Type == D3D12_HEAP_TYPE_CUSTOM && hp.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE && hp.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_UNKNOWN));
}
typedef void (STDMETHODCALLTYPE* PFN_CopyTex)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
static void STDMETHODCALLTYPE ab_CopyTex(void* l, const D3D12_TEXTURE_COPY_LOCATION* d, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* s, const D3D12_BOX* b)
{
    // a texture upload can't touch a held build's memory (buffers); its own transitions go ahead with it
    const bool pass = s_two && s_pend && d && s && d->pResource && s->pResource && d->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                      s->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT && CpuVisible(s->pResource);
    if (!pass) Pre(l, AB_CopyTex);
    CALL(AB_CopyTex, PFN_CopyTex)(l, d, x, y, z, s, b);
}
FWD(CopyRes, AB_CopyRes, (void* l, ID3D12Resource* d, ID3D12Resource* s), (l, d, s))
FWD(CopyTiles, AB_CopyTiles, (void* l, ID3D12Resource* r, const D3D12_TILED_RESOURCE_COORDINATE* c, const D3D12_TILE_REGION_SIZE* z, ID3D12Resource* b, UINT64 o, D3D12_TILE_COPY_FLAGS f), (l, r, c, z, b, o, f))
FWD(Resolve, AB_Resolve, (void* l, ID3D12Resource* d, UINT ds, ID3D12Resource* s, UINT ss, DXGI_FORMAT f), (l, d, ds, s, ss, f))
FWD(ExecBundle, AB_ExecBundle, (void* l, ID3D12GraphicsCommandList* b), (l, b))
FWD(ClearDSV, AB_ClearDSV, (void* l, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 s, UINT n, const D3D12_RECT* r), (l, h, f, d, s, n, r))
FWD(ClearRTV, AB_ClearRTV, (void* l, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT* c, UINT n, const D3D12_RECT* r), (l, h, c, n, r))
FWD(ClearUAVU, AB_ClearUAVU, (void* l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource* r, const UINT* v, UINT n, const D3D12_RECT* rc), (l, g, c, r, v, n, rc))
FWD(ClearUAVF, AB_ClearUAVF, (void* l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource* r, const FLOAT* v, UINT n, const D3D12_RECT* rc), (l, g, c, r, v, n, rc))
FWD(Discard, AB_Discard, (void* l, ID3D12Resource* r, const D3D12_DISCARD_REGION* d), (l, r, d))
FWD(BeginQuery, AB_BeginQuery, (void* l, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i), (l, h, t, i))
FWD(EndQuery, AB_EndQuery, (void* l, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i), (l, h, t, i))
FWD(ResolveQuery, AB_ResolveQuery, (void* l, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i, UINT n, ID3D12Resource* d, UINT64 o), (l, h, t, i, n, d, o))
FWD(SetPred, AB_SetPred, (void* l, ID3D12Resource* r, UINT64 o, D3D12_PREDICATION_OP p), (l, r, o, p))
FWD(ExecInd, AB_ExecInd, (void* l, ID3D12CommandSignature* s, UINT m, ID3D12Resource* a, UINT64 ao, ID3D12Resource* c, UINT64 co), (l, s, m, a, ao, c, co))
FWD(Atomic32, AB_Atomic32, (void* l, ID3D12Resource* d, UINT64 dof, ID3D12Resource* s, UINT64 sof, UINT n, ID3D12Resource* const* r, const D3D12_SUBRESOURCE_RANGE_UINT64* g), (l, d, dof, s, sof, n, r, g))
FWD(Atomic64, AB_Atomic64, (void* l, ID3D12Resource* d, UINT64 dof, ID3D12Resource* s, UINT64 sof, UINT n, ID3D12Resource* const* r, const D3D12_SUBRESOURCE_RANGE_UINT64* g), (l, d, dof, s, sof, n, r, g))
FWD(ResolveRegion, AB_ResolveRegion, (void* l, ID3D12Resource* d, UINT ds, UINT x, UINT y, ID3D12Resource* s, UINT ss, D3D12_RECT* r, DXGI_FORMAT f, D3D12_RESOLVE_MODE m), (l, d, ds, x, y, s, ss, r, f, m))
FWD(WriteImm, AB_WriteImm, (void* l, UINT n, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* p, const D3D12_WRITEBUFFERIMMEDIATE_MODE* m), (l, n, p, m))
FWD(BeginRP, AB_BeginRP, (void* l, UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* r, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* d, D3D12_RENDER_PASS_FLAGS f), (l, n, r, d, f))
FWD0(EndRP, AB_EndRP)
FWD(InitMeta, AB_InitMeta, (void* l, ID3D12MetaCommand* m, const void* p, SIZE_T n), (l, m, p, n))
FWD(ExecMeta, AB_ExecMeta, (void* l, ID3D12MetaCommand* m, const void* p, SIZE_T n), (l, m, p, n))
FWD(EmitInfo, AB_EmitInfo, (void* l, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* d, UINT n, const D3D12_GPU_VIRTUAL_ADDRESS* s), (l, d, n, s))
FWD(CopyAS, AB_CopyAS, (void* l, D3D12_GPU_VIRTUAL_ADDRESS d, D3D12_GPU_VIRTUAL_ADDRESS s, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE m), (l, d, s, m))
FWD(Rays, AB_Rays, (void* l, const D3D12_DISPATCH_RAYS_DESC* d), (l, d))
FWD(Mesh, AB_Mesh, (void* l, UINT x, UINT y, UINT z), (l, x, y, z))

// ---- the three calls that may pass held builds -------------------------------------------------------------------
// a transition of a buffer the held builds write: only unordered access <-> copy source can wait behind them
static bool HoldTransition(const D3D12_RESOURCE_BARRIER& x, LS::Tail* t, int& nt)
{
    if (x.Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE || (x.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && x.Transition.Subresource != 0)) return false;
    const bool toSrc = x.Transition.StateBefore == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && x.Transition.StateAfter == D3D12_RESOURCE_STATE_COPY_SOURCE;
    const bool back = x.Transition.StateBefore == D3D12_RESOURCE_STATE_COPY_SOURCE && x.Transition.StateAfter == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!toSrc && !back) return false;
    for (int i = 0; i < nt; ++i)
        if (t[i].r == x.Transition.pResource) { if (t[i].src == toSrc) return false; t[i].src = toSrc; return true; }
    if (!toSrc || nt >= MAXT) return false;                      // it wasn't in unordered access when the builds ran
    t[nt].r = x.Transition.pResource; t[nt].src = true; t[nt].used = false; ++nt;
    return true;
}

static void STDMETHODCALLTYPE ab_Barrier(void* l, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    PFN_Barrier o = (PFN_Barrier)Orig(l, AB_Barrier);
    LS* s = s_pend ? Find(l, false) : NULL;
    if (!s || !s->n) { o(l, n, b); return; }
    bool flush = n > 64;
    int kind = flush ? 9 : 0; UINT at = 0; UINT64 fva = 0, fw = 0;
    int nt = s->nt; LS::Tail nx[MAXT]; BYTE held[64] = {};          // BatchAccelBuilds = 2: the held transitions as they'd be after this call
    if (s_two) memcpy(nx, s->t, nt * sizeof(nx[0]));
    for (UINT i = 0; i < n && !flush; ++i)
    {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        at = i;
        // a global UAV barrier while builds are held: since the first of them only uploads and transitions went
        // through, so it is recorded once after the held builds (run 95: the game puts it after the next mesh's
        // uploads too - 150 lone builds ended there, each 0.6-1.2 ms on the GPU at route +12.7 s)
        if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && !x.UAV.pResource) {}
        else if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !x.Transition.pResource) flush = true, kind = 2 + x.Type;
        else
        {
            UINT64 va = x.Transition.pResource->GetGPUVirtualAddress();   // 0 for textures: never build memory
            UINT64 w = va ? x.Transition.pResource->GetDesc().Width : 0;
            if (va && Over(va, va + w, s->wr, s->nw) && !(s_two && (held[i] = HoldTransition(x, nx, nt)) != 0)) flush = true, kind = 6, fva = va, fw = w;
        }
    }
    if (flush)
    {
        if (s->n == 1 && InterlockedIncrement(&s_bLines) <= 150)
            s_log("AS BATCH: a lone held build ended by barrier %u of %u in a call: %s%s (transition of %llX +%llu KB; held build writes %llX +%llu KB, %llX +%llu KB)",
                  at + 1, n, kind == 1 ? "a global UAV barrier not right after a held build" : kind == 6 ? "a transition of memory it writes" :
                  kind == 9 ? "over 64 barriers" : kind == 2 ? "an unexpected transition" : kind == 3 ? "an aliasing barrier" : "a UAV barrier on one resource",
                  "", (unsigned long long)fva, (unsigned long long)(fw >> 10), (unsigned long long)s->wr[0].lo, (unsigned long long)((s->wr[0].hi - s->wr[0].lo) >> 10),
                  (unsigned long long)(s->nw > 1 ? s->wr[1].lo : 0), (unsigned long long)(s->nw > 1 ? (s->wr[1].hi - s->wr[1].lo) >> 10 : 0));
        Flush(l, s, AB_Barrier, false); o(l, n, b); return;
    }
    if (s_two) { memcpy(s->t, nx, nt * sizeof(nx[0])); s->nt = nt; }
    D3D12_RESOURCE_BARRIER keep[64];
    UINT k = 0;
    for (UINT i = 0; i < n; ++i)
    {
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) s->swallowed = true;   // recorded after the held builds
        else if (held[i]) {}                                                     // recorded with the size copies
        else keep[k++] = b[i];
    }
    if (k) { s->lastWasBuild = false; o(l, k, keep); }
}

// the copy of a held build's size into CPU-readable memory: held with it
static bool HoldSizeCopy(LS* s, ID3D12Resource* d, UINT64 dof, ID3D12Resource* src, UINT64 sof, UINT64 nb, UINT64 dv)
{
    if (!s->nt || s->nc >= MAXC || s->nw >= MAXW || !nb) return false;
    LS::Tail* t = NULL;
    for (int i = 0; i < s->nt; ++i) if (s->t[i].r == src) t = &s->t[i];
    if (!t || !t->src) return false;
    D3D12_HEAP_PROPERTIES hp = {}; D3D12_HEAP_FLAGS hf;
    if (FAILED(d->GetHeapProperties(&hp, &hf)) || hp.Type != D3D12_HEAP_TYPE_READBACK) return false;
    if (Over(dv + dof, dv + dof + nb, s->rd, s->nr) || Over(dv + dof, dv + dof + nb, s->wr, s->nw)) return false;
    t->used = true;
    LS::SizeCopy& c = s->c[s->nc++];
    c.d = d; c.dof = dof; c.s = src; c.sof = sof; c.nb = nb;
    s->wr[s->nw].lo = dv + dof; s->wr[s->nw].hi = dv + dof + nb; ++s->nw;
    return true;
}

static void STDMETHODCALLTYPE ab_CopyBuf(void* l, ID3D12Resource* d, UINT64 dof, ID3D12Resource* src, UINT64 sof, UINT64 nb)
{
    PFN_CopyBuf o = (PFN_CopyBuf)Orig(l, AB_CopyBuf);
    LS* s = s_pend ? Find(l, false) : NULL;
    if (!s || !s->n) { o(l, d, dof, src, sof, nb); return; }
    int why = -1;
    UINT64 dv = d ? d->GetGPUVirtualAddress() : 0, sv = src ? src->GetGPUVirtualAddress() : 0;
    if (s_two && dv && sv && HoldSizeCopy(s, d, dof, src, sof, nb, dv)) { s->lastWasBuild = false; return; }
    if (!dv || !sv) why = AB_CopyBuf;
    else if (Over(dv + dof, dv + dof + nb, s->rd, s->nr) || Over(dv + dof, dv + dof + nb, s->wr, s->nw) || Over(sv + sof, sv + sof + nb, s->wr, s->nw)) why = WHY_CONFLICT;
    else
    {
        // only uploads: a copy from GPU memory may read what earlier GPU work wrote, which the dropped barrier ordered
        if (!CpuVisible(src)) why = WHY_COPYSRC;
    }
    if (why >= 0) Flush(l, s, why, why == WHY_CONFLICT);
    else s->lastWasBuild = false;
    o(l, d, dof, src, sof, nb);
}

static inline void AddR(Rg* r, int& n, int max, UINT64 lo, UINT64 len) { if (lo && n < max) { r[n].lo = lo; r[n].hi = lo + (len ? len : 1); ++n; } }

static void STDMETHODCALLTYPE ab_Build(void* l, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* d, UINT np,
                                       const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* pd)
{
    PFN_Build o = (PFN_Build)Orig(l, AB_Build);
    const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in = d->Inputs;
    bool hold = s_on && in.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL &&
                !(in.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) &&
                in.NumDescs <= 32 && np <= 4 && d->DestAccelerationStructureData && d->ScratchAccelerationStructureData;
    if (!hold && s_on && in.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL && !(in.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE))
        InterlockedIncrement(&s_notHeld[in.NumDescs > 32 ? 0 : 1]);
    LS* s = hold ? Find(l, true) : (s_pend ? Find(l, false) : NULL);
    if (hold && !s) InterlockedIncrement(&s_notHeld[2]);
    if (!hold || !s) { if (s && s->n) Flush(l, s, AB_Build, false); o(l, d, np, pd); return; }

    // what this build reads and writes
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi = {};
    s_dev5->GetRaytracingAccelerationStructurePrebuildInfo(&in, &pi);
    Rg rd[3 * 32 + 1], wr[2 + 4];
    int nr = 0, nw = 0;
    D3D12_RAYTRACING_GEOMETRY_DESC g[32];
    for (UINT i = 0; i < in.NumDescs; ++i)
    {
        g[i] = in.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY ? in.pGeometryDescs[i] : *in.ppGeometryDescs[i];
        if (g[i].Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES)
        {
            const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& t = g[i].Triangles;
            AddR(rd, nr, 97, t.VertexBuffer.StartAddress, t.VertexBuffer.StrideInBytes * (UINT64)t.VertexCount + (s_two && t.VertexBuffer.StrideInBytes >= 12 ? 0 : 16));   // 2: to the byte, the next mesh's data may start there
            AddR(rd, nr, 97, t.IndexBuffer, (UINT64)t.IndexCount * (t.IndexFormat == DXGI_FORMAT_R16_UINT ? 2 : 4));
            AddR(rd, nr, 97, t.Transform3x4, 48);
        }
        else AddR(rd, nr, 97, g[i].AABBs.AABBs.StartAddress, g[i].AABBs.AABBs.StrideInBytes * g[i].AABBs.AABBCount + 24);
    }
    AddR(wr, nw, 6, d->DestAccelerationStructureData, pi.ResultDataMaxSizeInBytes);
    AddR(wr, nw, 6, d->ScratchAccelerationStructureData, pi.ScratchDataSizeInBytes);
    for (UINT i = 0; i < np; ++i) AddR(wr, nw, 6, pd[i].DestBuffer, !s_two ? 64 : pd[i].InfoType == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE ? 8 : 32);

    if (s->n)
    {
        bool clash = false;
        for (int i = 0; i < nw && !clash; ++i) clash = Over(wr[i].lo, wr[i].hi, s->wr, s->nw) || Over(wr[i].lo, wr[i].hi, s->rd, s->nr);
        for (int i = 0; i < nr && !clash; ++i) clash = Over(rd[i].lo, rd[i].hi, s->wr, s->nw);
        if (clash) Flush(l, s, WHY_CONFLICT, true);
        else if (s->n >= MAXB || s->ng + (int)in.NumDescs > MAXG || s->np + (int)np > MAXP || s->nr + nr > MAXR || s->nw + nw > MAXW)
            Flush(l, s, WHY_FULL, false);
    }
    LS::PB& b = s->b[s->n];
    b.d = *d;
    b.g0 = s->ng; b.np = (int)np; b.p0 = s->np;
    memcpy(s->g + s->ng, g, in.NumDescs * sizeof(g[0])); s->ng += in.NumDescs;
    if (np) { memcpy(s->p + s->np, pd, np * sizeof(pd[0])); s->np += np; }
    memcpy(s->rd + s->nr, rd, nr * sizeof(Rg)); s->nr += nr;
    memcpy(s->wr + s->nw, wr, nw * sizeof(Rg)); s->nw += nw;
    if (s->n++ == 0) InterlockedIncrement(&s_pend);
    s->lastWasBuild = true;
}

// GLIDEPATH 0.7.7: an Enhanced Barrier (ID3D12GraphicsCommandList7::Barrier) is not looked into: the held builds are
// recorded before it, as before any other GPU call. Unhooked, a held build could move past a barrier it needs.
typedef void (STDMETHODCALLTYPE* PFN_Barrier7)(void*, UINT32, const void*);
static void STDMETHODCALLTYPE ab_Barrier7(void* l, UINT32 n, const void* groups)
{
    Pre(l, AB_Barrier);
    void** vt = *(void***)l;
    for (LONG i = 0; i < s_nvt; ++i) if (s_vt[i].vt == vt && s_vt[i].oBarrier7) { ((PFN_Barrier7)s_vt[i].oBarrier7)(l, n, groups); return; }
}

// ---- install -----------------------------------------------------------------------------------------------------
static void* const kDet[AB_N] = { (void*)ab_Close, (void*)ab_Reset, (void*)ab_ClearState, (void*)ab_Draw, (void*)ab_DrawIdx, (void*)ab_Dispatch,
    (void*)ab_CopyTex, (void*)ab_CopyRes, (void*)ab_CopyTiles, (void*)ab_Resolve, (void*)ab_ExecBundle, (void*)ab_ClearDSV, (void*)ab_ClearRTV,
    (void*)ab_ClearUAVU, (void*)ab_ClearUAVF, (void*)ab_Discard, (void*)ab_BeginQuery, (void*)ab_EndQuery, (void*)ab_ResolveQuery, (void*)ab_SetPred,
    (void*)ab_ExecInd, (void*)ab_Atomic32, (void*)ab_Atomic64, (void*)ab_ResolveRegion, (void*)ab_WriteImm, (void*)ab_BeginRP, (void*)ab_EndRP,
    (void*)ab_InitMeta, (void*)ab_ExecMeta, (void*)ab_EmitInfo, (void*)ab_CopyAS, (void*)ab_Rays, (void*)ab_Mesh,
    (void*)ab_Barrier, (void*)ab_CopyBuf, (void*)ab_Build };

bool GpListTableShared(void* const* vt);   // pso.cpp

// D3D12Core 1.619 on: after its first Reset a list gets a table of its own, where some calls go straight to the driver.
// The calls that must end a hold would pass us by, so holding builds back isn't safe there.
static bool OwnTables(ID3D12Device* dev)
{
    ID3D12CommandAllocator* al = NULL; ID3D12GraphicsCommandList* l = NULL; bool own = false;
    if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al))) &&
        SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, IID_PPV_ARGS(&l))) && l)
    {
        l->Close();
        if (SUCCEEDED(al->Reset()) && SUCCEEDED(l->Reset(al, NULL))) { own = !GpListTableShared(*(void***)l); l->Close(); }
    }
    if (l) l->Release();
    if (al) al->Release();
    return own;
}

void AsBatchDevice(ID3D12Device* dev, bool (*patch)(void**, int, void*, void**), PFN_Log log, const char* ini)
{
    const int mode = GetPrivateProfileIntA("Fix", "BatchAccelBuilds", 0, ini);
    if (!dev || !patch || !mode) return;
    s_two = mode == 2;
    s_log = log;
    if (!s_dev5 && FAILED(dev->QueryInterface(IID_PPV_ARGS(&s_dev5)))) { s_dev5 = NULL; log("AS BATCH: off - no ray tracing device interface"); return; }
    if (OwnTables(dev)) { log("AS BATCH: off - this D3D12 gives each command list its own function table"); return; }
    int done = 0, failed = 0, skipped = 0;
    D3D12_COMMAND_LIST_TYPE types[2] = { D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE };
    for (auto t : types)
    {
        ID3D12CommandAllocator* al = NULL; ID3D12GraphicsCommandList* l = NULL;
        if (SUCCEEDED(dev->CreateCommandAllocator(t, IID_PPV_ARGS(&al))) && SUCCEEDED(dev->CreateCommandList(0, t, al, NULL, IID_PPV_ARGS(&l))) && l)
        {
            ID3D12GraphicsCommandList6* l6 = NULL;
            bool same = SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l6))) && (void*)l6 == (void*)l;
            if (l6) l6->Release();
            ID3D12GraphicsCommandList7* l7 = NULL;
            bool has7 = SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l7))) && (void*)l7 == (void*)l;
            if (l7) l7->Release();
            void** vt = *(void***)l;
            bool known = false;
            for (LONG i = 0; i < s_nvt; ++i) known |= s_vt[i].vt == vt;
            if (!same) ++skipped;
            else if (!known && s_nvt < 4)
            {
                VtB& v = s_vt[s_nvt];
                v.vt = vt;
                for (int op = 0; op < AB_N; ++op) v.o[op] = vt[VT_AB[op]];
                v.oBarrier7 = has7 ? vt[VT_L7_Barrier] : NULL;
                InterlockedIncrement(&s_nvt);   // the originals are in place before any slot changes
                if (has7 && v.oBarrier7 != (void*)ab_Barrier7)
                {
                    void* was = NULL;
                    if (patch(vt, VT_L7_Barrier, (void*)ab_Barrier7, &was)) { v.oBarrier7 = was; ++done; } else ++failed;
                }
                for (int op = 0; op < AB_N; ++op)   // the calls that end a hold first, the build itself last
                {
                    void* was = NULL;
                    if (v.o[op] == kDet[op]) continue;
                    if (patch(vt, VT_AB[op], kDet[op], &was)) { v.o[op] = was; ++done; } else ++failed;
                }
            }
            l->Close();
        }
        if (l) l->Release();
        if (al) al->Release();
    }
    s_on = s_nvt > 0 && !failed && !skipped;
    log("AS BATCH: %s%s - %d slots patched on %ld command list class%s%s%s", s_on ? "on" : "OFF", s_two ? " (2: the size copies are held too)" : "", done, (long)s_nvt, s_nvt == 1 ? "" : "es",
        failed ? " (some patches FAILED)" : "", skipped ? " (a list without one interface pointer for all calls)" : "");
}
