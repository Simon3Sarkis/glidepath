// GLIDEPATH 0.6.9: GPU-side diagnostics ([Diagnostics] GpuTimer, RtBuildLog). Measurement only - nothing the game
// draws or computes changes.
//
// GpuTimer: every ExecuteCommandLists of the game's on a direct or compute queue gets one small command list of ours
// in front (a GPU timestamp) and one behind (a timestamp + copying both to a readback buffer), in the same call. When
// the queue's fence of ours says the GPU is past them, the two timestamps give how long the GPU spent on that
// submission. Glidepath's hitch clock ("at N ms") is used for every time, via the queue's GPU/CPU clock calibration.
//   GPU: lines   every submission of GpuTimerMinMs or more on the GPU
//   GPU 1 s:     once a second, how busy each queue was (sum of its submissions' GPU time) and its longest submission
// GpuTimer alone hooks no command-list function. [Diagnostics] GpuListOps = 1 | 2 (below) adds what a submission
// contains, by vtable-slot patches on the command list class.
//
// RtBuildLog: Unreal's ray tracing geometry manager builds the queued bottom-level acceleration structures (BLAS) once
// a frame (FRayTracingGeometryManager::ProcessBuildRequests: per request SetupBuildParams, then one
// BuildAccelerationStructures(params) - found by its code bytes; Wukong exe+0xDBBC255). Hooks on those two game
// functions count, per frame: BLAS taken from the queue and their triangles (the request's FRayTracingGeometry
// Initializer.TotalPrimitiveCount), and every BuildAccelerationStructures call from anywhere (full builds / updates).
//   RTBUILD: lines   frames that built anything other than per-frame refits
//
// DriverCallLog: the graphics driver's kernel calls - see the section below.
#include <windows.h>
#include "readable.h"
#include <d3d12.h>
#include <stdio.h>
#include <intrin.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void*, void*, void**);
typedef void (STDMETHODCALLTYPE* PFN_Exec)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
LONGLONG GpQpc0();
void AsBatchQuiet(int d);   // asbatch.cpp: our own timestamps must not end a hold of ray tracing builds

static PFN_Log  s_log;
static int      s_gpuTimer = 0, s_rtLog = 0;
static double   s_minMs = 4.0;
static double   s_qpf = 1;
static volatile LONG s_gpuLines = 0, s_rtLines = 0;
static const LONG MAX_GPU_LINES = 60000, MAX_RT_LINES = 6000;   // run 73 hit 6000 at 71 s (~100 lines/s with gaps >= 6 ms)

static double MsOf(LONGLONG qpc) { return (qpc - GpQpc0()) * 1000.0 / s_qpf; }
static double NowMs() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return MsOf(q.QuadPart); }

// ---- GpuListOps: what a submission contains --------------------------------------------------------------------
// A GPU: line says how long a submission ran on the GPU, not what was in it. [Diagnostics] GpuListOps counts, per
// command list between its Reset and its submission, the calls the game recorded into it: draws (and the triangles
// they ask for), compute dispatches, indirect draws, copies, clears, barriers, pipeline changes, debug events, and -
// level 2 only - ray tracing work (acceleration structure builds / refits / copies, DispatchRays and their rays).
// The counts ride on the GPU: line of the submission the lists went into, per list on "GPU LIST" lines for a long
// one, and summed per second on the GPU 1 s line - so a submission that suddenly runs 3 times longer shows whether
// it drew more, built more, copied more, or did the same work slower. Vtable-slot patches on the command list class
// (no code is rewritten); each detour counts and calls on. Needs GpuTimer = 1.
enum { OP_RESET, OP_DRAW, OP_DRAWIDX, OP_DISPATCH, OP_COPYBUF, OP_COPYTEX, OP_COPYRES, OP_SETPSO, OP_BARRIER, OP_CLEARDSV, OP_CLEARRTV,
       OP_CLEARUAVU, OP_CLEARUAVF, OP_BEGINEVENT, OP_EXECIND, OP_BUILDAS, OP_COPYAS, OP_RAYS, OP_N };
extern "C" { extern const int VT_LO[18]; }   // vtindex.c: the slots, from the SDK's own interface layout, in OP_ order
static_assert(OP_N == 18, "VT_LO in vtindex.c lists one slot per OP_");
#define OP_SLOT VT_LO
static const int OP_LEVEL[OP_N] = {  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  2,  2,  2 };
enum { C_DRAWS, C_DISPATCH, C_INDIRECT, C_PSO, C_BARRIERS, C_CLEARS, C_COPYBUF, C_COPYTEX, C_COPYRES, C_EVENTS, C_RAYS, C_BLAS, C_REFITS, C_TLAS, C_ASCOPIES, C_N };
enum { W_TRIS, W_GROUPS, W_COPYBYTES, W_RAYPX, W_BLASTRIS, W_TLASINST, W_N };
struct Ops { UINT c[C_N]; UINT64 w[W_N]; };
// GpuListOps 3: timestamps inside the game's own lists. A "stretch" is a run of like calls (draws, one compute
// pipeline's dispatches, one DispatchRays, ...) between two barriers/clears; a timestamp query goes in before each,
// so a submission that ran 3 times longer with the same calls shows WHICH stretch took the time.
struct Mk { BYTE cls; USHORT ops; UINT w; void* pso; };
static const int MK_PER = 512, MK_BLOCKS = 64, MK_SLOT = 768;   // marks per list, list blocks in the query heap, marks kept per submission
static ID3D12QueryHeap* s_mkHeap = NULL;
static ID3D12Device*    s_mkDev = NULL;    // compared only, never used
static volatile LONG    s_mkNext = 0, s_mkLines = 0;
static const LONG MAX_MK_LINES = 12000;
// GpuListOps 3: the largest buffer copy a list holds - where from, where to, and who recorded it
struct BigCopy { UINT64 bytes, dstW, srcW, dstOff, srcOff; int dstType, dstCpu, dstPool, srcType, srcCpu, srcPool; UINT dstFlags, srcFlags;
                 void* dst; void* src; void* fr[14]; USHORT nfr; DWORD tid; };
struct LEnt { void* volatile key; Ops o; char ev[32];   // ev = the first debug event's name since Reset, if the game emits any
              BigCopy* big; UINT64 bigBytes;
              struct SeqEv* seq; int nseq, seqFull;   // [Diagnostics] AsSequence: the calls around full BLAS builds
              Mk* mk; int nm; UINT mkBase; BYTE type1, mkCls, mkBreak; void* pso; void* mkKey; };
static const int LTAB = 4096;
static LEnt s_lt[LTAB];
static int  s_listOps = 0;
struct VtO { void** vt; void* o[OP_N]; };
static VtO s_vo[6];
static volatile LONG s_nvo = 0;

static inline LEnt* LFind(void* l, bool add = true)
{
    UINT h = (UINT)(((UINT_PTR)l >> 4) * 2654435761u) & (LTAB - 1);
    for (int n = 0; n < 64; ++n, h = (h + 1) & (LTAB - 1))
    {
        void* k = s_lt[h].key;
        if (k == l) return &s_lt[h];
        if (!k)
        {
            if (!add) return NULL;
            if (InterlockedCompareExchangePointer(&s_lt[h].key, l, NULL) == NULL || s_lt[h].key == l) return &s_lt[h];
        }
    }
    return NULL;
}
static inline void* OrigOf(void* l, int op)
{
    void** vt = *(void***)l; LONG n = s_nvo;
    for (LONG i = 0; i < n; ++i) if (s_vo[i].vt == vt) return s_vo[i].o[op];
    return s_vo[0].o[op];
}
static void OpsAdd(Ops& a, const Ops& b)
{
    for (int i = 0; i < C_N; ++i) a.c[i] += b.c[i];
    for (int i = 0; i < W_N; ++i) a.w[i] += b.w[i];
}
static void App(char* out, size_t n, int& p, const char* fmt, ...)
{
    if (p < 0 || (size_t)p + 1 >= n) return;
    va_list ap; va_start(ap, fmt);
    int r = _vsnprintf_s(out + p, n - p, _TRUNCATE, fmt, ap);
    va_end(ap);
    p = r < 0 ? (int)n - 1 : p + r;
}
// "draws 1200 (850k tris), dispatches 40, ..." - only what is there
static void OpsText(char* out, size_t n, const Ops& o)
{
    int p = 0; out[0] = 0;
#define SEP (p ? ", " : "")
    if (o.c[C_DRAWS])    App(out, n, p, "%sdraws %u (%.0fk tris)", SEP, o.c[C_DRAWS], o.w[W_TRIS] / 1000.0);
    if (o.c[C_INDIRECT]) App(out, n, p, "%sindirect %u", SEP, o.c[C_INDIRECT]);
    if (o.c[C_DISPATCH]) App(out, n, p, "%sdispatches %u (%.0fk groups)", SEP, o.c[C_DISPATCH], o.w[W_GROUPS] / 1000.0);
    if (o.c[C_RAYS])     App(out, n, p, "%sDispatchRays %u (%.2f M rays)", SEP, o.c[C_RAYS], o.w[W_RAYPX] / 1e6);
    if (o.c[C_BLAS])     App(out, n, p, "%sBLAS builds %u (%.0fk tris)", SEP, o.c[C_BLAS], o.w[W_BLASTRIS] / 1000.0);
    if (o.c[C_REFITS])   App(out, n, p, "%sBLAS refits %u", SEP, o.c[C_REFITS]);
    if (o.c[C_TLAS])     App(out, n, p, "%sTLAS builds %u (%llu instances)", SEP, o.c[C_TLAS], (unsigned long long)o.w[W_TLASINST]);
    if (o.c[C_ASCOPIES]) App(out, n, p, "%sAS copies %u", SEP, o.c[C_ASCOPIES]);
    if (o.c[C_COPYBUF])  App(out, n, p, "%sbuffer copies %u (%.1f MB)", SEP, o.c[C_COPYBUF], o.w[W_COPYBYTES] / 1048576.0);
    if (o.c[C_COPYTEX])  App(out, n, p, "%stexture copies %u", SEP, o.c[C_COPYTEX]);
    if (o.c[C_COPYRES])  App(out, n, p, "%sresource copies %u", SEP, o.c[C_COPYRES]);
    if (o.c[C_CLEARS])   App(out, n, p, "%sclears %u", SEP, o.c[C_CLEARS]);
    if (o.c[C_BARRIERS]) App(out, n, p, "%sbarriers %u", SEP, o.c[C_BARRIERS]);
    if (o.c[C_PSO])      App(out, n, p, "%spipelines set %u", SEP, o.c[C_PSO]);
    if (o.c[C_EVENTS])   App(out, n, p, "%sevents %u", SEP, o.c[C_EVENTS]);
#undef SEP
    if (!p) strcpy_s(out, n, "nothing counted");
}

typedef ID3D12GraphicsCommandList GL;
typedef ID3D12GraphicsCommandList4 GL4;
#define LORIG(type, op) ((type)OrigOf(l, op))
static int s_listOps3 = 0;
// [Diagnostics] AsSequence = 1 (needs GpuListOps 2+): for a submitted list with AsSequenceMin or more full BLAS builds,
// one "AS SEQ" line with every call from its first full build on: each build's destination, scratch (and the scratch
// size Direct3D asks for), postbuild info; each barrier's kind and resource; other calls as one letter each. To see
// whether consecutive builds could run side by side on the GPU (separate scratch) and what keeps them apart.
struct SeqEv { char k; BYTE n; USHORT f; UINT64 a, b, c; };
static const int SEQ_MAX = 1200;
static int s_asSeq = 0, s_asSeqMin = 20;
static volatile LONG s_seqLines = 0;
static inline SeqEv* SeqAdd(LEnt* e)
{
    if (!e->seq) { e->seq = (SeqEv*)calloc(SEQ_MAX, sizeof(SeqEv)); if (!e->seq) return NULL; }
    if (e->nseq >= SEQ_MAX) return NULL;
    return &e->seq[e->nseq++];
}
static inline void SeqOther(LEnt* e, char k)
{
    if (!e->seqFull) return;
    if (e->nseq && e->seq[e->nseq - 1].k == k && e->seq[e->nseq - 1].n < 255) { e->seq[e->nseq - 1].n++; return; }
    if (SeqEv* v = SeqAdd(e)) { v->k = k; v->n = 1; }
}
// called before the call it counts is recorded
static inline void MkOp(GL* l, LEnt* e, BYTE cls, UINT w)
{
    if (e->seqFull && cls != 'A') SeqOther(e, (char)cls);
    if (!e->type1) return;
    void* key = (cls == 'c' || cls == 'i') ? e->pso : NULL;
    if (cls == 'R' || e->mkBreak || !e->nm || e->mkCls != cls || e->mkKey != key)
    {
        if (!e->mk) { e->mk = (Mk*)calloc(MK_PER, sizeof(Mk)); if (!e->mk) { e->type1 = 0; return; } }
        if (!e->nm) e->mkBase = (UINT)((InterlockedIncrement(&s_mkNext) & (MK_BLOCKS - 1)) * MK_PER);
        if (e->nm < MK_PER)
        {
            AsBatchQuiet(1);
            l->EndQuery(s_mkHeap, D3D12_QUERY_TYPE_TIMESTAMP, e->mkBase + e->nm);
            AsBatchQuiet(-1);
            Mk& m = e->mk[e->nm++]; m.cls = cls; m.ops = 0; m.w = 0; m.pso = e->pso;
            e->mkCls = cls; e->mkKey = key; e->mkBreak = 0;
        }
    }
    if (e->nm) { Mk& m = e->mk[e->nm - 1]; if (m.ops < 0xFFFF) m.ops++; m.w += w; }
}
static __declspec(noinline) void NoteBig(LEnt* e, ID3D12Resource* d, UINT64 dof, ID3D12Resource* s, UINT64 sof, UINT64 nb)
{
    if (!e->big) { e->big = (BigCopy*)calloc(1, sizeof(BigCopy)); if (!e->big) return; }
    BigCopy& b = *e->big;
    b.bytes = nb; b.dstOff = dof; b.srcOff = sof; b.dst = d; b.src = s; b.tid = GetCurrentThreadId();
    D3D12_HEAP_PROPERTIES hp; D3D12_HEAP_FLAGS hf;
    b.dstW = d ? d->GetDesc().Width : 0; b.srcW = s ? s->GetDesc().Width : 0;
    b.dstFlags = d ? (UINT)d->GetDesc().Flags : 0; b.srcFlags = s ? (UINT)s->GetDesc().Flags : 0;
    b.dstType = b.dstCpu = b.dstPool = b.srcType = b.srcCpu = b.srcPool = -1;
    if (d && SUCCEEDED(d->GetHeapProperties(&hp, &hf))) { b.dstType = hp.Type; b.dstCpu = hp.CPUPageProperty; b.dstPool = hp.MemoryPoolPreference; }
    if (s && SUCCEEDED(s->GetHeapProperties(&hp, &hf))) { b.srcType = hp.Type; b.srcCpu = hp.CPUPageProperty; b.srcPool = hp.MemoryPoolPreference; }
    b.nfr = RtlCaptureStackBackTrace(2, 14, b.fr, NULL);
    e->bigBytes = nb;
}
static HRESULT STDMETHODCALLTYPE lo_Reset(GL* l, ID3D12CommandAllocator* a, ID3D12PipelineState* p)
{
    if (LEnt* e = LFind(l))
    {
        ZeroMemory(&e->o, sizeof(e->o)); e->ev[0] = 0; if (p) e->o.c[C_PSO] = 1;
        e->nm = 0; e->mkBreak = 0; e->pso = p; e->type1 = 0; e->bigBytes = 0; e->nseq = 0; e->seqFull = 0;
        if (s_listOps3 && s_mkHeap)
        {
            D3D12_COMMAND_LIST_TYPE t = l->GetType();
            ID3D12Device* d = NULL;
            if ((t == D3D12_COMMAND_LIST_TYPE_DIRECT || t == D3D12_COMMAND_LIST_TYPE_COMPUTE) && SUCCEEDED(l->GetDevice(IID_PPV_ARGS(&d))) && d)
            {
                if (d == s_mkDev) e->type1 = (BYTE)(t + 1);
                d->Release();
            }
        }
    }
    return LORIG(HRESULT (STDMETHODCALLTYPE*)(GL*, ID3D12CommandAllocator*, ID3D12PipelineState*), OP_RESET)(l, a, p);
}
static void STDMETHODCALLTYPE lo_Draw(GL* l, UINT vc, UINT ic, UINT sv, UINT si)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_DRAWS]++; e->o.w[W_TRIS] += (UINT64)vc * ic / 3; MkOp(l, e, 'd', (UINT)((UINT64)vc * ic / 3)); }
    LORIG(void (STDMETHODCALLTYPE*)(GL*, UINT, UINT, UINT, UINT), OP_DRAW)(l, vc, ic, sv, si);
}
static void STDMETHODCALLTYPE lo_DrawIdx(GL* l, UINT idc, UINT ic, UINT si, INT bv, UINT sinst)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_DRAWS]++; e->o.w[W_TRIS] += (UINT64)idc * ic / 3; MkOp(l, e, 'd', (UINT)((UINT64)idc * ic / 3)); }
    LORIG(void (STDMETHODCALLTYPE*)(GL*, UINT, UINT, UINT, INT, UINT), OP_DRAWIDX)(l, idc, ic, si, bv, sinst);
}
static void STDMETHODCALLTYPE lo_Dispatch(GL* l, UINT x, UINT y, UINT z)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_DISPATCH]++; e->o.w[W_GROUPS] += (UINT64)x * y * z; MkOp(l, e, 'c', (UINT)((UINT64)x * y * z)); }
    LORIG(void (STDMETHODCALLTYPE*)(GL*, UINT, UINT, UINT), OP_DISPATCH)(l, x, y, z);
}
static void STDMETHODCALLTYPE lo_CopyBuf(GL* l, ID3D12Resource* d, UINT64 dof, ID3D12Resource* s, UINT64 sof, UINT64 nb)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_COPYBUF]++; e->o.w[W_COPYBYTES] += nb; MkOp(l, e, 'y', (UINT)(nb >> 10));
                              if (e->type1 && nb >= 262144 && nb > e->bigBytes) NoteBig(e, d, dof, s, sof, nb); }
    LORIG(void (STDMETHODCALLTYPE*)(GL*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64), OP_COPYBUF)(l, d, dof, s, sof, nb);
}
static void STDMETHODCALLTYPE lo_CopyTex(GL* l, const D3D12_TEXTURE_COPY_LOCATION* d, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* s, const D3D12_BOX* box)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_COPYTEX]++; MkOp(l, e, 'y', 0); }
    LORIG(void (STDMETHODCALLTYPE*)(GL*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*), OP_COPYTEX)(l, d, x, y, z, s, box);
}
static void STDMETHODCALLTYPE lo_CopyRes(GL* l, ID3D12Resource* d, ID3D12Resource* s)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_COPYRES]++; MkOp(l, e, 'y', 0); }
    LORIG(void (STDMETHODCALLTYPE*)(GL*, ID3D12Resource*, ID3D12Resource*), OP_COPYRES)(l, d, s);
}
static void STDMETHODCALLTYPE lo_SetPSO(GL* l, ID3D12PipelineState* p)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_PSO]++; e->pso = p; }
    LORIG(void (STDMETHODCALLTYPE*)(GL*, ID3D12PipelineState*), OP_SETPSO)(l, p);
}
static void STDMETHODCALLTYPE lo_Barrier(GL* l, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    if (LEnt* e = LFind(l))
    {
        e->o.c[C_BARRIERS] += n; e->mkBreak = 1;
        if (e->seqFull && b)
            __try
            {
                for (UINT i = 0; i < n; ++i)
                    if (SeqEv* v = SeqAdd(e))
                    {
                        const D3D12_RESOURCE_BARRIER& r = b[i];
                        v->n = (BYTE)(i == 0 ? (n > 255 ? 255 : n) : 0);   // calls: n on the first of a call
                        v->f = (USHORT)r.Flags;
                        if (r.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) { v->k = 'U'; v->a = (UINT64)(UINT_PTR)r.UAV.pResource; }
                        else if (r.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) { v->k = 'L'; v->a = (UINT64)(UINT_PTR)r.Aliasing.pResourceAfter; }
                        else { v->k = 'T'; v->a = (UINT64)(UINT_PTR)r.Transition.pResource; v->b = r.Transition.StateBefore; v->c = r.Transition.StateAfter; }
                    }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    LORIG(void (STDMETHODCALLTYPE*)(GL*, UINT, const D3D12_RESOURCE_BARRIER*), OP_BARRIER)(l, n, b);
}
static void STDMETHODCALLTYPE lo_ClearDSV(GL* l, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT depth, UINT8 st, UINT nr, const D3D12_RECT* r)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_CLEARS]++; e->mkBreak = 1; }
    LORIG(void (STDMETHODCALLTYPE*)(GL*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*), OP_CLEARDSV)(l, h, f, depth, st, nr, r);
}
static void STDMETHODCALLTYPE lo_ClearRTV(GL* l, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT* col, UINT nr, const D3D12_RECT* r)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_CLEARS]++; e->mkBreak = 1; }
    LORIG(void (STDMETHODCALLTYPE*)(GL*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*), OP_CLEARRTV)(l, h, col, nr, r);
}
// A clear of a buffer or texture through its unordered-access view only records a command, so it should return at once.
// Black Myth: Wukong, 2026-12-14: one such call held the RHI thread for 11 ms inside the driver, which was asking
// Windows for a new allocation (NtGdiDdDDICreateAllocation) - a 39 ms frame. A call of 1 ms or more gets a line that
// says what was cleared, so the next recording names it.
static volatile LONG s_slowClears = 0;
static __declspec(noinline) void SlowClear(const char* what, ID3D12Resource* res, LONGLONG t0, LONGLONG t1)
{
    if (InterlockedIncrement(&s_slowClears) > 200) return;
    char d[160] = "resource not readable";
    __try
    {
        if (res)
        {
            D3D12_RESOURCE_DESC r = res->GetDesc();
            if (r.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) _snprintf_s(d, sizeof(d), _TRUNCATE, "buffer of %llu KB, flags 0x%X", r.Width >> 10, (UINT)r.Flags);
            else _snprintf_s(d, sizeof(d), _TRUNCATE, "texture %llux%ux%u, %u mips, format %d, flags 0x%X", r.Width, r.Height, (UINT)r.DepthOrArraySize, (UINT)r.MipLevels, (int)r.Format, (UINT)r.Flags);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    s_log("GPU SLOW CALL: %s took %.1f ms on thread %lu, ended at %.1f ms | %s", what, (double)(t1 - t0) * 1000.0 / s_qpf, GetCurrentThreadId(), MsOf(t1), d);
}
static void STDMETHODCALLTYPE lo_ClearUAVU(GL* l, D3D12_GPU_DESCRIPTOR_HANDLE gh, D3D12_CPU_DESCRIPTOR_HANDLE ch, ID3D12Resource* res, const UINT* v, UINT nr, const D3D12_RECT* r)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_CLEARS]++; e->mkBreak = 1; }
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    LORIG(void (STDMETHODCALLTYPE*)(GL*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource*, const UINT*, UINT, const D3D12_RECT*), OP_CLEARUAVU)(l, gh, ch, res, v, nr, r);
    QueryPerformanceCounter(&b);
    if ((double)(b.QuadPart - a.QuadPart) * 1000.0 >= s_qpf) SlowClear("ClearUnorderedAccessViewUint", res, a.QuadPart, b.QuadPart);
}
static void STDMETHODCALLTYPE lo_ClearUAVF(GL* l, D3D12_GPU_DESCRIPTOR_HANDLE gh, D3D12_CPU_DESCRIPTOR_HANDLE ch, ID3D12Resource* res, const FLOAT* v, UINT nr, const D3D12_RECT* r)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_CLEARS]++; e->mkBreak = 1; }
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    LORIG(void (STDMETHODCALLTYPE*)(GL*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource*, const FLOAT*, UINT, const D3D12_RECT*), OP_CLEARUAVF)(l, gh, ch, res, v, nr, r);
    QueryPerformanceCounter(&b);
    if ((double)(b.QuadPart - a.QuadPart) * 1000.0 >= s_qpf) SlowClear("ClearUnorderedAccessViewFloat", res, a.QuadPart, b.QuadPart);
}
static void EvName(char* out, size_t n, UINT meta, const void* data, UINT size)
{
    __try
    {
        size_t k = 0;
        if (meta == 0) { const wchar_t* w = (const wchar_t*)data; for (; k + 1 < n && k < size / 2 && w[k]; ++k) out[k] = w[k] >= 32 && w[k] < 127 ? (char)w[k] : '?'; }
        else if (meta == 1) { const char* a = (const char*)data; for (; k + 1 < n && k < size && a[k]; ++k) out[k] = a[k] >= 32 && a[k] < 127 ? a[k] : '?'; }
        else { _snprintf_s(out, n, _TRUNCATE, "(binary event, kind %u)", meta); return; }
        out[k] = 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; }
}
static void STDMETHODCALLTYPE lo_BeginEvent(GL* l, UINT meta, const void* data, UINT size)
{
    if (LEnt* e = LFind(l)) { if (!e->o.c[C_EVENTS] && data && size) EvName(e->ev, sizeof(e->ev), meta, data, size); e->o.c[C_EVENTS]++; }
    LORIG(void (STDMETHODCALLTYPE*)(GL*, UINT, const void*, UINT), OP_BEGINEVENT)(l, meta, data, size);
}
static void STDMETHODCALLTYPE lo_ExecInd(GL* l, ID3D12CommandSignature* sig, UINT n, ID3D12Resource* a, UINT64 ao, ID3D12Resource* c, UINT64 co)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_INDIRECT]++; MkOp(l, e, 'i', 0); }
    LORIG(void (STDMETHODCALLTYPE*)(GL*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64), OP_EXECIND)(l, sig, n, a, ao, c, co);
}
static void CountAS(Ops& o, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* d)
{
    __try
    {
        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in = d->Inputs;
        if (in.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) { o.c[C_TLAS]++; o.w[W_TLASINST] += in.NumDescs; return; }
        if (in.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) { o.c[C_REFITS]++; return; }
        o.c[C_BLAS]++;
        for (UINT i = 0; i < in.NumDescs && i < 256; ++i)
        {
            const D3D12_RAYTRACING_GEOMETRY_DESC* g = in.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY ? &in.pGeometryDescs[i] : in.ppGeometryDescs[i];
            if (g && g->Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES)
                o.w[W_BLASTRIS] += (g->Triangles.IndexCount ? g->Triangles.IndexCount : g->Triangles.VertexCount) / 3;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}
// GLIDEPATH 0.6.9: who issues the acceleration structure builds (GpuListOps = 2). Run 75 named the worst route frame
// as one submission of 99 full BLAS builds (794k triangles); the engine-side RTBUILD hook did not see them. One entry
// per distinct call stack of the thread that hands the build to D3D12 (the RHI thread replaying a command), kinds
// 0 = full BLAS build, 1 = BLAS refit, 2 = TLAS build. "AS STACK" names a stack once, "AS FRAME" lists the frames
// whose full builds carry 20k triangles or more, "AS 1 s" the totals per stack.
struct ASStk { ULONG hash; int kind; UINT flags; USHORT n; void* fr[20]; volatile LONG fN; volatile LONG64 fTris; LONG sN; LONG64 sTris; DWORD tid; bool named; };
static ASStk s_as[48];
static volatile LONG s_nas = 0, s_asLost = 0, s_asLines = 0;
static SRWLOCK s_asLk = SRWLOCK_INIT;
static __declspec(noinline) void ASNote(int kind, UINT flags, UINT64 tris)
{
    void* fr[20]; ULONG h = 0;
    USHORT n = RtlCaptureStackBackTrace(2, 20, fr, &h);
    h = (h * 4 + (ULONG)kind) * 64 + (flags & 63);
    LONG c = s_nas;
    for (LONG i = 0; i < c; ++i) if (s_as[i].hash == h) { InterlockedIncrement(&s_as[i].fN); InterlockedAdd64(&s_as[i].fTris, (LONG64)tris); return; }
    AcquireSRWLockExclusive(&s_asLk);
    c = s_nas; LONG i = 0;
    for (; i < c; ++i) if (s_as[i].hash == h) break;
    if (i == c)
    {
        if (c >= (LONG)(sizeof(s_as) / sizeof(s_as[0]))) { ReleaseSRWLockExclusive(&s_asLk); InterlockedIncrement(&s_asLost); return; }
        ASStk& a = s_as[c];
        a.hash = h; a.kind = kind; a.flags = flags; a.n = n; memcpy(a.fr, fr, sizeof(fr)); a.tid = GetCurrentThreadId(); a.named = false;
        InterlockedIncrement(&s_nas);
    }
    InterlockedIncrement(&s_as[i].fN); InterlockedAdd64(&s_as[i].fTris, (LONG64)tris);
    ReleaseSRWLockExclusive(&s_asLk);
}
static void ASFrameText(char* out, size_t n, void* const* fr, USHORT k)
{
    HMODULE exe = GetModuleHandleA(NULL);
    size_t p = 0; out[0] = 0;
    for (USHORT i = 0; i < k && p + 40 < n; ++i)
    {
        HMODULE m = NULL;
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)fr[i], &m) || !m)
        { p += _snprintf_s(out + p, n - p, _TRUNCATE, "%s?", p ? " < " : ""); continue; }
        if (m == exe) { p += _snprintf_s(out + p, n - p, _TRUNCATE, "%sexe+0x%llX", p ? " < " : "", (unsigned long long)((BYTE*)fr[i] - (BYTE*)m)); continue; }
        char path[MAX_PATH]; GetModuleFileNameA(m, path, sizeof(path));
        const char* b = path; for (const char* q = path; *q; ++q) if (*q == (char)92) b = q + 1;
        p += _snprintf_s(out + p, n - p, _TRUNCATE, "%s%.20s+0x%llX", p ? " < " : "", b, (unsigned long long)((BYTE*)fr[i] - (BYTE*)m));
    }
}
static const char* const AS_KIND[3] = { "full BLAS build", "BLAS refit", "TLAS build" };
// once a frame, from the present hook
static void ASFrame(double nowMs, bool sec)
{
    LONG c = s_nas;
    LONG fn[48]; LONG64 ft[48]; LONG64 fullTris = 0;
    for (LONG i = 0; i < c; ++i)
    {
        ASStk& a = s_as[i];
        if (!a.named)
        {
            a.named = true;
            char txt[900]; ASFrameText(txt, sizeof(txt), a.fr, a.n);
            s_log("AS STACK #%ld (%s, build flags 0x%X =%s%s%s%s%s, thread %lu): %s", i, AS_KIND[a.kind], a.flags, a.flags & 1 ? " allow-update" : "",
                  a.flags & 2 ? " allow-compaction" : "", a.flags & 4 ? " fast-trace" : "", a.flags & 8 ? " fast-build" : "", a.flags & 16 ? " minimize-memory" : "", a.tid, txt);
        }
        fn[i] = InterlockedExchange(&a.fN, 0); ft[i] = InterlockedExchange64(&a.fTris, 0);
        a.sN += fn[i]; a.sTris += ft[i];
        if (a.kind == 0) fullTris += ft[i];
    }
    if (fullTris >= 20000 && InterlockedIncrement(&s_asLines) <= 4000)
    {
        char line[700]; size_t p = 0;
        for (LONG i = 0; i < c && p + 60 < sizeof(line); ++i)
            if (fn[i] && s_as[i].kind == 0) p += _snprintf_s(line + p, sizeof(line) - p, _TRUNCATE, "%s#%ld %ld (%.0fk tris)", p ? ", " : "", i, fn[i], ft[i] / 1000.0);
        s_log("AS FRAME: at %.1f ms full BLAS builds handed to D3D12 since the last frame: %s", nowMs, line);
    }
    if (sec && c)
    {
        char line[1500]; size_t p = 0;
        for (LONG i = 0; i < c && p + 60 < sizeof(line); ++i)
        {
            ASStk& a = s_as[i];
            if (a.sN) p += _snprintf_s(line + p, sizeof(line) - p, _TRUNCATE, "%s#%ld %ld", p ? ", " : "", i, a.sN);
            if (a.sN && a.kind == 0) p += _snprintf_s(line + p, sizeof(line) - p, _TRUNCATE, " (%.0fk tris)", a.sTris / 1000.0);
            a.sN = 0; a.sTris = 0;
        }
        if (p && InterlockedIncrement(&s_asLines) <= 4000) s_log("AS 1 s at %.1f ms: %s%s", nowMs, line, s_asLost ? " | more stacks than the table holds" : "");
    }
}
static int ASKind(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* d, UINT64* tris, UINT* flags)
{
    int kind = -1; *tris = 0; *flags = 0;
    __try
    {
        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in = d->Inputs;
        *flags = (UINT)in.Flags;
        if (in.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) return 2;
        if (in.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) return 1;
        kind = 0;
        for (UINT i = 0; i < in.NumDescs && i < 256; ++i)
        {
            const D3D12_RAYTRACING_GEOMETRY_DESC* g = in.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY ? &in.pGeometryDescs[i] : in.ppGeometryDescs[i];
            if (g && g->Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES)
                *tris += (g->Triangles.IndexCount ? g->Triangles.IndexCount : g->Triangles.VertexCount) / 3;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return kind;
}
static void STDMETHODCALLTYPE lo_BuildAS(GL4* l, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* d, UINT np, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* pd)
{
    if (s_asSeq && d)
        if (LEnt* e = LFind(l))
        {
            UINT64 tris = 0; UINT fl = 0; int k = ASKind(d, &tris, &fl);
            if (k == 0) e->seqFull++;
            if (e->seqFull)
                if (SeqEv* v = SeqAdd(e))
                {
                    v->k = k == 0 ? 'B' : k == 1 ? 'R' : 'X'; v->f = (USHORT)fl; v->n = (BYTE)(np > 255 ? 255 : np);
                    v->a = d->DestAccelerationStructureData; v->b = d->ScratchAccelerationStructureData;
                    v->c = (tris & 0xFFFFFFFFull) | ((UINT64)(np && pd ? (UINT)(pd->DestBuffer & 0xFFFFFFFF) : 0) << 32);
                    if (k == 0)
                    {
                        // scratch size Direct3D asks for: says whether two builds' scratch ranges overlap
                        ID3D12Device5* d5 = NULL;
                        if (SUCCEEDED(l->GetDevice(IID_PPV_ARGS(&d5))) && d5)
                        {
                            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi = {};
                            __try { d5->GetRaytracingAccelerationStructurePrebuildInfo(&d->Inputs, &pi); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                            d5->Release();
                            v->c = (tris & 0xFFFFFFFFull) | ((UINT64)(UINT)(pi.ScratchDataSizeInBytes >> 8) << 32);   // scratch in 256-byte units
                        }
                    }
                }
        }
    if (d) if (LEnt* e = LFind(l)) { CountAS(e->o, d); MkOp((GL*)l, e, 'A', 0); }
    if (d && s_listOps > 1) { UINT64 tris; UINT fl; int k = ASKind(d, &tris, &fl); if (k >= 0) ASNote(k, fl, tris); }
    LORIG(void (STDMETHODCALLTYPE*)(GL4*, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC*, UINT, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*), OP_BUILDAS)(l, d, np, pd);
}
static void STDMETHODCALLTYPE lo_CopyAS(GL4* l, D3D12_GPU_VIRTUAL_ADDRESS d, D3D12_GPU_VIRTUAL_ADDRESS s, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE m)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_ASCOPIES]++; MkOp((GL*)l, e, 'A', 0); }
    LORIG(void (STDMETHODCALLTYPE*)(GL4*, D3D12_GPU_VIRTUAL_ADDRESS, D3D12_GPU_VIRTUAL_ADDRESS, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE), OP_COPYAS)(l, d, s, m);
}
static void STDMETHODCALLTYPE lo_Rays(GL4* l, const D3D12_DISPATCH_RAYS_DESC* d)
{
    if (LEnt* e = LFind(l)) { e->o.c[C_RAYS]++; if (d) e->o.w[W_RAYPX] += (UINT64)d->Width * d->Height * (d->Depth ? d->Depth : 1);
                              MkOp((GL*)l, e, 'R', d ? (UINT)((UINT64)d->Width * d->Height / 1000) : 0); }
    LORIG(void (STDMETHODCALLTYPE*)(GL4*, const D3D12_DISPATCH_RAYS_DESC*), OP_RAYS)(l, d);
}
#undef LORIG
static void* const kLoDet[OP_N] = { (void*)lo_Reset, (void*)lo_Draw, (void*)lo_DrawIdx, (void*)lo_Dispatch, (void*)lo_CopyBuf, (void*)lo_CopyTex, (void*)lo_CopyRes,
    (void*)lo_SetPSO, (void*)lo_Barrier, (void*)lo_ClearDSV, (void*)lo_ClearRTV, (void*)lo_ClearUAVU, (void*)lo_ClearUAVF, (void*)lo_BeginEvent, (void*)lo_ExecInd,
    (void*)lo_BuildAS, (void*)lo_CopyAS, (void*)lo_Rays };

// one command list class (vtable): remember its functions, then point the counted slots at the detours
bool GpListTableShared(void* const* vt);   // pso.cpp
static int s_ownTables = 0;
static void LoInstall(void** vt, bool has4, bool (*patch)(void**, int, void*, void**), int* done, int* failed)
{
    // A list's own table on the heap (D3D12Core 1.619 on): it is freed with this list. Kept, its address could come back
    // as a game list's table, and the originals read from it are our own detours already - a call that never ends.
    if (!GpListTableShared(vt)) { ++s_ownTables; return; }
    for (LONG i = 0; i < s_nvo; ++i) if (s_vo[i].vt == vt) return;
    if (s_nvo >= (LONG)(sizeof(s_vo) / sizeof(s_vo[0]))) return;
    VtO& v = s_vo[s_nvo];
    v.vt = vt;
    for (int op = 0; op < OP_N; ++op) v.o[op] = (op < OP_BUILDAS || has4) ? vt[OP_SLOT[op]] : NULL;   // the ray tracing slots exist from ID3D12GraphicsCommandList4 on
    InterlockedIncrement(&s_nvo);   // the originals are in place before any slot changes
    for (int op = 0; op < OP_N; ++op)
    {
        if (OP_LEVEL[op] > s_listOps || !v.o[op] || v.o[op] == kLoDet[op]) continue;
        void* was = NULL;
        if (patch(vt, OP_SLOT[op], kLoDet[op], &was)) ++*done; else ++*failed;
    }
}
void GpuListOpsDevice(ID3D12Device* dev, bool (*patch)(void**, int, void*, void**))
{
    if (!s_listOps || !dev || !patch) return;
    int done = 0, failed = 0, split = 0;
    auto tryList = [&](ID3D12GraphicsCommandList* l)
    {
        ID3D12GraphicsCommandList4* l4 = NULL;
        bool has4 = SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l4))) && l4;
        bool same = has4 && (void*)l4 == (void*)l;
        LoInstall(*(void***)l, same, patch, &done, &failed);
        if (has4 && !same) { ++split; LoInstall(*(void***)l4, true, patch, &done, &failed); }
        if (l4) l4->Release();
    };
    D3D12_COMMAND_LIST_TYPE types[2] = { D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE };
    for (auto t : types)
    {
        ID3D12CommandAllocator* al = NULL; ID3D12GraphicsCommandList* l = NULL;
        if (SUCCEEDED(dev->CreateCommandAllocator(t, IID_PPV_ARGS(&al))) && SUCCEEDED(dev->CreateCommandList(0, t, al, NULL, IID_PPV_ARGS(&l))) && l)
        { tryList(l); l->Close(); }
        if (l) l->Release();
        if (al) al->Release();
    }
    ID3D12Device4* dev4 = NULL;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev4))) && dev4)
    {
        for (auto t : types)
        {
            ID3D12GraphicsCommandList* l = NULL;
            if (SUCCEEDED(dev4->CreateCommandList1(0, t, D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(&l))) && l) { tryList(l); l->Release(); }
        }
        dev4->Release();
    }
    if (s_ownTables) s_log("GPU LIST OPS: this D3D12 gives each list its own function table - draws, dispatches and pipeline changes go straight to the driver and aren't counted");
    s_log("GPU LIST OPS: level %d - %d slots patched on %ld command list class%s%s%s", s_listOps, done, s_nvo, s_nvo == 1 ? "" : "es",
          failed ? " (some patches FAILED)" : "", split ? " | the ray tracing interface is a separate pointer: its counts may not join their list" : "");
}

// ---- GPU timer -------------------------------------------------------------------------------------------------
static const int SLOTS = 256, MAX_TQ = 8, MAX_WRAP = 62;
static const int PER_LIST = 4;   // lists of one submission kept apart for GPU LIST lines
struct GSlot
{
    ID3D12CommandAllocator* al; ID3D12GraphicsCommandList* b; ID3D12GraphicsCommandList* e;
    UINT64 fv;            // our fence value after this submission; 0 = free
    LONGLONG cpu;         // when the game submitted
    int lists; DWORD tid;
    Ops ops; Ops per[PER_LIST]; char ev[PER_LIST][32]; int nper;   // [Diagnostics] GpuListOps: what the game's lists held
    Mk* mk; int nmk;      // GpuListOps 3: the lists' stretches, their timestamps resolved to mkRb at slot * MK_SLOT
    BigCopy big; UINT64 bigBytes;   // GpuListOps 3: the largest buffer copy in the submission
};
// GQ::q holds no reference, so it is only used inside the game's own call on that queue: CONTROL Resonant destroys a
// queue while playing, and asking it for its clock from the frame thread crashed (2026-12-14). The id, kept in the
// queue's private data, tells a new queue at an old one's address apart.
static const GUID GUID_GpTimedQueue = { 0x5d0b7c11, 0x3e5a, 0x4c0e, { 0x9a, 0x41, 0x6b, 0x2f, 0x90, 0xd7, 0x13, 0xe8 } };
static volatile LONG s_qId = 0;
struct GQ
{
    LONG id;
    ID3D12CommandQueue* volatile q; D3D12_COMMAND_LIST_TYPE type; int idx;
    ID3D12QueryHeap* heap; ID3D12Resource* rb; const UINT64* map; ID3D12Fence* fence;
    UINT64 fv, freq, gpu0, cpu0; LONGLONG calAt;
    bool bad;
    SRWLOCK lk;            // slots + accumulators (frame thread and submitters)
    SRWLOCK submitLk;      // one submission + its fence signal at a time, so fence values stay in order
    GSlot s[SLOTS]; int next;
    // accumulated since the last "GPU 1 s" line
    double busyMs, longestMs, longestAt; int longestLists, timed, skipped, untimed;
    Ops secOps;           // GpuListOps: everything the finished submissions of this second held
    UINT64 lastEnd = 0;   // GPU timestamp where the latest-finished submission ended (for GPU GAP lines)
    ID3D12Resource* mkRb; const UINT64* mkMap; bool mkOk; LONGLONG mkBaseAt;   // GpuListOps 3
};
static GQ      s_q[MAX_TQ];
static volatile LONG s_nq = 0;
static SRWLOCK s_qlk = SRWLOCK_INIT;
static LONGLONG s_secStart = 0;

static const char* TypeName(D3D12_COMMAND_LIST_TYPE t) { return t == D3D12_COMMAND_LIST_TYPE_DIRECT ? "direct" : t == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "compute" : "other"; }

// only from inside the game's own call on this queue
static void Calibrate(GQ& g)
{
    UINT64 gt = 0, ct = 0;
    if (SUCCEEDED(g.q->GetClockCalibration(&gt, &ct))) { g.gpu0 = gt; g.cpu0 = ct; }
    LARGE_INTEGER n; QueryPerformanceCounter(&n); g.calAt = n.QuadPart;
}
static LONGLONG GpuToQpc(const GQ& g, UINT64 ts)
{
    double d = ((double)(INT64)(ts - g.gpu0)) * s_qpf / (double)g.freq;
    return (LONGLONG)g.cpu0 + (LONGLONG)d;
}

static GQ* FindQ(ID3D12CommandQueue* q, D3D12_COMMAND_LIST_TYPE type, int idx)
{
    LONG n = s_nq, id = 0;
    UINT idSize = sizeof(id);
    if (FAILED(q->GetPrivateData(GUID_GpTimedQueue, &idSize, &id)) || idSize != sizeof(id)) id = 0;
    for (LONG i = 0; i < n; ++i) if (s_q[i].q == q && s_q[i].id == id) return s_q[i].bad ? NULL : &s_q[i];
    AcquireSRWLockExclusive(&s_qlk);
    GQ* found = NULL;
    idSize = sizeof(id);
    if (FAILED(q->GetPrivateData(GUID_GpTimedQueue, &idSize, &id)) || idSize != sizeof(id)) id = 0;
    for (LONG i = 0; i < s_nq; ++i)
    {
        if (s_q[i].q != q) continue;
        if (s_q[i].id == id) found = &s_q[i];
        else s_q[i].q = NULL;   // that queue is gone; this one only has its address
    }
    if (!found && s_nq < MAX_TQ)
    {
        GQ& g = s_q[s_nq];
        ZeroMemory(&g, sizeof(g));
        g.id = InterlockedIncrement(&s_qId);
        g.q = q; g.type = type; g.idx = idx;
        InitializeSRWLock(&g.lk); InitializeSRWLock(&g.submitLk);
        ID3D12Device* dev = NULL;
        HRESULT hr = q->SetPrivateData(GUID_GpTimedQueue, sizeof(g.id), &g.id);
        if (SUCCEEDED(hr)) hr = q->GetDevice(IID_PPV_ARGS(&dev));
        D3D12_QUERY_HEAP_DESC qd = {}; qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qd.Count = SLOTS * 2;
        if (SUCCEEDED(hr)) hr = dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&g.heap));
        D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd = {}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = SLOTS * 2 * sizeof(UINT64);
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (SUCCEEDED(hr)) hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&g.rb));
        void* p = NULL;
        if (SUCCEEDED(hr)) hr = g.rb->Map(0, NULL, &p);
        g.map = (const UINT64*)p;
        if (SUCCEEDED(hr)) hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence));
        if (SUCCEEDED(hr)) hr = q->GetTimestampFrequency(&g.freq);
        for (int k = 0; k < SLOTS && SUCCEEDED(hr); ++k)
        {
            GSlot& s = g.s[k];
            hr = dev->CreateCommandAllocator(type, IID_PPV_ARGS(&s.al));
            if (SUCCEEDED(hr)) hr = dev->CreateCommandList(0, type, s.al, NULL, IID_PPV_ARGS(&s.b));
            if (SUCCEEDED(hr)) hr = s.b->Close();
            if (SUCCEEDED(hr)) hr = dev->CreateCommandList(0, type, s.al, NULL, IID_PPV_ARGS(&s.e));
            if (SUCCEEDED(hr)) hr = s.e->Close();
        }
        if (SUCCEEDED(hr) && s_listOps3 && dev)
        {
            if (!s_mkHeap)
            {
                D3D12_QUERY_HEAP_DESC md = {}; md.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; md.Count = MK_PER * MK_BLOCKS;
                ID3D12QueryHeap* mh = NULL;
                if (SUCCEEDED(dev->CreateQueryHeap(&md, IID_PPV_ARGS(&mh))) && mh) { s_mkDev = dev; s_mkHeap = mh; }
            }
            if (s_mkHeap && s_mkDev == dev)
            {
                rd.Width = (UINT64)SLOTS * MK_SLOT * sizeof(UINT64);
                void* mp = NULL;
                if (SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&g.mkRb))) &&
                    g.mkRb && SUCCEEDED(g.mkRb->Map(0, NULL, &mp)) && mp)
                { g.mkMap = (const UINT64*)mp; g.mkOk = true; }
            }
            s_log("GPU MARKS: queue %d %s", idx, g.mkOk ? "gets timestamps inside its lists" : "NOT marked (setup failed or another device)");
        }
        if (dev) dev->Release();
        if (FAILED(hr) || !g.freq || !g.map) g.bad = true;
        else Calibrate(g);
        s_log("GPU TIMER: queue %d (%s) %s (0x%08lX), timestamps %llu per second", idx, TypeName(type),
              g.bad ? "NOT timed - setup failed" : "timed", (unsigned long)hr, (unsigned long long)g.freq);
        found = &g;
        InterlockedIncrement(&s_nq);
    }
    ReleaseSRWLockExclusive(&s_qlk);
    return found && !found->bad ? found : NULL;
}

// GpuListOps 3: one line for a submission - each stretch and the GPU time to the next mark
static void MarksLine(const GQ& g, int k, const GSlot& s, UINT64 t0, UINT64 t1, double endMs, double ms, bool slow)
{
    size_t cap = 96 + (size_t)s.nmk * 32;
    char* out = (char*)malloc(cap); if (!out) return;
    int p = 0;
    const UINT64* ts = g.mkMap + (size_t)k * MK_SLOT;
    double f = 1000.0 / (double)g.freq;
    App(out, cap, p, "pre=%.2f", ts[0] >= t0 ? (double)(ts[0] - t0) * f : -1.0);
    for (int i = 0; i < s.nmk; ++i)
    {
        const Mk& m = s.mk[i];
        UINT64 end = i + 1 < s.nmk ? ts[i + 1] : t1;
        double d = end >= ts[i] ? (double)(end - ts[i]) * f : -1.0;
        char c = (char)(m.cls & 0x7F);
        const char* sep = (m.cls & 0x80) && i ? " | " : " ";
        UINT id = (UINT)(((UINT_PTR)m.pso >> 4) & 0xFFFFF);
        if (c == 'R')      App(out, cap, p, "%sR%uk=%.2f", sep, m.w, d);
        else if (c == 'd') App(out, cap, p, "%sd%u:%uk=%.2f", sep, (UINT)m.ops, m.w / 1000, d);
        else if (c == 'c') App(out, cap, p, "%sc%u:%05X=%.2f", sep, (UINT)m.ops, id, d);
        else if (c == 'i') App(out, cap, p, "%si%u:%05X=%.2f", sep, (UINT)m.ops, id, d);
        else               App(out, cap, p, "%s%c%u=%.2f", sep, c, (UINT)m.ops, d);
    }
    s_log("GPU MARKS: %s submission ended %.1f ms (Q%d, %.2f ms, %d stretches): %s", slow ? "LONG" : "normal", endMs, g.idx, ms, s.nmk, out);
    free(out);
}
// completed slots -> times; called with g.lk held
static double s_gapMs = 6.0;
struct Done { UINT64 fv, t0, t1; LONGLONG cpu; DWORD tid; };
static int DoneCmp(const void* x, const void* y) { UINT64 a = ((const Done*)x)->fv, b = ((const Done*)y)->fv; return a < b ? -1 : a > b; }
static void Harvest(GQ& g)
{
    UINT64 done = g.fence->GetCompletedValue();
    if (done == UINT64_MAX) return;   // device removed
    Done dn[SLOTS]; int nd = 0;
    for (int k = 0; k < SLOTS; ++k)
    {
        GSlot& s = g.s[k];
        if (!s.fv || s.fv == UINT64_MAX || s.fv > done) continue;
        UINT64 t0 = g.map[2 * k], t1 = g.map[2 * k + 1];
        if (t1 >= t0) { dn[nd].fv = s.fv; dn[nd].t0 = t0; dn[nd].t1 = t1; dn[nd].cpu = s.cpu; dn[nd].tid = s.tid; ++nd; }
        s.fv = 0;
        if (t1 < t0) continue;
        double ms = (double)(t1 - t0) * 1000.0 / (double)g.freq;
        LONGLONG a = GpuToQpc(g, t0), b = GpuToQpc(g, t1);
        g.busyMs += ms; g.timed++;
        if (ms > g.longestMs) { g.longestMs = ms; g.longestAt = MsOf(a); g.longestLists = s.lists; }
        if (s.bigBytes && ms >= 2 * s_minMs && s_mkLines < MAX_MK_LINES)
        {
            const BigCopy& c = s.big; char from[700] = "";
            ASFrameText(from, sizeof(from), c.fr, c.nfr);
            s_log("GPU COPY: submission ended %.1f ms (Q%d, %.2f ms): its largest buffer copy is %llu KB | to %p +%llu KB of %llu KB (heap type %d, CPU page %d, pool %d, flags 0x%X) | "
                  "from %p +%llu KB of %llu KB (heap type %d, CPU page %d, pool %d, flags 0x%X) | recorded by thread %lu from %s",
                  MsOf(b), g.idx, ms, (unsigned long long)(c.bytes >> 10), c.dst, (unsigned long long)(c.dstOff >> 10), (unsigned long long)(c.dstW >> 10), c.dstType, c.dstCpu, c.dstPool, c.dstFlags,
                  c.src, (unsigned long long)(c.srcOff >> 10), (unsigned long long)(c.srcW >> 10), c.srcType, c.srcCpu, c.srcPool, c.srcFlags, c.tid, from);
        }
        if (s.nmk > 0 && s.mk && g.mkMap)
        {
            bool slow = ms >= 2 * s_minMs;
            bool base = !slow && ms >= s_minMs && g.type == D3D12_COMMAND_LIST_TYPE_DIRECT && (s.cpu - g.mkBaseAt) >= (LONGLONG)(5 * s_qpf);
            if ((slow || base) && InterlockedIncrement(&s_mkLines) <= MAX_MK_LINES)
            {
                if (base) g.mkBaseAt = s.cpu;
                MarksLine(g, k, s, t0, t1, MsOf(b), ms, slow);
            }
        }
        char what[640] = "";
        if (s_listOps) { OpsAdd(g.secOps, s.ops); if (ms >= s_minMs) { strcpy_s(what, " | "); OpsText(what + 3, sizeof(what) - 3, s.ops); } }
        if (ms >= s_minMs && InterlockedIncrement(&s_gpuLines) <= MAX_GPU_LINES)
        {
            s_log("GPU: at %.1f ms Q%d %s submission %.2f ms on the GPU (ran %.1f - %.1f ms; submitted at %.1f by thread %lu, %d lists; started %.1f ms after it was submitted)%s",
                  MsOf(b), g.idx, TypeName(g.type), ms, MsOf(a), MsOf(b), MsOf(s.cpu), s.tid, s.lists, MsOf(a) - MsOf(s.cpu), what);
            // a long one: each list on its own line, so the pass that grew can be told from its neighbours
            if (s_listOps && ms >= 2 * s_minMs && s.nper > 1)
                for (int i = 0; i < s.nper; ++i)
                {
                    OpsText(what, sizeof(what), s.per[i]);
                    s_log("GPU LIST: submission ended %.1f ms, list %d of %d: %s%s%s%s", MsOf(b), i + 1, s.lists, what,
                          s.ev[i][0] ? " | first event \"" : "", s.ev[i], s.ev[i][0] ? "\"" : "");
                }
        }
    }
    // idle gaps: in submission order (fence values), the GPU end of one submission to the GPU start of the next
    if (nd > 1) qsort(dn, nd, sizeof(Done), DoneCmp);
    for (int i = 0; i < nd; ++i)
    {
        if (g.lastEnd && dn[i].t0 > g.lastEnd && g.type == D3D12_COMMAND_LIST_TYPE_DIRECT)
        {
            double gap = (double)(dn[i].t0 - g.lastEnd) * 1000.0 / (double)g.freq;
            if (gap >= s_gapMs && InterlockedIncrement(&s_gpuLines) <= MAX_GPU_LINES)
                s_log("GPU GAP: Q%d idle %.1f ms (%.1f - %.1f ms) - the next submission was handed in at %.1f ms by thread %lu and started %.1f ms later",
                      g.idx, gap, MsOf(GpuToQpc(g, g.lastEnd)), MsOf(GpuToQpc(g, dn[i].t0)), MsOf(dn[i].cpu), dn[i].tid, MsOf(GpuToQpc(g, dn[i].t0)) - MsOf(dn[i].cpu));
        }
        if (dn[i].t1 > g.lastEnd) g.lastEnd = dn[i].t1;
    }
}

bool GpuTimeWanted() { return s_gpuTimer != 0; }

void GpuTimeExecute(ID3D12CommandQueue* q, D3D12_COMMAND_LIST_TYPE type, int idx, UINT n, ID3D12CommandList* const* lists, PFN_Exec orig)
{
    GQ* g = (type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_COMPUTE) && n > 0 && n <= MAX_WRAP
          ? FindQ(q, type, idx) : NULL;
    if (!g) { orig(q, n, lists); return; }
    AcquireSRWLockExclusive(&g->submitLk);
    // claim a slot whose previous use the GPU has finished
    AcquireSRWLockExclusive(&g->lk);
    LARGE_INTEGER calNow; QueryPerformanceCounter(&calNow);
    if (calNow.QuadPart - g->calAt > (LONGLONG)s_qpf) { Harvest(*g); Calibrate(*g); }
    GSlot* s = &g->s[g->next];
    if (s->fv) Harvest(*g);
    bool ok = s->fv == 0;
    int k = g->next;
    if (ok) { s->fv = UINT64_MAX; g->next = (g->next + 1) % SLOTS; } else g->skipped++;
    ReleaseSRWLockExclusive(&g->lk);
    if (ok)
    {
        HRESULT hr = s->al->Reset();
        if (SUCCEEDED(hr)) hr = s->b->Reset(s->al, NULL);
        if (SUCCEEDED(hr)) { s->b->EndQuery(g->heap, D3D12_QUERY_TYPE_TIMESTAMP, 2 * k); hr = s->b->Close(); }
        if (SUCCEEDED(hr)) hr = s->e->Reset(s->al, NULL);
        if (SUCCEEDED(hr))
        {
            s->e->EndQuery(g->heap, D3D12_QUERY_TYPE_TIMESTAMP, 2 * k + 1);
            s->e->ResolveQueryData(g->heap, D3D12_QUERY_TYPE_TIMESTAMP, 2 * k, 2, g->rb, 2 * k * sizeof(UINT64));
            s->nmk = 0; s->bigBytes = 0;
            if (g->mkOk)
                for (UINT i = 0; i < n; ++i)
                {
                    LEnt* le = LFind(lists[i], false);
                    if (le && le->type1 && le->big && le->bigBytes > s->bigBytes) { s->big = *le->big; s->bigBytes = le->bigBytes; }
                    if (!le || !le->type1 || le->nm <= 0 || !le->mk) continue;
                    int take = le->nm; if (take > MK_PER) take = MK_PER;
                    if (s->nmk + take > MK_SLOT) take = MK_SLOT - s->nmk;
                    if (take <= 0) break;
                    if (!s->mk) s->mk = (Mk*)calloc(MK_SLOT, sizeof(Mk));
                    if (!s->mk) break;
                    s->e->ResolveQueryData(s_mkHeap, D3D12_QUERY_TYPE_TIMESTAMP, le->mkBase, (UINT)take, g->mkRb, ((UINT64)k * MK_SLOT + s->nmk) * sizeof(UINT64));
                    memcpy(s->mk + s->nmk, le->mk, take * sizeof(Mk));
                    s->mk[s->nmk].cls |= 0x80;   // a list starts here
                    s->nmk += take;
                }
            hr = s->e->Close();
        }
        if (FAILED(hr))
        {
            AcquireSRWLockExclusive(&g->lk); s->fv = 0; g->untimed++; ReleaseSRWLockExclusive(&g->lk);
            ok = false;
        }
    }
    if (!ok) { orig(q, n, lists); ReleaseSRWLockExclusive(&g->submitLk); return; }
    if (s_listOps)   // the lists are closed and not reset before they run: their counts are final (the slot is ours until fv is set)
    {
        ZeroMemory(&s->ops, sizeof(s->ops)); s->nper = 0;
        for (UINT i = 0; i < n; ++i)
        {
            LEnt* e = LFind(lists[i], false);
            if ((int)i < PER_LIST) { if (e) { s->per[i] = e->o; memcpy(s->ev[i], e->ev, sizeof(s->ev[i])); } else { ZeroMemory(&s->per[i], sizeof(Ops)); s->ev[i][0] = 0; } s->nper = (int)i + 1; }
            if (e) OpsAdd(s->ops, e->o);
            if (e && s_asSeq && e->seqFull >= s_asSeqMin && e->seq && InterlockedIncrement(&s_seqLines) <= 200)
            {
                size_t cap = 200 + (size_t)e->nseq * 64; char* out = (char*)malloc(cap);
                if (out)
                {
                    int p = 0; out[0] = 0;
                    for (int j = 0; j < e->nseq; ++j)
                    {
                        const SeqEv& v = e->seq[j];
                        if (v.k == 'B') App(out, cap, p, " B(f%X d%llX s%llX+%lluK t%u)", v.f, v.a & 0xFFFFFFFFFFull, v.b & 0xFFFFFFFFFFull, (unsigned long long)((v.c >> 32) / 4), (UINT)(v.c & 0xFFFFFFFF));
                        else if (v.k == 'R' || v.k == 'X') App(out, cap, p, " %c(f%X d%llX s%llX)", v.k, v.f, v.a & 0xFFFFFFFFFFull, v.b & 0xFFFFFFFFFFull);
                        else if (v.k == 'U') App(out, cap, p, " %sU%s%llX", v.n ? "|" : "", v.a ? ":" : "*", v.a & 0xFFFFFF);
                        else if (v.k == 'L') App(out, cap, p, " %sL:%llX", v.n ? "|" : "", v.a & 0xFFFFFF);
                        else if (v.k == 'T') App(out, cap, p, " %sT:%llX:%llX>%llX", v.n ? "|" : "", v.a & 0xFFFFFF, v.b, v.c);
                        else App(out, cap, p, " %c%u", v.k, (UINT)v.n);
                    }
                    s_log("AS SEQ: list %u of %u submitted at %.1f ms by thread %lu, %d full BLAS builds, %d calls from the first%s:%s", i + 1, n,
                          NowMs(), GetCurrentThreadId(), e->seqFull, e->nseq, e->nseq >= SEQ_MAX ? " (cut)" : "", out);
                    free(out);
                }
            }
        }
    }
    ID3D12CommandList* all[MAX_WRAP + 2];
    all[0] = s->b;
    for (UINT i = 0; i < n; ++i) all[1 + i] = lists[i];
    all[n + 1] = s->e;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    orig(q, n + 2, all);
    UINT64 v = ++g->fv;
    q->Signal(g->fence, v);
    AcquireSRWLockExclusive(&g->lk);
    s->cpu = now.QuadPart; s->lists = (int)n; s->tid = GetCurrentThreadId(); s->fv = v;
    ReleaseSRWLockExclusive(&g->lk);
    ReleaseSRWLockExclusive(&g->submitLk);
}

// ---- ray tracing builds ----------------------------------------------------------------------------------------
static const short kSched[] = {
    0x4D, 0x8D, 0x47, 0x70, 0x48, 0x8B, 0xD3, 0x49, 0x8B, 0xCF, 0xE8, -1, -1, -1, -1,   // lea r8,[r15+70h]; mov rdx,rbx; mov rcx,r15; call SetupBuildParams
    0x48, 0x8B, 0x43, 0x08, 0x8B, 0x48, 0x48, 0x48, 0x03, 0xF1,                         // mov rax,[rbx+8] (Owner); mov ecx,[rax+48h] (TotalPrimitiveCount); add rsi,rcx
    0x45, 0x84, 0xED, 0x75, -1, 0x48, 0x63, 0x05, -1, -1, -1, -1,                       // test r13b,r13b; jne; movsxd rax,[MaxBuiltPrimitivesPerFrame]
    0x48, 0x3B, 0xF0, 0x76, -1, 0x45, 0x32, 0xF6, 0xEB, -1,
    0xF3, 0x0F, 0x10, 0x05, -1, -1, -1, -1, 0xF3, 0x0F, 0x58, 0x43, 0x04, 0xF3, 0x0F, 0x11, 0x43, 0x04,   // BuildPriority += boost
    0x48, 0x83, 0xC3, 0x18, 0x48, 0x3B, 0xDF, 0x75, -1,
    0x49, 0x8B, 0x47, 0x70, 0x48, 0x8D, 0x55, -1, 0x48, 0x8B, 0x4D, -1, 0x48, 0x89, 0x45, -1,
    0x41, 0x8B, 0x47, 0x78, 0x89, 0x45, -1, 0x0F, 0x28, 0x45, -1, 0x66, 0x0F, 0x7F, 0x45, -1,
    0xE8                                                                                  // call BuildAccelerationStructures(cmdlist, TArrayView)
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

typedef UINT64 (*PFN_Setup)(void* mgr, BYTE* req, void* params);
typedef UINT64 (*PFN_BuildAS)(void* cmdlist, BYTE* view);
static PFN_Setup   o_Setup = NULL;
static PFN_BuildAS o_BuildAS = NULL;
static int   s_ownerOff = 8, s_primOff = 0x48, s_stride = 0;   // stride 0 = don't read build modes
static void* s_schedRet = NULL;   // return address of the scheduler's BuildAccelerationStructures call
static volatile LONG   s_qBlas = 0, s_qBad = 0, s_calls = 0, s_otherBuilds = 0, s_otherUpdates = 0, s_queueBatchSize = 0, s_otherCalls = 0;
static volatile LONG64 s_qTris = 0;
static void* s_obFr[16]; static USHORT s_obN = 0; static LONG s_obMax = 0;   // the frame's largest call from outside the queue

static UINT64 h_Setup(void* mgr, BYTE* req, void* params)
{
    __try
    {
        BYTE* owner = *(BYTE**)(req + s_ownerOff);
        InterlockedAdd64(&s_qTris, *(UINT32*)(owner + s_primOff));
        InterlockedIncrement(&s_qBlas);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { InterlockedIncrement(&s_qBad); }
    return o_Setup(mgr, req, params);
}
static UINT64 h_BuildAS(void* cmdlist, BYTE* view)
{
    bool fromQueue = _ReturnAddress() == s_schedRet;
    __try
    {
        BYTE* data = *(BYTE**)view; int num = *(int*)(view + 8);
        InterlockedIncrement(&s_calls);
        if (fromQueue) InterlockedAdd(&s_queueBatchSize, num);
        else
        {
            InterlockedIncrement(&s_otherCalls);
            int upd = 0;
            if (s_stride) for (int i = 0; i < num && i < 100000; ++i) upd += *(int*)(data + (SIZE_T)i * s_stride + 8) == 1;
            InterlockedAdd(&s_otherBuilds, num - upd); InterlockedAdd(&s_otherUpdates, upd);
            if (num - upd >= 8 && num - upd > s_obMax) { s_obMax = num - upd; s_obN = RtlCaptureStackBackTrace(1, 16, s_obFr, NULL); }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return o_BuildAS(cmdlist, view);
}

// ---- DriverCallLog -----------------------------------------------------------------------------------------------
// The graphics driver's own kernel calls (win32u NtGdiDdDDI*, MinHook): creating memory (CreateAllocation), mapping it
// for the CPU (Lock2), making it resident / evicting it, and every CPU wait on a GPU fence (the wait hook is
// Glidepath's own, which calls in here). A call of DriverCallMinMs or more gets a DRIVER: line: thread, time, what it
// asked for, the fences waited on with how far they were when the wait began and ended (paging queues' fences named,
// with the last MakeResident that asked for a value on them), and who called (the nearest frames + the game's frame).
// Once a second a DRIVER 1 s line: how many calls of each kind and their time. Measurement only.
#include <winternl.h>
#include <d3dkmthk.h>

static int    s_drvLog = 0;
static double s_drvMinMs = 2.0;
static volatile LONG s_drvLines = 0;
static const LONG MAX_DRV_LINES = 5000;
enum { DK_WAIT, DK_CREATE, DK_LOCK, DK_RESIDENT, DK_EVICT, DK_N };
static const char* const DK_NAME[DK_N] = { "waits", "CreateAllocation", "Lock2", "MakeResident", "Evict" };
static volatile LONG   s_dkCount[DK_N];
static volatile LONG64 s_dkTicks[DK_N], s_dkLongest[DK_N];
static LONGLONG s_drvSecStart = 0;

static thread_local int    t_inSubmit = 0, t_inRtPso = 0;   // set by glidepath.cpp around ExecuteCommandLists / state objects
static thread_local UINT64 t_expectBytes = 0;                // a create hook's size for the allocation it is about to make
void GpuDiagSubmitScope(int d) { t_inSubmit += d; }
void GpuDiagRtPsoScope(int d)  { t_inRtPso += d; }
void GpuDiagExpectBytes(UINT64 b) { t_expectBytes = b; }

struct SyncInfo
{
    UINT h; volatile UINT64* cpu; UINT pagingQueue;   // monitored fences (+ paging queues' fences)
    UINT64 sigValue; LONGLONG sigQpc; DWORD sigTid; BYTE sigKind; void* sigFrom[3];   // the last user-mode signal asked for it
};
static const char* const SIG_KIND[] = { "none", "CPU signal", "GPU signal", "GPU signal (2)", "hardware-queue signal" };
// the last few kernel graphics calls of each thread, printed with a slow wait: what the driver did just before
struct KmtNote { const char* what; LONGLONG qpc; LONGLONG ticks; UINT64 a, b, c; };
static const int HIST = 10;
static thread_local KmtNote t_hist[HIST];
static thread_local int t_histN = 0;
static void Note(const char* what, LONGLONG qpc, LONGLONG ticks, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0)
{
    KmtNote& k = t_hist[t_histN++ % HIST]; k.what = what; k.qpc = qpc; k.ticks = ticks; k.a = a; k.b = b; k.c = c;
}
static void History(char* out, size_t n, LONGLONG now)
{
    size_t p = 0; out[0] = 0;
    int cnt = t_histN < HIST ? t_histN : HIST;
    for (int i = cnt; i >= 1 && p < n - 1; --i)
    {
        const KmtNote& k = t_hist[(t_histN - i) % HIST];
        p += _snprintf_s(out + p, n - p, _TRUNCATE, "%s%s %.2f ms ago (%.2f ms", p ? "; " : "", k.what, (now - k.qpc) * 1000.0 / s_qpf, k.ticks * 1000.0 / s_qpf);
        if (k.a || k.b || k.c) p += _snprintf_s(out + p, n - p, _TRUNCATE, "; 0x%llX %llu %llu", (unsigned long long)k.a, (unsigned long long)k.b, (unsigned long long)k.c);
        p += _snprintf_s(out + p, n - p, _TRUNCATE, ")");
    }
}
struct AllocNote { UINT h; LONGLONG qpc; DWORD tid; UINT64 expect; BYTE hex[16]; UINT hexLen; };
static AllocNote s_allocs[256];
static volatile LONG s_allocN = 0;
static const int MAX_SYNC = 8192;
static SyncInfo s_sync[MAX_SYNC];
static SRWLOCK  s_syncLk = SRWLOCK_INIT;
struct PagingQ { UINT hq, hsync; volatile UINT64* cpu; UINT64 lastAsked; double lastAt; DWORD lastTid; };
static const int MAX_PQ = 16;
static PagingQ s_pq[MAX_PQ];
static volatile LONG s_npq = 0;

static SyncInfo* SyncFind(UINT h)   // under s_syncLk
{
    for (UINT i = (h * 2654435761u) % MAX_SYNC, n = 0; n < 64; ++n, i = (i + 1) % MAX_SYNC)
    {
        if (s_sync[i].h == h) return &s_sync[i];
        if (!s_sync[i].h) return NULL;
    }
    return NULL;
}
static void SyncAdd(UINT h, void* cpu, UINT pq)
{
    if (!h || !cpu) return;
    AcquireSRWLockExclusive(&s_syncLk);
    for (UINT i = (h * 2654435761u) % MAX_SYNC, n = 0; n < 64; ++n, i = (i + 1) % MAX_SYNC)
        if (!s_sync[i].h || s_sync[i].h == h || s_sync[i].h == 0xFFFFFFFF) { s_sync[i].h = h; s_sync[i].cpu = (volatile UINT64*)cpu; s_sync[i].pagingQueue = pq; break; }
    ReleaseSRWLockExclusive(&s_syncLk);
}
static UINT64 ReadFence(volatile UINT64* p)
{
    __try { return *p; } __except (EXCEPTION_EXECUTE_HANDLER) { return ~0ull; }
}
static PagingQ* PqOfSync(UINT hsync)
{
    for (LONG i = 0; i < s_npq && i < MAX_PQ; ++i) if (s_pq[i].hsync == hsync) return &s_pq[i];
    return NULL;
}
static PagingQ* PqOf(UINT hq)
{
    for (LONG i = 0; i < s_npq && i < MAX_PQ; ++i) if (s_pq[i].hq == hq) return &s_pq[i];
    return NULL;
}

static void Hex(char* out, size_t n, const BYTE* p, UINT len)
{
    size_t q = 0; out[0] = 0;
    __try { for (UINT i = 0; i < len && q + 3 < n; ++i) q += _snprintf_s(out + q, n - q, _TRUNCATE, "%02X", p[i]); }
    __except (EXCEPTION_EXECUTE_HANDLER) { _snprintf_s(out, n, _TRUNCATE, "(unreadable)"); }
}
static void ModOff(char* out, size_t n, void* a)   // module+offset for one address
{
    HMODULE m = NULL;
    if (!a || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) || !m) { _snprintf_s(out, n, _TRUNCATE, "?"); return; }
    char path[MAX_PATH]; GetModuleFileNameA(m, path, sizeof(path));
    const char* b = strrchr(path, '\\'); b = b ? b + 1 : path;
    char nm[40]; _snprintf_s(nm, sizeof(nm), _TRUNCATE, "%s", b); char* dot = strrchr(nm, '.'); if (dot) *dot = 0;
    _snprintf_s(out, n, _TRUNCATE, "%s+0x%llX", m == GetModuleHandleA(NULL) ? "exe" : nm, (unsigned long long)((BYTE*)a - (BYTE*)m));
}
static void NoteSignal(UINT h, UINT64 v, BYTE kind)   // who last asked for a signal of fence h, from user mode
{
    void* fr[12]; USHORT k = RtlCaptureStackBackTrace(2, 12, fr, NULL);
    void* keep[3] = {}; int kn = 0;
    HMODULE self = NULL; GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)&NoteSignal, &self);
    for (USHORT i = 0; i < k && kn < 3; ++i)
    {
        HMODULE m = NULL;
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)fr[i], &m) || !m || m == self) continue;
        char path[MAX_PATH]; GetModuleFileNameA(m, path, sizeof(path)); const char* b = strrchr(path, '\\'); b = b ? b + 1 : path;
        if (!_strnicmp(b, "win32u", 6) || !_strnicmp(b, "gdi32", 5) || !_strnicmp(b, "ntdll", 5) || !_strnicmp(b, "D3D12Core", 9)) continue;
        keep[kn++] = fr[i];
    }
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    AcquireSRWLockExclusive(&s_syncLk);
    SyncInfo* si = SyncFind(h);
    if (si) { si->sigValue = v; si->sigQpc = q.QuadPart; si->sigTid = GetCurrentThreadId(); si->sigKind = kind; memcpy(si->sigFrom, keep, sizeof(keep)); }
    ReleaseSRWLockExclusive(&s_syncLk);
}
static void NoteAlloc(UINT h, UINT64 expect, const BYTE* hex, UINT len)
{
    LONG i = (InterlockedIncrement(&s_allocN) - 1) & 255;
    AllocNote& a = s_allocs[i];
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    a.h = h; a.qpc = q.QuadPart; a.tid = GetCurrentThreadId(); a.expect = expect; a.hexLen = 0;
    __try { a.hexLen = len > 16 ? 16 : len; memcpy(a.hex, hex, a.hexLen); } __except (EXCEPTION_EXECUTE_HANDLER) { a.hexLen = 0; }
}
static const AllocNote* FindAlloc(UINT h)
{
    for (int i = 0; i < 256; ++i) if (s_allocs[i].h == h) return &s_allocs[i];
    return NULL;
}
static void ThreadLabel(char* out, size_t n)
{
    static thread_local char t_name[64] = "";
    static thread_local bool t_named = false;
    if (!t_named)
    {
        t_named = true;
        typedef HRESULT (WINAPI* PFN_GTD)(HANDLE, PWSTR*);
        static PFN_GTD gtd = (PFN_GTD)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");
        PWSTR w = NULL;
        if (gtd && SUCCEEDED(gtd(GetCurrentThread(), &w)) && w)
        {
            WideCharToMultiByte(CP_UTF8, 0, w, -1, t_name, sizeof(t_name), NULL, NULL);
            LocalFree(w);
        }
    }
    _snprintf_s(out, n, _TRUNCATE, "%s [%lu]", t_name[0] ? t_name : "thread", GetCurrentThreadId());
}

// nearest frames outside Glidepath and win32u/D3D12Core's thunks, module+offset; then the first frame in the game
static void CallerChain(char* out, size_t n)
{
    void* fr[40];
    USHORT k = RtlCaptureStackBackTrace(2, 40, fr, NULL);
    HMODULE self = NULL, exe = GetModuleHandleA(NULL);
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)&CallerChain, &self);
    size_t p = 0; int shown = 0; bool exeShown = false;
    out[0] = 0;
    for (USHORT i = 0; i < k && p < n - 1; ++i)
    {
        HMODULE m = NULL;
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)fr[i], &m) || !m) continue;
        if (m == self) continue;
        bool isExe = (m == exe);
        if (!isExe && shown >= 4) continue;
        char path[MAX_PATH]; GetModuleFileNameA(m, path, sizeof(path));
        const char* b = strrchr(path, '\\'); b = b ? b + 1 : path;
        char nm[40]; _snprintf_s(nm, sizeof(nm), _TRUNCATE, "%s", b);
        char* dot = strrchr(nm, '.'); if (dot) *dot = 0;
        if (!_stricmp(nm, "win32u") || !_stricmp(nm, "gdi32") || !_stricmp(nm, "ntdll")) continue;
        p += _snprintf_s(out + p, n - p, _TRUNCATE, "%s%s+0x%llX", p ? " < " : "", isExe ? "exe" : nm, (unsigned long long)((BYTE*)fr[i] - (BYTE*)m));
        if (isExe) { exeShown = true; break; }
        ++shown;
    }
    if (!exeShown && p < n - 1) _snprintf_s(out + p, n - p, _TRUNCATE, "%s(no game frame)", p ? " < " : "");
}

static void DrvCount(int kind, LONGLONG ticks)
{
    InterlockedIncrement(&s_dkCount[kind]);
    InterlockedAdd64(&s_dkTicks[kind], ticks);
    LONG64 cur = s_dkLongest[kind];
    while (ticks > cur) { LONG64 was = InterlockedCompareExchange64(&s_dkLongest[kind], ticks, cur); if (was == cur) break; cur = was; }
}
static bool DrvSlow(LONGLONG ticks) { return ticks * 1000.0 / s_qpf >= s_drvMinMs; }
static void DrvLine(LONGLONG t0, LONGLONG ticks, const char* what, const char* detail)
{
    if (InterlockedIncrement(&s_drvLines) > MAX_DRV_LINES) return;
    char thr[96], from[400];
    ThreadLabel(thr, sizeof(thr));
    CallerChain(from, sizeof(from));
    s_log("DRIVER: at %.1f ms %s %s %.2f ms | %s | from %s", MsOf(t0), thr, what, ticks * 1000.0 / s_qpf, detail, from);
}

typedef LONG (APIENTRY* PFN_KmtWaitCpu)(const void*);
bool GpuDriverLogOn() { return s_drvLog != 0; }
LONG GpuDriverWait(PFN_KmtWaitCpu orig, const void* args)
{
    const D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU* a = (const D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU*)args;
    const int MAXO = 4;
    UINT64 before[MAXO] = {};
    volatile UINT64* cpu[MAXO] = {};
    SyncInfo sig[MAXO] = {};
    UINT cnt = 0;
    __try
    {
        cnt = a->ObjectCount;
        AcquireSRWLockShared(&s_syncLk);
        for (UINT i = 0; i < cnt && i < MAXO; ++i)
        {
            SyncInfo* s = SyncFind(a->ObjectHandleArray[i]);
            cpu[i] = s ? s->cpu : NULL;
            if (s) sig[i] = *s;
            before[i] = cpu[i] ? ReadFence(cpu[i]) : ~0ull;
        }
        ReleaseSRWLockShared(&s_syncLk);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { cnt = 0; }
    LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0);
    LONG r = orig(args);
    QueryPerformanceCounter(&q1);
    LONGLONG dt = q1.QuadPart - q0.QuadPart;
    DrvCount(DK_WAIT, dt);
    if (DrvSlow(dt) && cnt)
    {
        char d[2200]; size_t p = 0;
        p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, "%u fence%s%s:", cnt, cnt == 1 ? "" : "s", a->hAsyncEvent ? " (async event)" : "");
        for (UINT i = 0; i < cnt && i < MAXO; ++i)
        {
            UINT h = a->ObjectHandleArray[i]; UINT64 want = a->FenceValueArray[i];
            UINT64 after = cpu[i] ? ReadFence(cpu[i]) : ~0ull;
            PagingQ* pq = PqOfSync(h);
            if (!cpu[i]) p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " 0x%X wants %llu (fence not seen created)", h, (unsigned long long)want);
            else p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " 0x%X wants %llu, was at %llu, now %llu", h, (unsigned long long)want, (unsigned long long)before[i], (unsigned long long)after);
            if (pq) p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " = PAGING FENCE of queue 0x%X (last MakeResident asked %llu at %.1f ms on [%lu])",
                                     pq->hq, (unsigned long long)pq->lastAsked, pq->lastAt, pq->lastTid);
            else if (cpu[i] && sig[i].pagingQueue == 0xFFFFFFFF) p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " = a HARDWARE QUEUE's progress fence");
            else if (cpu[i])
            {
                if (!sig[i].sigKind) p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " (no user-mode signal ever asked for this fence: the kernel/driver signals it)");
                else
                {
                    char f0[64], f1[64], f2[64]; ModOff(f0, sizeof(f0), sig[i].sigFrom[0]); ModOff(f1, sizeof(f1), sig[i].sigFrom[1]); ModOff(f2, sizeof(f2), sig[i].sigFrom[2]);
                    p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " (last signal asked: %llu, %s by [%lu] at %.1f ms from %s < %s < %s)",
                                     (unsigned long long)sig[i].sigValue, SIG_KIND[sig[i].sigKind], sig[i].sigTid, MsOf(sig[i].sigQpc), f0, f1, f2);
                }
            }
        }
        char h[1200]; History(h, sizeof(h), q0.QuadPart);
        p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " | this thread's calls before: %s", h);
        DrvLine(q0.QuadPart, dt, t_inSubmit ? "WAIT (inside ExecuteCommandLists)" : t_inRtPso ? "WAIT (inside a ray tracing state object call)" : "WAIT", d);
    }
    Note("Wait", q0.QuadPart, dt, cnt ? a->ObjectHandleArray[0] : 0, cnt ? a->FenceValueArray[0] : 0, cnt);
    return r;
}

typedef NTSTATUS (APIENTRY* PFN_Kmt)(void*);
static PFN_Kmt o_CreateAlloc, o_Lock2, o_MakeRes, o_Evict, o_CreatePq, o_CreateSync, o_DestroySync;
static volatile LONG s_allocDetail = 0, s_allocCalib = 0;
static const LONG MAX_ALLOC_DETAIL = 2500, MAX_ALLOC_CALIB = 300;
static NTSTATUS APIENTRY h_CreateAlloc(void* v)
{
    D3DKMT_CREATEALLOCATION* a = (D3DKMT_CREATEALLOCATION*)v;
    UINT64 expect = t_expectBytes;
    LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0);
    NTSTATUS r = o_CreateAlloc(v);
    QueryPerformanceCounter(&q1);
    LONGLONG dt = q1.QuadPart - q0.QuadPart;
    DrvCount(DK_CREATE, dt);
    __try { Note("CreateAllocation", q0.QuadPart, dt, a->pAllocationInfo2 && a->NumAllocations ? a->pAllocationInfo2[0].hAllocation : 0, *(UINT*)&a->Flags, a->NumAllocations); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    // which calls get a line: slow ones, every one made inside ExecuteCommandLists or a ray tracing state object
    // call (the driver's own memory), and the first few hundred the game's create hooks sized (to learn where the
    // driver's private data keeps the size)
    bool slow = DrvSlow(dt), inner = t_inSubmit || t_inRtPso;
    bool calib = !slow && !inner && expect && InterlockedIncrement(&s_allocCalib) <= MAX_ALLOC_CALIB;
    if (!slow && !inner && !calib) return r;
    char d[3200]; size_t p = 0;
    __try
    {
        p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, "%u allocation%s, flags 0x%X, %s%s%s, result 0x%lX",
                         a->NumAllocations, a->NumAllocations == 1 ? "" : "s", *(UINT*)&a->Flags,
                         a->Flags.CreateResource ? "with a resource" : "no resource", a->Flags.StandardAllocation ? ", standard" : "",
                         t_inSubmit ? ", inside ExecuteCommandLists" : t_inRtPso ? ", inside a ray tracing state object call" : "", (unsigned long)r);
        if (expect) p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " | the game asked for %llu bytes", (unsigned long long)expect);
        if (a->Flags.StandardAllocation && a->pStandardAllocation)
            p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " | standard: type %d, %llu bytes", (int)a->pStandardAllocation->Type,
                             (unsigned long long)a->pStandardAllocation->ExistingHeapData.Size);
        else if (a->PrivateDriverDataSize && a->pPrivateDriverData)
        {
            char hx[80]; Hex(hx, sizeof(hx), (const BYTE*)a->pPrivateDriverData, a->PrivateDriverDataSize < 32 ? a->PrivateDriverDataSize : 32);
            p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " | driver data %u bytes: %s", a->PrivateDriverDataSize, hx);
        }
        D3DDDI_ALLOCATIONINFO2* ai = a->pAllocationInfo2;
        UINT shown = a->NumAllocations < 2 ? a->NumAllocations : 2;
        for (UINT i = 0; ai && i < shown; ++i)
        {
            char hx[1300]; UINT hl = ai[i].PrivateDriverDataSize < 640 ? ai[i].PrivateDriverDataSize : 640;
            if (calib) hl = hl < 64 ? hl : 64;
            Hex(hx, sizeof(hx), (const BYTE*)ai[i].pPrivateDriverData, ai[i].pPrivateDriverData ? hl : 0);
            p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " | alloc %u: handle 0x%X, GPU VA 0x%llX, flags 0x%X, %s, data %u bytes: %s",
                             i, ai[i].hAllocation, (unsigned long long)ai[i].GpuVirtualAddress, *(UINT*)&ai[i].Flags,
                             ai[i].pSystemMem ? "from the caller's system memory" : "new memory", ai[i].PrivateDriverDataSize, hx);
            if (i == 0) NoteAlloc(ai[0].hAllocation, expect, (const BYTE*)ai[0].pPrivateDriverData, ai[0].pPrivateDriverData ? ai[0].PrivateDriverDataSize : 0);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " (details unreadable)"); }
    if (slow) DrvLine(q0.QuadPart, dt, "CreateAllocation", d);
    else if (InterlockedIncrement(&s_allocDetail) <= MAX_ALLOC_DETAIL)
    {
        char thr[96], from[400]; ThreadLabel(thr, sizeof(thr)); CallerChain(from, sizeof(from));
        s_log("DRIVER: at %.1f ms %s %s %.2f ms | %s | from %s", MsOf(q0.QuadPart), thr, calib ? "CreateAllocation (sizing sample)" : "CreateAllocation (driver's own)", dt * 1000.0 / s_qpf, d, from);
    }
    return r;
}
static NTSTATUS APIENTRY h_Lock2(void* v)
{
    D3DKMT_LOCK2* a = (D3DKMT_LOCK2*)v;
    LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0);
    NTSTATUS r = o_Lock2(v);
    QueryPerformanceCounter(&q1);
    LONGLONG dt = q1.QuadPart - q0.QuadPart;
    DrvCount(DK_LOCK, dt);
    Note("Lock2", q0.QuadPart, dt, a->hAllocation, *(UINT*)&a->Flags);
    if (DrvSlow(dt))
    {
        char d[400]; size_t p = 0;
        p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, "allocation 0x%X, flags 0x%X, result 0x%lX%s", a->hAllocation, *(UINT*)&a->Flags, (unsigned long)r,
                         t_inSubmit ? ", inside ExecuteCommandLists" : t_inRtPso ? ", inside a ray tracing state object call" : "");
        if (const AllocNote* n = FindAlloc(a->hAllocation))
        {
            char hx[40]; Hex(hx, sizeof(hx), n->hex, n->hexLen);
            p += _snprintf_s(d + p, sizeof(d) - p, _TRUNCATE, " | created %.1f ms ago by [%lu]%s, data starts %s", (q0.QuadPart - n->qpc) * 1000.0 / s_qpf, n->tid,
                             n->expect ? " for the game" : " (driver's own)", hx);
        }
        DrvLine(q0.QuadPart, dt, "Lock2", d);
    }
    return r;
}
static NTSTATUS APIENTRY h_MakeRes(void* v)
{
    D3DDDI_MAKERESIDENT* a = (D3DDDI_MAKERESIDENT*)v;
    UINT asked = a->NumAllocations;
    LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0);
    NTSTATUS r = o_MakeRes(v);
    QueryPerformanceCounter(&q1);
    LONGLONG dt = q1.QuadPart - q0.QuadPart;
    DrvCount(DK_RESIDENT, dt);
    Note("MakeResident", q0.QuadPart, dt, a->hPagingQueue, a->PagingFenceValue, asked);
    PagingQ* pq = PqOf(a->hPagingQueue);
    UINT64 at = pq && pq->cpu ? ReadFence(pq->cpu) : ~0ull;
    if (pq && a->PagingFenceValue) { pq->lastAsked = a->PagingFenceValue; pq->lastAt = MsOf(q0.QuadPart); pq->lastTid = GetCurrentThreadId(); }
    if (DrvSlow(dt))
    {
        char d[300];
        _snprintf_s(d, sizeof(d), _TRUNCATE, "%u of %u allocations on paging queue 0x%X, paging fence value %llu (queue at %llu), %llu bytes to trim, flags 0x%X, result 0x%lX%s",
                    a->NumAllocations, asked, a->hPagingQueue, (unsigned long long)a->PagingFenceValue, (unsigned long long)at,
                    (unsigned long long)a->NumBytesToTrim, *(UINT*)&a->Flags, (unsigned long)r, r == 0x103 ? " (pending: paging needed)" : "");
        DrvLine(q0.QuadPart, dt, "MakeResident", d);
    }
    return r;
}
static NTSTATUS APIENTRY h_Evict(void* v)
{
    D3DKMT_EVICT* a = (D3DKMT_EVICT*)v;
    LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0);
    NTSTATUS r = o_Evict(v);
    QueryPerformanceCounter(&q1);
    LONGLONG dt = q1.QuadPart - q0.QuadPart;
    DrvCount(DK_EVICT, dt);
    Note("Evict", q0.QuadPart, dt, 0, a->NumBytesToTrim, a->NumAllocations);
    if (DrvSlow(dt))
    {
        char d[200];
        _snprintf_s(d, sizeof(d), _TRUNCATE, "%u allocations, %llu bytes to trim, result 0x%lX", a->NumAllocations, (unsigned long long)a->NumBytesToTrim, (unsigned long)r);
        DrvLine(q0.QuadPart, dt, "Evict", d);
    }
    return r;
}
static PFN_Kmt o_SigCpu, o_SigGpu, o_SigGpu2, o_SigHwq;
static NTSTATUS APIENTRY h_SigCpu(void* v)
{
    D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU* a = (D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU*)v;
    __try { for (UINT i = 0; i < a->ObjectCount && i < 4; ++i) NoteSignal(a->ObjectHandleArray[i], a->FenceValueArray[i], 1); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return o_SigCpu(v);
}
static NTSTATUS APIENTRY h_SigGpu(void* v)
{
    D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU* a = (D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU*)v;
    __try { for (UINT i = 0; i < a->ObjectCount && i < 4; ++i) NoteSignal(a->ObjectHandleArray[i], a->MonitoredFenceValueArray[i], 2); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return o_SigGpu(v);
}
static NTSTATUS APIENTRY h_SigGpu2(void* v)
{
    D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2* a = (D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2*)v;
    __try { for (UINT i = 0; i < a->ObjectCount && i < 4; ++i) NoteSignal(a->ObjectHandleArray[i], a->MonitoredFenceValueArray ? a->MonitoredFenceValueArray[i] : a->FenceValue, 3); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return o_SigGpu2(v);
}
static NTSTATUS APIENTRY h_SigHwq(void* v)
{
    D3DKMT_SUBMITSIGNALSYNCOBJECTSTOHWQUEUE* a = (D3DKMT_SUBMITSIGNALSYNCOBJECTSTOHWQUEUE*)v;
    __try { for (UINT i = 0; i < a->ObjectCount && i < 4; ++i) NoteSignal(a->ObjectHandleArray[i], a->FenceValueArray[i], 4); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    __try { Note("SignalToHwQueue", q.QuadPart, 0, a->ObjectCount ? a->ObjectHandleArray[0] : 0, a->ObjectCount ? a->FenceValueArray[0] : 0, a->ObjectCount); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return o_SigHwq(v);
}
static PFN_Kmt o_UpdVa, o_MapVa, o_SubmitHwq, o_WaitHwq, o_CreateHwq;
static volatile LONG s_vaLines = 0, s_fenceLines = 0;
static NTSTATUS APIENTRY h_UpdVa(void* v)
{
    D3DKMT_UPDATEGPUVIRTUALADDRESS* a = (D3DKMT_UPDATEGPUVIRTUALADDRESS*)v;
    LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0);
    NTSTATUS r = o_UpdVa(v);
    QueryPerformanceCounter(&q1);
    LONGLONG dt = q1.QuadPart - q0.QuadPart;
    UINT64 mapped = 0, unmapped = 0; UINT nMap = 0, nUnmap = 0, nOther = 0;
    __try
    {
        for (UINT i = 0; i < a->NumOperations && i < 4096; ++i)
        {
            const D3DDDI_UPDATEGPUVIRTUALADDRESS_OPERATION& o = a->Operations[i];
            if (o.OperationType == D3DDDI_UPDATEGPUVIRTUALADDRESS_MAP) { ++nMap; mapped += o.Map.SizeInBytes; }
            else if (o.OperationType == D3DDDI_UPDATEGPUVIRTUALADDRESS_UNMAP) { ++nUnmap; unmapped += o.Unmap.SizeInBytes; }
            else ++nOther;
        }
        Note("UpdateGpuVirtualAddress", q0.QuadPart, dt, a->hFenceObject, a->FenceValue, mapped);
        if ((t_inSubmit || t_inRtPso || DrvSlow(dt)) && InterlockedIncrement(&s_vaLines) <= 3000)
        {
            char thr[96], from[400]; ThreadLabel(thr, sizeof(thr)); CallerChain(from, sizeof(from));
            s_log("DRIVER: at %.1f ms %s UpdateGpuVirtualAddress %.2f ms | fence 0x%X to reach %llu%s | %u map (%llu bytes), %u unmap (%llu bytes), %u other%s | result 0x%lX | from %s",
                  MsOf(q0.QuadPart), thr, dt * 1000.0 / s_qpf, a->hFenceObject, (unsigned long long)a->FenceValue, a->Flags.DoNotWait ? " (no wait)" : "",
                  nMap, (unsigned long long)mapped, nUnmap, (unsigned long long)unmapped, nOther,
                  t_inSubmit ? ", inside ExecuteCommandLists" : t_inRtPso ? ", inside a ray tracing state object call" : "", (unsigned long)r, from);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}
static NTSTATUS APIENTRY h_MapVa(void* v)
{
    D3DDDI_MAPGPUVIRTUALADDRESS* a = (D3DDDI_MAPGPUVIRTUALADDRESS*)v;
    LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0);
    NTSTATUS r = o_MapVa(v);
    QueryPerformanceCounter(&q1);
    LONGLONG dt = q1.QuadPart - q0.QuadPart;
    __try
    {
        Note("MapGpuVirtualAddress", q0.QuadPart, dt, a->hAllocation, a->PagingFenceValue, a->SizeInPages * 4096ull);
        if ((t_inSubmit || t_inRtPso || DrvSlow(dt)) && InterlockedIncrement(&s_vaLines) <= 3000)
        {
            char thr[96], from[400]; ThreadLabel(thr, sizeof(thr)); CallerChain(from, sizeof(from));
            s_log("DRIVER: at %.1f ms %s MapGpuVirtualAddress %.2f ms | allocation 0x%X, %llu bytes at offset %llu, paging queue 0x%X fence to reach %llu, VA 0x%llX%s | result 0x%lX | from %s",
                  MsOf(q0.QuadPart), thr, dt * 1000.0 / s_qpf, a->hAllocation, (unsigned long long)a->SizeInPages * 4096ull, (unsigned long long)a->OffsetInPages * 4096ull,
                  a->hPagingQueue, (unsigned long long)a->PagingFenceValue, (unsigned long long)a->VirtualAddress,
                  t_inSubmit ? ", inside ExecuteCommandLists" : t_inRtPso ? ", inside a ray tracing state object call" : "", (unsigned long)r, from);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}
static NTSTATUS APIENTRY h_SubmitHwq(void* v)
{
    D3DKMT_SUBMITCOMMANDTOHWQUEUE* a = (D3DKMT_SUBMITCOMMANDTOHWQUEUE*)v;
    LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0);
    NTSTATUS r = o_SubmitHwq(v);
    QueryPerformanceCounter(&q1);
    __try { Note("SubmitToHwQueue", q0.QuadPart, q1.QuadPart - q0.QuadPart, a->hHwQueue, a->HwQueueProgressFenceId, a->CommandLength); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}
static NTSTATUS APIENTRY h_WaitHwq(void* v)
{
    D3DKMT_SUBMITWAITFORSYNCOBJECTSTOHWQUEUE* a = (D3DKMT_SUBMITWAITFORSYNCOBJECTSTOHWQUEUE*)v;
    LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0);
    NTSTATUS r = o_WaitHwq(v);
    QueryPerformanceCounter(&q1);
    __try { Note("QueueWaitForFence", q0.QuadPart, q1.QuadPart - q0.QuadPart, a->ObjectCount ? a->ObjectHandleArray[0] : 0, a->ObjectCount ? a->FenceValueArray[0] : 0, a->hHwQueue); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}
static NTSTATUS APIENTRY h_CreateHwq(void* v)
{
    D3DKMT_CREATEHWQUEUE* a = (D3DKMT_CREATEHWQUEUE*)v;
    NTSTATUS r = o_CreateHwq(v);
    if (r >= 0)
    {
        SyncAdd(a->hHwQueueProgressFence, a->HwQueueProgressFenceCPUVirtualAddress, 0xFFFFFFFF);   // marked as a hardware queue's progress fence
        char thr[96], from[400]; ThreadLabel(thr, sizeof(thr)); CallerChain(from, sizeof(from));
        s_log("DRIVER: hardware queue 0x%X created (progress fence 0x%X, flags 0x%X) by %s from %s", a->hHwQueue, a->hHwQueueProgressFence, *(UINT*)&a->Flags, thr, from);
    }
    return r;
}
static NTSTATUS APIENTRY h_CreatePq(void* v)
{
    D3DKMT_CREATEPAGINGQUEUE* a = (D3DKMT_CREATEPAGINGQUEUE*)v;
    NTSTATUS r = o_CreatePq(v);
    if (r >= 0 && a->hPagingQueue)
    {
        LONG i = InterlockedIncrement(&s_npq) - 1;
        if (i < MAX_PQ) { s_pq[i].hq = a->hPagingQueue; s_pq[i].hsync = a->hSyncObject; s_pq[i].cpu = (volatile UINT64*)a->FenceValueCPUVirtualAddress; s_pq[i].lastTid = 0; }
        SyncAdd(a->hSyncObject, a->FenceValueCPUVirtualAddress, a->hPagingQueue);
        char thr[96]; ThreadLabel(thr, sizeof(thr));
        s_log("DRIVER: paging queue 0x%X created (fence 0x%X, priority %d) by %s", a->hPagingQueue, a->hSyncObject, (int)a->Priority, thr);
    }
    return r;
}
static NTSTATUS APIENTRY h_CreateSync(void* v)
{
    D3DKMT_CREATESYNCHRONIZATIONOBJECT2* a = (D3DKMT_CREATESYNCHRONIZATIONOBJECT2*)v;
    NTSTATUS r = o_CreateSync(v);
    if (r >= 0 && a->Info.Type == D3DDDI_MONITORED_FENCE)
    {
        SyncAdd(a->hSyncObject, a->Info.MonitoredFence.FenceValueCPUVirtualAddress, 0);
        if (InterlockedIncrement(&s_fenceLines) <= 400)
        {
            char thr[96], from[400]; ThreadLabel(thr, sizeof(thr)); CallerChain(from, sizeof(from));
            s_log("DRIVER: fence 0x%X created (monitored, starts at %llu, flags 0x%X) by %s from %s", a->hSyncObject,
                  (unsigned long long)a->Info.MonitoredFence.InitialFenceValue, *(UINT*)&a->Info.Flags, thr, from);
        }
    }
    return r;
}
static NTSTATUS APIENTRY h_DestroySync(void* v)
{
    UINT h = ((D3DKMT_DESTROYSYNCHRONIZATIONOBJECT*)v)->hSyncObject;
    AcquireSRWLockExclusive(&s_syncLk);
    SyncInfo* s = SyncFind(h);
    if (s) { s->h = 0xFFFFFFFF; s->cpu = NULL; }   // tombstone keeps the probe chain intact
    ReleaseSRWLockExclusive(&s_syncLk);
    return o_DestroySync(v);
}

static void DriverLogInit(PFN_Hook hook)
{
    HMODULE w = LoadLibraryA("win32u.dll");
    struct { const char* fn; void* det; PFN_Kmt* orig; } hs[] = {
        { "NtGdiDdDDICreateAllocation", (void*)h_CreateAlloc, &o_CreateAlloc },
        { "NtGdiDdDDILock2", (void*)h_Lock2, &o_Lock2 },
        { "NtGdiDdDDIMakeResident", (void*)h_MakeRes, &o_MakeRes },
        { "NtGdiDdDDIEvict", (void*)h_Evict, &o_Evict },
        { "NtGdiDdDDICreatePagingQueue", (void*)h_CreatePq, &o_CreatePq },
        { "NtGdiDdDDICreateSynchronizationObject", (void*)h_CreateSync, &o_CreateSync },
        { "NtGdiDdDDIDestroySynchronizationObject", (void*)h_DestroySync, &o_DestroySync },
        { "NtGdiDdDDISignalSynchronizationObjectFromCpu", (void*)h_SigCpu, &o_SigCpu },
        { "NtGdiDdDDISignalSynchronizationObjectFromGpu", (void*)h_SigGpu, &o_SigGpu },
        { "NtGdiDdDDISignalSynchronizationObjectFromGpu2", (void*)h_SigGpu2, &o_SigGpu2 },
        { "NtGdiDdDDISubmitSignalSyncObjectsToHwQueue", (void*)h_SigHwq, &o_SigHwq },
        { "NtGdiDdDDIUpdateGpuVirtualAddress", (void*)h_UpdVa, &o_UpdVa },
        { "NtGdiDdDDIMapGpuVirtualAddress", (void*)h_MapVa, &o_MapVa },
        { "NtGdiDdDDISubmitCommandToHwQueue", (void*)h_SubmitHwq, &o_SubmitHwq },
        { "NtGdiDdDDISubmitWaitForSyncObjectsToHwQueue", (void*)h_WaitHwq, &o_WaitHwq },
        { "NtGdiDdDDICreateHwQueue", (void*)h_CreateHwq, &o_CreateHwq },
    };
    char got[512] = "", bad[256] = "";
    bool syncOk = true;
    for (auto& h : hs)
    {
        void* t = w ? (void*)GetProcAddress(w, h.fn) : NULL;
        bool ok = t && hook(t, h.det, (void**)h.orig);
        char* dst = ok ? got : bad; size_t dn = ok ? sizeof(got) : sizeof(bad);
        _snprintf_s(dst + strlen(dst), dn - strlen(dst), _TRUNCATE, "%s%s", dst[0] ? ", " : "", h.fn + 10);
        if (!ok && (h.orig == &o_CreateSync || h.orig == &o_DestroySync)) syncOk = false;
    }
    if (!syncOk) s_log("DRIVER CALLS: a sync object hook failed - fence values in WAIT lines may be missing");
    s_log("DRIVER CALLS: on - calls of %.1f ms or more are logged; hooked %s%s%s", s_drvMinMs, got, bad[0] ? " | FAILED " : "", bad);
}

static volatile LONG s_rtpsoLines = 0;
void GpuDiagRtPso(const char* call, LONGLONG t0, LONGLONG t1, UINT subobjects, bool hasParent, long hr)
{
    if (!s_drvLog || InterlockedIncrement(&s_rtpsoLines) > 1500) return;
    char thr[96]; ThreadLabel(thr, sizeof(thr));
    s_log("RTPSO: at %.1f ms %s on %s took %.1f ms (%u subobjects%s) -> 0x%lX, ended at %.1f ms", MsOf(t0), call, thr, (t1 - t0) * 1000.0 / s_qpf,
          subobjects, hasParent ? ", added to an existing pipeline" : "", hr, MsOf(t1));
}

static void DriverSecond(LONGLONG now)
{
    if (!s_drvSecStart) { s_drvSecStart = now; return; }
    if (now - s_drvSecStart < (LONGLONG)s_qpf) return;
    char line[600]; size_t p = 0;
    for (int k = 0; k < DK_N; ++k)
    {
        LONG c = InterlockedExchange(&s_dkCount[k], 0);
        LONG64 t = InterlockedExchange64(&s_dkTicks[k], 0), lg = InterlockedExchange64(&s_dkLongest[k], 0);
        p += _snprintf_s(line + p, sizeof(line) - p, _TRUNCATE, "%s%s %ld (%.1f ms, longest %.2f)", p ? " | " : "", DK_NAME[k], c, t * 1000.0 / s_qpf, lg * 1000.0 / s_qpf);
    }
    if (InterlockedIncrement(&s_drvLines) <= MAX_DRV_LINES) s_log("DRIVER 1 s at %.1f ms: %s", MsOf(now), line);
    s_drvSecStart = now;
}

// GLIDEPATH 0.6.9: FOCUS lines. In Wukong runs 60-62 (2026-12-07) every recurring 16-45 ms gameplay stall followed
// the game's window losing the foreground for ~10 ms (an admin console, the taskbar's search host, explorer) and
// taking it back: the display planes are reconfigured and the NVIDIA kernel driver's flip for that spun 17-33 ms
// on the display scheduler thread, with the game's own paging and command submission queued behind it. One
// GetForegroundWindow per frame; a line only when the owner changes, naming who took it.
static void FocusFrame()
{
    static HWND last = (HWND)(intptr_t)-1;
    static double lostAt = -1;
    static int lines = 0;
    HWND fg = GetForegroundWindow();
    if (fg == last) return;
    last = fg;
    if (lines >= 400) return;                                   // a focus-stealing loop must not flood the log
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    double now = NowMs();
    if (pid == GetCurrentProcessId())
    {
        if (lostAt >= 0 && ++lines) s_log("FOCUS: at %.1f ms the game is the foreground window again, %.1f ms after losing it", now, now - lostAt);
        lostAt = -1;
        return;
    }
    char cls[128] = "", title[160] = "", exe[MAX_PATH] = "";
    if (fg) { GetClassNameA(fg, cls, sizeof cls); GetWindowTextA(fg, title, sizeof title); }   // cached title, no cross-process message
    if (pid)
    {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (h) { DWORD n = MAX_PATH; if (!QueryFullProcessImageNameA(h, 0, exe, &n)) exe[0] = 0; CloseHandle(h); }
        else strcpy_s(exe, "(elevated process - name not readable)");
    }
    const char* base = strrchr(exe, '\\'); base = base ? base + 1 : exe;
    lostAt = now; ++lines;
    s_log("FOCUS: at %.1f ms another window took the foreground: class '%s' title '%s' pid %lu %s", now, cls, title, (unsigned long)pid, base);
}

// ---- per frame (Glidepath's present hook) ------------------------------------------------------------------------
void GpuDiagFrame()
{
    FocusFrame();
    if (s_drvLog) { LARGE_INTEGER n; QueryPerformanceCounter(&n); DriverSecond(n.QuadPart); }
    if (s_rtLog && o_BuildAS)
    {
        LONG qb = InterlockedExchange(&s_qBlas, 0), qbs = InterlockedExchange(&s_queueBatchSize, 0);
        LONG64 tris = InterlockedExchange64(&s_qTris, 0);
        LONG ob = InterlockedExchange(&s_otherBuilds, 0), ou = InterlockedExchange(&s_otherUpdates, 0);
        LONG oc = InterlockedExchange(&s_otherCalls, 0); InterlockedExchange(&s_calls, 0);
        LONG big = s_obMax; s_obMax = 0;
        if ((qb > 0 || ob >= 16) && InterlockedIncrement(&s_rtLines) <= MAX_RT_LINES)
        {
            char from[700] = "";
            if (big) ASFrameText(from, sizeof(from), s_obFr, s_obN);
            s_log("RTBUILD: at %.1f ms this frame: %ld BLAS from the build queue (%lld triangles, batch of %ld; %ld unreadable) | other callers: %ld full builds + %ld updates in %ld calls%s%s",
                  NowMs(), qb, (long long)tris, qbs, (long)s_qBad, ob, ou, oc, big ? " | largest call recorded from " : "", from);
        }
    }
    if (!s_gpuTimer) return;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!s_secStart) s_secStart = now.QuadPart;
    bool sec = (now.QuadPart - s_secStart) >= (LONGLONG)s_qpf;
    if (s_listOps > 1) ASFrame(MsOf(now.QuadPart), sec);
    char line[2400]; int lp = 0;
    LONG n = s_nq;
    for (LONG i = 0; i < n; ++i)
    {
        GQ& g = s_q[i];
        if (g.bad) continue;
        if (!TryAcquireSRWLockExclusive(&g.lk)) continue;   // a submitter holds it briefly; next frame
        Harvest(g);   // the clock is read again at the queue's next submission: the queue may be gone by now
        if (sec)
        {
            double span = (now.QuadPart - s_secStart) * 1000.0 / s_qpf;
            lp += _snprintf_s(line + lp, sizeof(line) - lp, _TRUNCATE, "%sQ%d %s busy %.0f%% (%d timed, longest %.1f ms at %.1f ms with %d lists%s)",
                              lp ? " | " : "", g.idx, TypeName(g.type), span > 0 ? 100.0 * g.busyMs / span : 0, g.timed, g.longestMs, g.longestAt, g.longestLists,
                              g.skipped || g.untimed ? ", some not timed" : "");
            if (s_listOps && g.timed && lp > 0 && lp < (int)sizeof(line) - 8)
            {
                char what[640]; OpsText(what, sizeof(what), g.secOps);
                int r = _snprintf_s(line + lp, sizeof(line) - lp, _TRUNCATE, " [%s]", what);
                lp = r < 0 ? (int)sizeof(line) - 1 : lp + r;
            }
            ZeroMemory(&g.secOps, sizeof(g.secOps));
            g.busyMs = g.longestMs = g.longestAt = 0; g.longestLists = g.timed = g.skipped = g.untimed = 0;
        }
        ReleaseSRWLockExclusive(&g.lk);
    }
    if (sec)
    {
        if (lp && InterlockedIncrement(&s_gpuLines) <= MAX_GPU_LINES) s_log("GPU 1 s at %.1f ms: %s", MsOf(now.QuadPart), line);
        s_secStart = now.QuadPart;
    }
}

void GpuDiagInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    s_log = log;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpf = (double)f.QuadPart;
    s_gpuTimer = GetPrivateProfileIntA("Diagnostics", "GpuTimer", 0, ini);
    s_rtLog    = GetPrivateProfileIntA("Diagnostics", "RtBuildLog", 0, ini);
    char v[32];
    GetPrivateProfileStringA("Diagnostics", "GpuTimerMinMs", "4", v, sizeof(v), ini);
    s_minMs = atof(v); if (s_minMs < 0.1) s_minMs = 0.1;
    GetPrivateProfileStringA("Diagnostics", "GpuTimerGapMs", "6", v, sizeof(v), ini);
    s_gapMs = atof(v); if (s_gapMs < 1) s_gapMs = 1;
    if (s_gpuTimer) log("GPU TIMER: on - submissions of %.1f ms or more on the GPU are logged, and each queue's busy time once a second", s_minMs);
    s_listOps = s_gpuTimer ? GetPrivateProfileIntA("Diagnostics", "GpuListOps", 0, ini) : 0;
    if (s_listOps > 3) s_listOps = 3;
    s_listOps3 = s_listOps > 2;
    s_asSeq = s_listOps > 1 ? GetPrivateProfileIntA("Diagnostics", "AsSequence", 0, ini) : 0;
    s_asSeqMin = GetPrivateProfileIntA("Diagnostics", "AsSequenceMin", 20, ini);
    if (s_asSeq) log("AS SEQ: on - lists with %d or more full BLAS builds are written out call by call", s_asSeqMin);
    if (s_listOps) log("GPU LIST OPS: on (level %d%s) - GPU: lines say what their command lists held", s_listOps, s_listOps > 2 ? ", ray tracing calls too, timestamps inside the lists" : s_listOps > 1 ? ", ray tracing calls too" : "");
    s_drvLog = GetPrivateProfileIntA("Diagnostics", "DriverCallLog", 0, ini);
    GetPrivateProfileStringA("Diagnostics", "DriverCallMinMs", "2", v, sizeof(v), ini);
    s_drvMinMs = atof(v); if (s_drvMinMs < 0.1) s_drvMinMs = 0.1;
    if (s_drvLog) DriverLogInit(hook);
    if (!s_rtLog) return;
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    const int L = sizeof(kSched) / sizeof(kSched[0]);
    BYTE* m = NULL; int hits = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections && !m; ++i)
        if (sec[i].Characteristics & IMAGE_SCN_CNT_CODE)
            m = Find(base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, kSched, L, &hits);
    if (!m || hits != 1) { log("RTBUILD: the ray tracing build scheduler was found %d times (need exactly 1) - not logged", hits); return; }
    BYTE* setup = m + 15 + *(INT32*)(m + 11);
    BYTE* build = m + L + 4 + *(INT32*)(m + L);
    s_schedRet = m + L + 4;
    s_ownerOff = m[18]; s_primOff = m[21];
    // BuildAccelerationStructures walks the params with "shl rax, 5" (32-byte entries; entry + 8 = build mode)
    for (int i = 0; i < 0x80; ++i)
        if (build[i] == 0x48 && build[i + 1] == 0xC1 && build[i + 2] == 0xE0 && build[i + 3] == 0x05) { s_stride = 32; break; }
    bool a = hook(setup, (void*)h_Setup, (void**)&o_Setup);
    bool b = hook(build, (void*)h_BuildAS, (void**)&o_BuildAS);
    log("RTBUILD: %s - scheduler at exe+0x%llX, SetupBuildParams exe+0x%llX (%s), BuildAccelerationStructures exe+0x%llX (%s), request owner +0x%X, triangles +0x%X, build modes %s",
        a && b ? "on" : "PARTLY FAILED", (unsigned long long)(m - base), (unsigned long long)(setup - base), a ? "hooked" : "FAILED",
        (unsigned long long)(build - base), b ? "hooked" : "FAILED", s_ownerOff, s_primOff, s_stride ? "read" : "not read (layout not recognised)");
    if (!b) o_BuildAS = NULL;
}
