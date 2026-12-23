// ============================================================================
//  rtpso.cpp - GLIDEPATH 0.7.4: ray tracing pipeline recorder and preloader
// ----------------------------------------------------------------------------
//  pso.cpp records and preloads the game's graphics and compute pipelines.
//  Ray tracing pipelines are another call - ID3D12Device5::CreateStateObject
//  (and ID3D12Device7::AddToStateObject) - and were only measured. In Cronos:
//  The New Dawn (2026-12-09) the game asks for 223 of them at once when play
//  starts and its render thread waits for all of them: 1495 ms on the first
//  launch, 437 ms on the next one even with the driver's shader cache warm
//  (4.7 s of CPU time spread over the game's workers), plus a few more later
//  in play (263 ms, then 32 ms).
//
//  RECORD: every state object the game creates is written to
//  glidepath_rtpipelines.bin beside the DLL: its description with each
//  pointer replaced by what it points to - DXIL libraries by digest (their
//  bytes stored once), root signatures by the hash pso.cpp gives them (their
//  blobs stored once), collections by their own key's hash.
//  PRELOAD: at the next launch, once the game's device exists, every recorded
//  state object is built on low-priority background threads, in the order
//  the game made them (a collection before the pipelines that use it).
//  HOLD: each one built (preloaded or the game's own) is kept, and when the
//  game asks for one that already exists it gets that one back at once. One
//  still being built is waited for rather than built twice.
//
//  File: "GPRTSO01" + u64 size of the game's exe (another exe starts a new
//  file), then records: u8 kind, u32 length, payload.
//    'S' DXIL library: 16-byte digest, bytecode
//    'R' root signature: u64 hash, serialized blob
//    'O' state object: u32 seconds after the device appeared, key
//  REPAIR (first launch): Cronos also tries to prepare its material hit
//  shaders at startup - 1162 collections - but passes them the global root
//  signature of its Lumen passes, and D3D12 rejects every one (0x80070057).
//  During play it makes the same collections with another global root
//  signature (checked outside the game: the same shader is rejected in
//  0.2 ms with the first, built in 83 ms with the second). A rejected
//  collection is built again in the background with the global root
//  signature that fits - the one learned from the game's own successful
//  objects first, else each root signature the game has made, until D3D12
//  accepts it - and held, so the game gets it at once when play asks for
//  it. The game's own call still gets its rejection, as before. On a first
//  launch the fitting root signature doesn't exist yet at the menu (Cronos
//  makes it when play starts); the rejected collections wait for it and are
//  all built in the background as soon as the game makes it.
//
//  The file holds the game's own compiled shaders, so it stays on the
//  player's PC: it is built by playing, never shipped.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <io.h>
#include <string.h>
#include <string>
#include <vector>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <emmintrin.h>
#include <intrin.h>
#include "nvext.h"

typedef HRESULT (STDMETHODCALLTYPE* PFN_CSO)(ID3D12Device*, const D3D12_STATE_OBJECT_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_ATSO)(ID3D12Device*, const D3D12_STATE_OBJECT_DESC*, ID3D12StateObject*, REFIID, void**);
typedef void (*PFN_Log)(const char*, ...);

bool PsoRootSigBytes(UINT64 h, std::vector<BYTE>& out);   // pso.cpp: a root signature's blob by its hash
void PsoLiveRootSigs(std::vector<UINT64>& out);           // pso.cpp: root signatures the game has made (hashes)
bool PsoDxbcOk(const BYTE* code, size_t size);            // pso.cpp: a shader container's own checksum holds
void PsoWaitPreloadTime(const char* who);                 // pso.cpp: game up, no device made for 3 s (0.7.7)
void PsoBgBuildBegin();                                   // pso.cpp: a background build - waits while a device is made
void PsoBgBuildEnd();
void PsoRaiseBuilder(DWORD tid);                          // pso.cpp: a game thread waits on that builder - raise it

static PFN_Log s_log = NULL;
#define RLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

// pso.cpp puts the hash of a root signature's blob on each one (the same GUID as there)
static const GUID GUID_GpRootSigHash = { 0x7c1f4e2a, 0x6b1d, 0x4c0e, { 0x9a, 0x51, 0x3f, 0x22, 0x8d, 0x41, 0x0b, 0x77 } };
// and this module puts the hash of a state object's key on each state object
static const GUID GUID_GpRtKey = { 0x2d8b5c61, 0x93a4, 0x4f17, { 0xb0, 0x2e, 0x6c, 0x15, 0x7a, 0x9e, 0x44, 0xd3 } };

// 0.8.0: what NVIDIA's shader extensions need (NvExt), on each state object that has them, for the pipelines built from it
static const GUID GUID_GpNvExt = { 0x5b1e07d4, 0x2c8f, 0x4a63, { 0x8d, 0x19, 0xe2, 0x70, 0x3a, 0xb5, 0x96, 0x0c } };

static const char FILE_MAGIC[8] = { 'G', 'P', 'R', 'T', 'S', 'O', '0', '1' };

struct Blob { const BYTE* p; UINT32 n; };

// ----------------------------------------------------------------------------
// State
// ----------------------------------------------------------------------------
static int s_on = 1, s_threads = 0, s_repair = 1;
static char s_path[MAX_PATH];
static UINT64 s_exeSize, s_otherExe;
static HANDLE s_loaded;
static LONGLONG s_freq, s_t0;
static ID3D12Device* s_dev;
static PFN_CSO s_oCSO;
static PFN_ATSO s_oATSO;

enum { ST_QUEUED = 0, ST_BUILDING = 1, ST_READY = 2, ST_FAILED = 3 };
struct Held { ID3D12StateObject* obj = NULL; int state = ST_QUEUED; DWORD builder = 0; };   // builder: a background thread building it (0.7.7)

static SRWLOCK s_lock = SRWLOCK_INIT;                        // everything below
static CONDITION_VARIABLE s_cv = CONDITION_VARIABLE_INIT;    // a state object finished (ready or failed)
static std::unordered_map<std::string, Held> s_held;         // by key hash (16 bytes)
static std::unordered_set<std::string> s_knownObj;           // key hashes in the file
static std::unordered_set<std::string> s_knownLib;           // library digests in the file
static std::unordered_set<UINT64> s_knownRs;                 // root signature hashes in the file
static std::unordered_map<std::string, Blob> s_libBytes;     // for the preload (into s_fileBuf)
static std::unordered_map<UINT64, Blob> s_rsBytes;           // for the preload (into s_fileBuf)
static std::unordered_map<UINT64, ID3D12RootSignature*> s_rsMade;   // the preload's root signatures
static std::vector<std::string> s_work;                      // keys to preload, in the order recorded
static std::vector<BYTE> s_fileBuf;                          // stays: repairs and the recipe read libraries from it (biggest seen: 18 MB)
static bool s_fileFull = false;                              // nothing more is written this session (too big, or not readable now)
static const long long FILE_MAX = 1024ll << 20;
// Every state object kept is memory the driver can't free, and a game that keeps growing its pipeline (AddToStateObject)
// makes a new, bigger one each time. Past these, new ones are the game's alone: not kept, not recorded.
static const LONG MAX_KEPT = 20000, MAX_GROWN = 500;
static LONG s_kept, s_grown;                                 // under s_lock: the ones kept from the game's own calls
static bool s_keepFull = false;
static volatile LONG s_next;                                 // the next s_work index to take
// repairs of rejected collections
static CONDITION_VARIABLE s_jobCv = CONDITION_VARIABLE_INIT;
struct Job { std::string key; UINT64 only; bool build = false; };   // only: try just this global root signature (0 = all); build: a recipe object
static std::deque<Job> s_jobs;                               // rejected keys waiting for a repair
static std::unordered_map<std::string, std::vector<std::string>> s_noFit;   // by global+locals: keys nothing fitted yet
static std::unordered_map<std::string, int> s_fullTries;     // by global+locals: keys tried against every root signature
static std::unordered_set<std::string> s_jobSeen;            // rejected key hashes queued this session
static std::unordered_map<std::string, std::vector<BYTE>> s_ownLib;   // library bytes copied from rejected calls
static std::unordered_map<std::string, UINT64> s_fix;        // rejected global + locals -> the global that fitted
static std::vector<UINT64> s_rtGlobals;                      // global root signatures of objects the game made (tried first)
static std::unordered_set<std::string> s_repairedKh;         // key hashes a repair built
// The recipe ([Shaders] RayTracingRecipe): state objects shipped without their shader code - the code is
// found in the game's own memory (Cronos: every library is there at the menu on a first launch, 2026-12-09)
static const char RECIPE_MAGIC[8] = { 'G', 'P', 'R', 'T', 'R', 'C', '0', '1' };
static char s_recipePath[MAX_PATH];
static std::vector<BYTE> s_recipeBuf;
struct RecipeObj { std::string key, kh; std::vector<std::string> libs, deps; bool queued = false; };
static std::vector<RecipeObj> s_recipe;                       // in recorded order (s_lock)
static std::unordered_set<std::string> s_wantLib;             // library digests still to find (s_lock)
static std::unordered_map<std::string, std::vector<BYTE>> s_memLib;   // library code copied from the game's memory (s_lock)
static volatile LONG s_rcQueued, s_rcBuilt, s_rcFailed, s_rcHad, s_rcPasses, s_rcBadCopies;
static LONG s_rcLibsWanted;
static volatile LONG s_repQueued, s_repBuilt, s_repHad, s_repNoFit, s_repServed, s_repProbes, s_repDescFail, s_repWaiting;

static SRWLOCK s_wlock = SRWLOCK_INIT;
static std::string s_pending;                                // records waiting to be written

static volatile LONG s_asked, s_served, s_waited, s_made, s_recorded, s_notRecordable, s_failed;
static volatile LONG s_preTotal, s_preDone, s_preMade, s_preFailed, s_preRunning, s_preStarted;
static volatile LONGLONG s_preMs100;   // preload build time, in 0.1 ms
static LONGLONG s_preT0;

// ----------------------------------------------------------------------------
// Bytes
// ----------------------------------------------------------------------------
static UINT64 Fnv(const void* p, size_t n, UINT64 h = 1469598103934665603ull)
{
    const BYTE* b = (const BYTE*)p;
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
static std::string Hash16(const void* p, size_t n)
{
    UINT64 a = Fnv(p, n), c = Fnv(p, n, 0x84222325cbf29ce4ull ^ n);
    std::string s((const char*)&a, 8); s.append((const char*)&c, 8); return s;
}
static std::string Digest(const void* code, size_t n)
{
    const BYTE* b = (const BYTE*)code;
    static const BYTE zero[16] = {};
    // a DXIL container carries its own digest (the validator's hash); unsigned ones are hashed here
    if (n >= 20 && memcmp(b, "DXBC", 4) == 0 && memcmp(b + 4, zero, 16) != 0) return std::string((const char*)b + 4, 16);
    return Hash16(code, n);
}
static void Put32(std::string& s, UINT32 v) { s.append((const char*)&v, 4); }
static void Put64(std::string& s, UINT64 v) { s.append((const char*)&v, 8); }
static void PutW(std::string& s, LPCWSTR w)
{
    if (!w) { Put32(s, 0xFFFFFFFFu); return; }
    UINT32 n = (UINT32)wcslen(w);
    Put32(s, n); s.append((const char*)w, n * sizeof(wchar_t));
}
static void Record(char kind, const std::string& payload)
{
    std::string r(1, kind);
    Put32(r, (UINT32)payload.size());
    r += payload;
    AcquireSRWLockExclusive(&s_wlock);
    s_pending += r;
    ReleaseSRWLockExclusive(&s_wlock);
}

// ----------------------------------------------------------------------------
// Keys. A state object's key is its description with every pointer replaced
// by what it points to; two requests with the same key are the same object.
//   u8 'C' (CreateStateObject) or 'A' + 16-byte parent key hash (AddToStateObject)
//   u32 type, u32 subobject count, then each subobject: u32 type + its fields
// ----------------------------------------------------------------------------
struct KeyParts { std::vector<std::pair<std::string, Blob>> libs; std::vector<UINT64> rss; };

static bool ObjKeyHash(IUnknown* o, std::string& kh)
{
    ID3D12Object* obj = NULL;
    if (!o || FAILED(o->QueryInterface(IID_PPV_ARGS(&obj))) || !obj) return false;
    char h[16]; UINT n = sizeof(h);
    bool ok = SUCCEEDED(obj->GetPrivateData(GUID_GpRtKey, &n, h)) && n == 16;
    obj->Release();
    if (ok) kh.assign(h, 16);
    return ok;
}
static bool RootSigHash(ID3D12RootSignature* rs, UINT64& h)
{
    if (!rs) { h = 0; return true; }
    UINT n = sizeof(h);
    return SUCCEEDED(rs->GetPrivateData(GUID_GpRootSigHash, &n, &h)) && n == sizeof(h);
}
static void PutExports(std::string& k, UINT n, const D3D12_EXPORT_DESC* e)
{
    Put32(k, e ? n : 0);
    if (e) for (UINT i = 0; i < n; ++i) { PutW(k, e[i].Name); PutW(k, e[i].ExportToRename); Put32(k, (UINT32)e[i].Flags); }
}
static void PutNames(std::string& k, UINT n, LPCWSTR* names)
{
    Put32(k, names ? n : 0);
    if (names) for (UINT i = 0; i < n; ++i) PutW(k, names[i]);
}

static bool MakeKey(const D3D12_STATE_OBJECT_DESC* d, ID3D12StateObject* parent, std::string& k, KeyParts* parts)
{
    if (!d || (d->NumSubobjects && !d->pSubobjects)) return false;
    if (parent)
    {
        std::string ph;
        if (!ObjKeyHash(parent, ph)) return false;
        k.push_back('A'); k += ph;
    }
    else k.push_back('C');
    Put32(k, (UINT32)d->Type); Put32(k, d->NumSubobjects);
    for (UINT i = 0; i < d->NumSubobjects; ++i)
    {
        const D3D12_STATE_SUBOBJECT& so = d->pSubobjects[i];
        if (!so.pDesc) return false;
        Put32(k, (UINT32)so.Type);
        switch (so.Type)
        {
        case D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG:
            Put32(k, (UINT32)((const D3D12_STATE_OBJECT_CONFIG*)so.pDesc)->Flags); break;
        case D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE:
        case D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE:
        {
            // both are a single ID3D12RootSignature*
            ID3D12RootSignature* rs = *(ID3D12RootSignature* const*)so.pDesc;
            UINT64 h;
            if (!RootSigHash(rs, h)) return false;
            Put64(k, h);
            if (h && parts) parts->rss.push_back(h);
            break;
        }
        case D3D12_STATE_SUBOBJECT_TYPE_NODE_MASK:
            Put32(k, ((const D3D12_NODE_MASK*)so.pDesc)->NodeMask); break;
        case D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY:
        {
            const D3D12_DXIL_LIBRARY_DESC* l = (const D3D12_DXIL_LIBRARY_DESC*)so.pDesc;
            if (!l->DXILLibrary.pShaderBytecode || !l->DXILLibrary.BytecodeLength || l->DXILLibrary.BytecodeLength > 0x7FFFFFFF) return false;
            std::string dg = Digest(l->DXILLibrary.pShaderBytecode, l->DXILLibrary.BytecodeLength);
            k += dg;
            PutExports(k, l->NumExports, l->pExports);
            if (parts) parts->libs.push_back({ dg, { (const BYTE*)l->DXILLibrary.pShaderBytecode, (UINT32)l->DXILLibrary.BytecodeLength } });
            break;
        }
        case D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION:
        {
            const D3D12_EXISTING_COLLECTION_DESC* c = (const D3D12_EXISTING_COLLECTION_DESC*)so.pDesc;
            std::string ch;
            if (!ObjKeyHash(c->pExistingCollection, ch)) return false;
            k += ch;
            PutExports(k, c->NumExports, c->pExports);
            break;
        }
        case D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
        {
            const D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION* a = (const D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION*)so.pDesc;
            UINT idx = 0xFFFFFFFFu;
            for (UINT j = 0; j < d->NumSubobjects; ++j) if (&d->pSubobjects[j] == a->pSubobjectToAssociate) { idx = j; break; }
            if (idx == 0xFFFFFFFFu) return false;   // points outside this description
            Put32(k, idx);
            PutNames(k, a->NumExports, a->pExports);
            break;
        }
        case D3D12_STATE_SUBOBJECT_TYPE_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
        {
            const D3D12_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION* a = (const D3D12_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION*)so.pDesc;
            PutW(k, a->SubobjectToAssociate);
            PutNames(k, a->NumExports, a->pExports);
            break;
        }
        case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG:
        {
            const D3D12_RAYTRACING_SHADER_CONFIG* c = (const D3D12_RAYTRACING_SHADER_CONFIG*)so.pDesc;
            Put32(k, c->MaxPayloadSizeInBytes); Put32(k, c->MaxAttributeSizeInBytes); break;
        }
        case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG:
            Put32(k, ((const D3D12_RAYTRACING_PIPELINE_CONFIG*)so.pDesc)->MaxTraceRecursionDepth); break;
        case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1:
        {
            const D3D12_RAYTRACING_PIPELINE_CONFIG1* c = (const D3D12_RAYTRACING_PIPELINE_CONFIG1*)so.pDesc;
            Put32(k, c->MaxTraceRecursionDepth); Put32(k, (UINT32)c->Flags); break;
        }
        case D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP:
        {
            const D3D12_HIT_GROUP_DESC* h = (const D3D12_HIT_GROUP_DESC*)so.pDesc;
            PutW(k, h->HitGroupExport); Put32(k, (UINT32)h->Type);
            PutW(k, h->AnyHitShaderImport); PutW(k, h->ClosestHitShaderImport); PutW(k, h->IntersectionShaderImport);
            break;
        }
        default:
            return false;   // work graphs, generic programs, newer kinds: made the normal way, not recorded
        }
    }
    return true;
}

// The description back from a key. Everything it points to lives in this object.
struct Built
{
    union Store
    {
        D3D12_STATE_OBJECT_CONFIG soc; ID3D12RootSignature* rs; D3D12_NODE_MASK nm; D3D12_DXIL_LIBRARY_DESC lib;
        D3D12_EXISTING_COLLECTION_DESC col; D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION as; D3D12_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION das;
        D3D12_RAYTRACING_SHADER_CONFIG sc; D3D12_RAYTRACING_PIPELINE_CONFIG pc; D3D12_RAYTRACING_PIPELINE_CONFIG1 pc1; D3D12_HIT_GROUP_DESC hg;
    };
    D3D12_STATE_OBJECT_DESC desc = {};
    std::vector<D3D12_STATE_SUBOBJECT> subs;
    std::deque<Store> store;
    std::deque<std::wstring> strs;
    std::deque<std::vector<D3D12_EXPORT_DESC>> exps;
    std::deque<std::vector<LPCWSTR>> names;
    std::vector<IUnknown*> refs;   // collections, parent: released by the caller's Release()
    std::string parent;            // parent key hash ('A' keys)
    ~Built() { for (IUnknown* u : refs) u->Release(); }
};

struct Reader
{
    const BYTE* p; size_t n, q = 0; bool bad = false;
    bool Need(size_t c) { if (q + c > n) bad = true; return !bad; }
    UINT32 U32() { if (!Need(4)) return 0; UINT32 v; memcpy(&v, p + q, 4); q += 4; return v; }
    UINT64 U64() { if (!Need(8)) return 0; UINT64 v; memcpy(&v, p + q, 8); q += 8; return v; }
    std::string Bytes(size_t c) { if (!Need(c)) return std::string(); std::string s((const char*)p + q, c); q += c; return s; }
    LPCWSTR W(Built& b)
    {
        UINT32 len = U32();
        if (bad || len == 0xFFFFFFFFu) return NULL;
        if (!Need((size_t)len * sizeof(wchar_t))) return NULL;
        b.strs.emplace_back((const wchar_t*)(p + q), len); q += (size_t)len * sizeof(wchar_t);
        return b.strs.back().c_str();
    }
};

// Where a key's global root signature hash sits, and its local root signatures.
static bool WalkKey(const std::string& key, size_t& gOff, std::vector<UINT64>& locals,
                    std::vector<std::string>* libs = NULL, std::vector<std::string>* deps = NULL)
{
    Reader r{ (const BYTE*)key.data(), key.size() };
    gOff = std::string::npos;
    std::string op = r.Bytes(1);
    if (op == "A") { std::string pa = r.Bytes(16); if (deps) deps->push_back(pa); } else if (op != "C") return false;
    r.U32(); UINT n = r.U32();
    if (r.bad || n > 100000) return false;
    auto skipW = [&]() { UINT32 len = r.U32(); if (!r.bad && len != 0xFFFFFFFFu && r.Need((size_t)len * 2)) r.q += (size_t)len * 2; };
    auto skipExports = [&]() { UINT32 c = r.U32(); for (UINT32 e = 0; e < c && !r.bad; ++e) { skipW(); skipW(); r.U32(); } };
    auto skipNames = [&]() { UINT32 c = r.U32(); for (UINT32 e = 0; e < c && !r.bad; ++e) skipW(); };
    for (UINT i = 0; i < n && !r.bad; ++i)
    {
        switch (r.U32())
        {
        case D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG: case D3D12_STATE_SUBOBJECT_TYPE_NODE_MASK:
        case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG: r.U32(); break;
        case D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE: gOff = r.q; r.U64(); break;
        case D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE: locals.push_back(r.U64()); break;
        case D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY: { std::string d = r.Bytes(16); if (libs) libs->push_back(d); skipExports(); break; }
        case D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION: { std::string d = r.Bytes(16); if (deps) deps->push_back(d); skipExports(); break; }
        case D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION: r.U32(); skipNames(); break;
        case D3D12_STATE_SUBOBJECT_TYPE_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION: skipW(); skipNames(); break;
        case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG: case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1: r.U32(); r.U32(); break;
        case D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP: skipW(); r.U32(); skipW(); skipW(); skipW(); break;
        default: return false;
        }
    }
    return !r.bad && r.q == r.n;
}
static UINT64 KeyGlobal(const std::string& key)
{
    size_t off; std::vector<UINT64> l; UINT64 g = 0;
    if (WalkKey(key, off, l) && off != std::string::npos) memcpy(&g, key.data() + off, 8);
    return g;
}
// A global root signature seen in an object that was built. New ones get every rejected collection still
// waiting for a fit queued again, to try just that one. s_lock held.
static void LearnGlobal(UINT64 g)
{
    if (!g || std::find(s_rtGlobals.begin(), s_rtGlobals.end(), g) != s_rtGlobals.end()) return;
    s_rtGlobals.push_back(g);
    size_t n = 0;
    for (auto& kv : s_noFit) { for (auto& k : kv.second) s_jobs.push_back({ std::move(k), g }); n += kv.second.size(); kv.second.clear(); }
    if (n) { InterlockedAdd(&s_repWaiting, -(LONG)n); WakeAllConditionVariable(&s_jobCv); }
}

static ID3D12RootSignature* PreloadRootSig(UINT64 h)
{
    AcquireSRWLockExclusive(&s_lock);
    auto it = s_rsMade.find(h);
    ID3D12RootSignature* rs = it != s_rsMade.end() ? it->second : NULL;
    Blob b = {};
    bool have = false;
    if (!rs) { auto bt = s_rsBytes.find(h); if (bt != s_rsBytes.end()) { b = bt->second; have = true; } }
    ReleaseSRWLockExclusive(&s_lock);
    if (rs) return rs;
    std::vector<BYTE> live;   // one the game made this session (repairs)
    if (!have) { if (!PsoRootSigBytes(h, live) || live.empty()) return NULL; b = { live.data(), (UINT32)live.size() }; }
    // through the device's own call, so pso.cpp tags it with its hash like the game's
    if (FAILED(s_dev->CreateRootSignature(0, b.p, b.n, IID_PPV_ARGS(&rs))) || !rs) return NULL;
    AcquireSRWLockExclusive(&s_lock);
    auto ins = s_rsMade.emplace(h, rs);
    if (!ins.second) { rs->Release(); rs = ins.first->second; }
    ReleaseSRWLockExclusive(&s_lock);
    return rs;
}

// Waits until the state object with this key hash is ready; NULL if it failed or was never asked for.
static ID3D12StateObject* WaitReady(const std::string& kh)
{
    AcquireSRWLockExclusive(&s_lock);
    ID3D12StateObject* o = NULL;
    for (;;)
    {
        auto it = s_held.find(kh);
        if (it == s_held.end() || it->second.state == ST_FAILED) break;
        if (it->second.state == ST_READY) { o = it->second.obj; if (o) o->AddRef(); break; }
        SleepConditionVariableSRW(&s_cv, &s_lock, 2000, 0);
    }
    ReleaseSRWLockExclusive(&s_lock);
    return o;
}

static bool BuildDesc(const std::string& key, Built& b)
{
    Reader r{ (const BYTE*)key.data(), key.size() };
    std::string op = r.Bytes(1);
    if (op == "A") b.parent = r.Bytes(16);
    else if (op != "C") return false;
    b.desc.Type = (D3D12_STATE_OBJECT_TYPE)r.U32();
    UINT n = r.U32();
    if (r.bad || n > 100000) return false;
    b.subs.resize(n);
    std::vector<UINT> assocIdx(n, 0xFFFFFFFFu);
    for (UINT i = 0; i < n && !r.bad; ++i)
    {
        D3D12_STATE_SUBOBJECT& so = b.subs[i];
        so.Type = (D3D12_STATE_SUBOBJECT_TYPE)r.U32();
        b.store.emplace_back(); Built::Store& s = b.store.back(); memset(&s, 0, sizeof(s));
        so.pDesc = &s;
        auto exports = [&](UINT& cnt, const D3D12_EXPORT_DESC*& out) {
            cnt = r.U32(); out = NULL;
            if (r.bad || cnt > 1000000) { r.bad = true; return; }
            if (!cnt) return;
            b.exps.emplace_back(cnt); auto& v = b.exps.back();
            for (UINT e = 0; e < cnt && !r.bad; ++e) { v[e].Name = r.W(b); v[e].ExportToRename = r.W(b); v[e].Flags = (D3D12_EXPORT_FLAGS)r.U32(); }
            out = v.data();
        };
        auto namelist = [&](UINT& cnt, LPCWSTR*& out) {
            cnt = r.U32(); out = NULL;
            if (r.bad || cnt > 1000000) { r.bad = true; return; }
            if (!cnt) return;
            b.names.emplace_back(cnt); auto& v = b.names.back();
            for (UINT e = 0; e < cnt && !r.bad; ++e) v[e] = r.W(b);
            out = v.data();
        };
        switch (so.Type)
        {
        case D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG: s.soc.Flags = (D3D12_STATE_OBJECT_FLAGS)r.U32(); break;
        case D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE:
        case D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE:
        {
            UINT64 h = r.U64();
            if (h && !(s.rs = PreloadRootSig(h))) return false;
            break;
        }
        case D3D12_STATE_SUBOBJECT_TYPE_NODE_MASK: s.nm.NodeMask = r.U32(); break;
        case D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY:
        {
            std::string dg = r.Bytes(16);
            AcquireSRWLockShared(&s_lock);
            auto it = s_libBytes.find(dg);
            Blob bl = it != s_libBytes.end() ? it->second : Blob{};
            if (!bl.p) { auto ot = s_ownLib.find(dg); if (ot != s_ownLib.end()) bl = { ot->second.data(), (UINT32)ot->second.size() }; }
            if (!bl.p) { auto mt = s_memLib.find(dg); if (mt != s_memLib.end()) bl = { mt->second.data(), (UINT32)mt->second.size() }; }
            ReleaseSRWLockShared(&s_lock);
            if (!bl.p) return false;
            s.lib.DXILLibrary.pShaderBytecode = bl.p; s.lib.DXILLibrary.BytecodeLength = bl.n;
            exports(s.lib.NumExports, s.lib.pExports);
            break;
        }
        case D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION:
        {
            std::string ch = r.Bytes(16);
            if (r.bad) return false;
            ID3D12StateObject* c = WaitReady(ch);
            if (!c) return false;
            b.refs.push_back(c);
            s.col.pExistingCollection = c;
            exports(s.col.NumExports, s.col.pExports);
            break;
        }
        case D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
            assocIdx[i] = r.U32();
            namelist(s.as.NumExports, s.as.pExports);
            break;
        case D3D12_STATE_SUBOBJECT_TYPE_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
            s.das.SubobjectToAssociate = r.W(b);
            namelist(s.das.NumExports, s.das.pExports);
            break;
        case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG: s.sc.MaxPayloadSizeInBytes = r.U32(); s.sc.MaxAttributeSizeInBytes = r.U32(); break;
        case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG: s.pc.MaxTraceRecursionDepth = r.U32(); break;
        case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1: s.pc1.MaxTraceRecursionDepth = r.U32(); s.pc1.Flags = (D3D12_RAYTRACING_PIPELINE_FLAGS)r.U32(); break;
        case D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP:
            s.hg.HitGroupExport = r.W(b); s.hg.Type = (D3D12_HIT_GROUP_TYPE)r.U32();
            s.hg.AnyHitShaderImport = r.W(b); s.hg.ClosestHitShaderImport = r.W(b); s.hg.IntersectionShaderImport = r.W(b);
            break;
        default: return false;
        }
    }
    if (r.bad || r.q != r.n) return false;
    for (UINT i = 0; i < n; ++i)
        if (b.subs[i].Type == D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION)
        {
            if (assocIdx[i] >= n) return false;
            ((Built::Store*)b.subs[i].pDesc)->as.pSubobjectToAssociate = &b.subs[assocIdx[i]];
        }
    b.desc.NumSubobjects = n;
    b.desc.pSubobjects = n ? b.subs.data() : NULL;
    return true;
}

static void Tag(ID3D12StateObject* o, const std::string& kh, const NvExt& nv)
{
    if (!o) return;
    o->SetPrivateData(GUID_GpRtKey, 16, kh.data());
    if (nv.state) o->SetPrivateData(GUID_GpNvExt, sizeof(nv), &nv);
}

// 0.8.0: the NVIDIA shader extensions a description needs: its own libraries', and those of the collections and the
// pipeline it builds on (nvext.cpp - without the switch the driver builds such shaders wrong, with no error)
static NvExt NvOf(const D3D12_STATE_OBJECT_DESC* d, ID3D12StateObject* parent)
{
    NvExt e;
    auto from = [&](ID3D12StateObject* o) { NvExt x; UINT n = sizeof(x); if (o && SUCCEEDED(o->GetPrivateData(GUID_GpNvExt, &n, &x)) && n == sizeof(x)) NvExtMerge(e, x); };
    from(parent);
    for (UINT i = 0; d && i < d->NumSubobjects; ++i)
    {
        const D3D12_STATE_SUBOBJECT& so = d->pSubobjects[i];
        if (so.Type == D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY)
        { const D3D12_SHADER_BYTECODE& c = ((const D3D12_DXIL_LIBRARY_DESC*)so.pDesc)->DXILLibrary; NvExtAdd(e, c.pShaderBytecode, c.BytecodeLength); }
        else if (so.Type == D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION) from(((const D3D12_EXISTING_COLLECTION_DESC*)so.pDesc)->pExistingCollection);
    }
    return e;
}

// 0.7.4 diagnostics: a state object's description as one line (what each subobject holds)
static void Describe(const D3D12_STATE_OBJECT_DESC* d, std::string& out)
{
    char t[512];
    auto w = [](LPCWSTR s) { static thread_local char b[4][96]; static thread_local int i; char* o = b[i++ & 3];
                             if (!s) return (const char*)"(null)"; WideCharToMultiByte(CP_UTF8, 0, s, -1, o, 96, NULL, NULL); o[95] = 0; return (const char*)o; };
    for (UINT i = 0; d && i < d->NumSubobjects; ++i)
    {
        const D3D12_STATE_SUBOBJECT& so = d->pSubobjects[i];
        const void* p = so.pDesc; t[0] = 0;
        switch (so.Type)
        {
        case D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG: sprintf_s(t, "config flags 0x%X", (unsigned)((const D3D12_STATE_OBJECT_CONFIG*)p)->Flags); break;
        case D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE: case D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE:
        { UINT64 h = 0; bool ok = RootSigHash(*(ID3D12RootSignature* const*)p, h);
          sprintf_s(t, "%s root sig %p hash %016llX%s", so.Type == D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE ? "global" : "local", *(void* const*)p, h, ok ? "" : " (untagged)"); break; }
        case D3D12_STATE_SUBOBJECT_TYPE_NODE_MASK: sprintf_s(t, "node mask %u", ((const D3D12_NODE_MASK*)p)->NodeMask); break;
        case D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY:
        { const D3D12_DXIL_LIBRARY_DESC* l = (const D3D12_DXIL_LIBRARY_DESC*)p;
          sprintf_s(t, "library %zu bytes, %u exports%s%s%s%s", l->DXILLibrary.BytecodeLength, l->NumExports, l->NumExports ? ": " : "",
                    l->NumExports ? w(l->pExports[0].Name) : "", l->NumExports && l->pExports[0].ExportToRename ? " <- " : "",
                    l->NumExports && l->pExports[0].ExportToRename ? w(l->pExports[0].ExportToRename) : ""); break; }
        case D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION: sprintf_s(t, "collection %p, %u exports", (void*)((const D3D12_EXISTING_COLLECTION_DESC*)p)->pExistingCollection, ((const D3D12_EXISTING_COLLECTION_DESC*)p)->NumExports); break;
        case D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
        { const D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION* a = (const D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION*)p; int idx = -1;
          for (UINT j = 0; j < d->NumSubobjects; ++j) if (&d->pSubobjects[j] == a->pSubobjectToAssociate) idx = (int)j;
          sprintf_s(t, "associate #%d (type %d) with %u exports%s%s", idx, a->pSubobjectToAssociate ? (int)a->pSubobjectToAssociate->Type : -1, a->NumExports, a->NumExports ? ": " : "", a->NumExports ? w(a->pExports[0]) : ""); break; }
        case D3D12_STATE_SUBOBJECT_TYPE_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
        { const D3D12_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION* a = (const D3D12_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION*)p;
          sprintf_s(t, "dxil associate %s with %u exports", w(a->SubobjectToAssociate), a->NumExports); break; }
        case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG: sprintf_s(t, "shader config payload %u attrib %u", ((const D3D12_RAYTRACING_SHADER_CONFIG*)p)->MaxPayloadSizeInBytes, ((const D3D12_RAYTRACING_SHADER_CONFIG*)p)->MaxAttributeSizeInBytes); break;
        case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG: sprintf_s(t, "pipeline config depth %u", ((const D3D12_RAYTRACING_PIPELINE_CONFIG*)p)->MaxTraceRecursionDepth); break;
        case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1: sprintf_s(t, "pipeline config1 depth %u flags 0x%X", ((const D3D12_RAYTRACING_PIPELINE_CONFIG1*)p)->MaxTraceRecursionDepth, (unsigned)((const D3D12_RAYTRACING_PIPELINE_CONFIG1*)p)->Flags); break;
        case D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP:
        { const D3D12_HIT_GROUP_DESC* h = (const D3D12_HIT_GROUP_DESC*)p;
          sprintf_s(t, "hit group %s type %d any %s closest %s isect %s", w(h->HitGroupExport), (int)h->Type, w(h->AnyHitShaderImport), w(h->ClosestHitShaderImport), w(h->IntersectionShaderImport)); break; }
        default: sprintf_s(t, "type %d", (int)so.Type);
        }
        out += "\n    #" + std::to_string(i) + " " + t;
    }
}

// Builds one recorded state object (a preload thread).
static bool PreloadOne(const std::string& key, const std::string& kh)
{
    Built b;
    ID3D12StateObject* o = NULL;
    HRESULT hr = E_FAIL;
    NvExt nv;
    if (BuildDesc(key, b))
    {
        if (b.parent.empty())
        {
            nv = NvOf(&b.desc, NULL);
            NvExtScope ext(s_dev, nv);
            if (ext.ok) { PsoBgBuildBegin(); hr = s_oCSO(s_dev, &b.desc, IID_PPV_ARGS(&o)); PsoBgBuildEnd(); }
        }
        else if (s_oATSO)
        {
            ID3D12StateObject* parent = WaitReady(b.parent);
            if (parent)
            {
                nv = NvOf(&b.desc, parent);
                NvExtScope ext(s_dev, nv);
                if (ext.ok) { PsoBgBuildBegin(); hr = s_oATSO(s_dev, &b.desc, parent, IID_PPV_ARGS(&o)); PsoBgBuildEnd(); }
                parent->Release();
            }
        }
    }
    if (FAILED(hr)) o = NULL;
    Tag(o, kh, nv);
    AcquireSRWLockExclusive(&s_lock);
    Held& h = s_held[kh];
    h.obj = o; h.state = o ? ST_READY : ST_FAILED;
    ReleaseSRWLockExclusive(&s_lock);
    WakeAllConditionVariable(&s_cv);
    return o != NULL;
}

// Builds a rejected collection again with a global root signature that fits (a worker thread).
static void RepairOne(const std::string& key, UINT64 only)
{
    size_t gOff; std::vector<UINT64> locals;
    if (!WalkKey(key, gOff, locals) || gOff == std::string::npos) { InterlockedIncrement(&s_repNoFit); return; }
    UINT64 g; memcpy(&g, key.data() + gOff, 8);
    std::string pair((const char*)&g, 8);
    for (UINT64 l : locals) pair.append((const char*)&l, 8);
    std::vector<UINT64> cand;
    bool full = false;
    AcquireSRWLockExclusive(&s_lock);
    if (only) cand.push_back(only);
    else
    {
        auto ft = s_fix.find(pair);
        if (ft != s_fix.end()) cand.push_back(ft->second);
        cand.insert(cand.end(), s_rtGlobals.begin(), s_rtGlobals.end());
        // every root signature the game has made, for the first two keys of each kind only: the rest wait for a new one
        full = s_fullTries[pair]++ < 2;
    }
    ReleaseSRWLockExclusive(&s_lock);
    if (full) PsoLiveRootSigs(cand);
    std::unordered_set<UINT64> tried(locals.begin(), locals.end());
    tried.insert(g); tried.insert(0);
    for (UINT64 y : cand)
    {
        if (!tried.insert(y).second) continue;
        std::string nk = key;
        memcpy(&nk[gOff], &y, 8);
        std::string kh = Hash16(nk.data(), nk.size());
        AcquireSRWLockExclusive(&s_lock);
        auto it = s_held.find(kh);
        bool fresh = it == s_held.end();
        int st = fresh ? ST_QUEUED : it->second.state;
        if (fresh || st == ST_QUEUED || st == ST_FAILED) { Held& nh = s_held[kh]; nh.state = ST_BUILDING; nh.builder = GetCurrentThreadId(); }
        ReleaseSRWLockExclusive(&s_lock);
        if (st == ST_READY || st == ST_BUILDING)   // already there (preloaded from the file, or the game made it)
        {
            ID3D12StateObject* o = WaitReady(kh);
            if (o) { o->Release(); InterlockedIncrement(&s_repHad); AcquireSRWLockExclusive(&s_lock); s_fix[pair] = y; ReleaseSRWLockExclusive(&s_lock); return; }
            continue;
        }
        InterlockedIncrement(&s_repProbes);
        Built b;
        ID3D12StateObject* o = NULL;
        NvExt nv;
        if (!BuildDesc(nk, b)) { o = NULL; InterlockedIncrement(&s_repDescFail); }
        else
        {
            nv = NvOf(&b.desc, NULL);
            NvExtScope ext(s_dev, nv);
            if (ext.ok)
            {
                PsoBgBuildBegin();
                if (FAILED(s_oCSO(s_dev, &b.desc, IID_PPV_ARGS(&o)))) o = NULL;
                PsoBgBuildEnd();
            }
        }
        Tag(o, kh, nv);
        AcquireSRWLockExclusive(&s_lock);
        if (o) { Held& h = s_held[kh]; h.obj = o; h.state = ST_READY; s_repairedKh.insert(kh); s_fix[pair] = y; LearnGlobal(y); }
        else if (fresh) s_held.erase(kh);   // a root signature that didn't fit: leave no trace
        else s_held[kh].state = st;
        ReleaseSRWLockExclusive(&s_lock);
        WakeAllConditionVariable(&s_cv);
        if (o) { InterlockedIncrement(&s_repBuilt); return; }
    }
    // nothing fits yet: waits for a global root signature the game hasn't made
    AcquireSRWLockExclusive(&s_lock);
    s_noFit[pair].push_back(key);
    ReleaseSRWLockExclusive(&s_lock);
    InterlockedIncrement(&s_repWaiting);
}

static DWORD WINAPI PreloadThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    for (;;)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);   // raised while the game waited on the last one?
        LONG i = InterlockedIncrement(&s_next) - 1;
        if (i >= (LONG)s_work.size()) break;
        const std::string& key = s_work[i];
        std::string kh = Hash16(key.data(), key.size());
        AcquireSRWLockExclusive(&s_lock);
        Held& h = s_held[kh];
        bool mine = h.state == ST_QUEUED;
        if (mine) { h.state = ST_BUILDING; h.builder = GetCurrentThreadId(); }
        ReleaseSRWLockExclusive(&s_lock);
        if (mine)
        {
            LARGE_INTEGER a, z; QueryPerformanceCounter(&a);
            bool ok = PreloadOne(key, kh);
            QueryPerformanceCounter(&z);
            InterlockedAdd64(&s_preMs100, (z.QuadPart - a.QuadPart) * 10000 / s_freq);
            InterlockedIncrement(ok ? &s_preMade : &s_preFailed);
        }
        InterlockedIncrement(&s_preDone);
    }
    if (InterlockedDecrement(&s_preRunning) == 0 && s_preTotal)
    {
        LARGE_INTEGER z; QueryPerformanceCounter(&z);
        RLOG("RT SHADERS: preload done %.1f s after it started - %ld built (%.0f ms of building), %ld failed, %ld the game had already asked for",
             (z.QuadPart - s_preT0) / (double)s_freq, s_preMade, s_preMs100 / 10.0, s_preFailed, s_preDone - s_preMade - s_preFailed);
    }
    // then repairs, for as long as the game runs
    for (;;)
    {
        AcquireSRWLockExclusive(&s_lock);
        while (s_jobs.empty()) SleepConditionVariableSRW(&s_jobCv, &s_lock, INFINITE, 0);
        Job j = std::move(s_jobs.front()); s_jobs.pop_front();
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        if (j.build)
        {
            std::string kh = Hash16(j.key.data(), j.key.size());
            Held& h = s_held[kh];
            bool mine = h.state == ST_QUEUED;
            if (mine) { h.state = ST_BUILDING; h.builder = GetCurrentThreadId(); }
            ReleaseSRWLockExclusive(&s_lock);
            if (!mine) { InterlockedIncrement(&s_rcHad); continue; }
            InterlockedIncrement(PreloadOne(j.key, kh) ? &s_rcBuilt : &s_rcFailed);
            continue;
        }
        ReleaseSRWLockExclusive(&s_lock);
        RepairOne(j.key, j.only);
    }
}

// ----------------------------------------------------------------------------
// The file
// ----------------------------------------------------------------------------
static void LoadFile()
{
    FILE* f = NULL;
    if (fopen_s(&f, s_path, "rb") || !f) { RLOG("RT SHADERS: no %s yet - this session records", strrchr(s_path, '\\') + 1); return; }
    _fseeki64(f, 0, SEEK_END);
    long long size = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    if (size < 16) { fclose(f); RLOG("RT SHADERS: %s is unreadable (%lld bytes) - starting a new one", s_path, size); DeleteFileA(s_path); return; }
    bool room = size <= (4ll << 30);
    if (room) try { s_fileBuf.resize((size_t)size); } catch (const std::exception&) { room = false; }
    if (!room)
    {
        fclose(f); s_fileFull = true;
        RLOG("RT SHADERS: %s (%.0f MB) doesn't fit in memory now - nothing built from it and nothing recorded this session", s_path, size / 1048576.0);
        return;
    }
    size_t got = fread(s_fileBuf.data(), 1, (size_t)size, f);
    fclose(f);
    const BYTE* b = s_fileBuf.data();
    if (got != (size_t)size || memcmp(b, FILE_MAGIC, 8) != 0)
    {
        RLOG("RT SHADERS: %s isn't a Glidepath ray tracing pipeline file - starting a new one", s_path);
        s_fileBuf.clear(); DeleteFileA(s_path); return;
    }
    UINT64 exe = *(const UINT64*)(b + 8);
    if (exe != s_exeSize) { s_otherExe = exe; s_fileBuf.clear(); return; }   // moved aside in RtDeviceReady (see pso.cpp)
    size_t q = 16, good = 16;
    while (q + 5 <= (size_t)size)
    {
        char kind = (char)b[q];
        UINT32 len = *(const UINT32*)(b + q + 1);
        if (q + 5 + len > (size_t)size) break;
        const BYTE* pay = b + q + 5;
        if (kind == 'S' && len >= 16)
        {
            std::string dg((const char*)pay, 16);
            if (s_knownLib.insert(dg).second) s_libBytes[dg] = { pay + 16, len - 16 };
        }
        else if (kind == 'R' && len >= 8)
        {
            UINT64 h = *(const UINT64*)pay;
            if (s_knownRs.insert(h).second) s_rsBytes[h] = { pay + 8, len - 8 };
        }
        else if (kind == 'O' && len >= 4)
        {
            std::string key((const char*)pay + 4, len - 4);
            std::string kh = Hash16(key.data(), key.size());
            if (s_knownObj.insert(kh).second) { s_held[kh]; LearnGlobal(KeyGlobal(key)); s_work.push_back(std::move(key)); }
        }
        else break;
        q += 5 + len;
        good = q;
    }
    if (good < (size_t)size)
    {
        HANDLE h = CreateFileA(s_path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE)
        {
            LARGE_INTEGER li; li.QuadPart = (LONGLONG)good;
            SetFilePointerEx(h, li, NULL, FILE_BEGIN); SetEndOfFile(h); CloseHandle(h);
        }
        RLOG("RT SHADERS: %llu bytes at the end of the file were cut off and dropped", (unsigned long long)(size - good));
    }
    RLOG("RT SHADERS: %s - %zu ray tracing state objects, %zu libraries (%.0f MB), %zu root signatures",
         strrchr(s_path, '\\') + 1, s_work.size(), s_libBytes.size(), size / 1048576.0, s_rsBytes.size());
}

static void Flush(bool exiting)
{
    std::string out;
    if (exiting) { if (!TryAcquireSRWLockExclusive(&s_wlock)) return; }
    else AcquireSRWLockExclusive(&s_wlock);
    out.swap(s_pending);
    ReleaseSRWLockExclusive(&s_wlock);
    if (out.empty() || s_fileFull) return;
    bool fresh = GetFileAttributesA(s_path) == INVALID_FILE_ATTRIBUTES;
    FILE* f = NULL;
    if (fopen_s(&f, s_path, "ab") || !f) { RLOG("RT SHADERS: can't write %s", s_path); return; }
    if (fresh) { fwrite(FILE_MAGIC, 1, 8, f); fwrite(&s_exeSize, 8, 1, f); }
    // a short write (disk full) would leave a part record that the next appends then follow: cut it back off (as in pso.cpp)
    _fseeki64(f, 0, SEEK_END);
    long long before = _ftelli64(f);
    if (before + (long long)out.size() > FILE_MAX)
    {
        fclose(f); s_fileFull = true;
        RLOG("RT SHADERS: %s is full (%.0f MB) - what is in it is still used, new ones aren't added", s_path, before / 1048576.0);
        return;
    }
    size_t wrote = fwrite(out.data(), 1, out.size(), f);
    bool ok = wrote == out.size() && fflush(f) == 0;
    if (!ok && before >= 0) { fflush(f); _chsize_s(_fileno(f), before); RLOG("RT SHADERS: writing %s failed (disk full?) - this part wasn't kept", s_path); }
    fclose(f);
}

static DWORD WINAPI WriterThread(LPVOID)
{
    LONG lastAsked = -1;
    for (int tick = 1;; ++tick)
    {
        Sleep(2000);
        Flush(false);
        if (tick % 15 == 0 && s_dev && s_asked != lastAsked)
        {
            lastAsked = s_asked;
            AcquireSRWLockShared(&s_lock);
            size_t held = 0; for (auto& kv : s_held) if (kv.second.state == ST_READY) ++held;
            ReleaseSRWLockShared(&s_lock);
            char pre[128] = "";
            if (s_preStarted)
                _snprintf_s(pre, sizeof(pre), _TRUNCATE, " | preload %ld of %ld (%ld built, %ld failed)%s",
                            s_preDone, s_preTotal, s_preMade, s_preFailed, s_preRunning ? "" : " done");
            RLOG("RT SHADERS: game asked %ld | served at once %ld (after waiting for the preload %ld) | built by the driver %ld (new to the file %ld, not recordable %ld) | the game's calls D3D12 turned down %ld | held %zu%s",
                 s_asked, s_served, s_waited, s_made, s_recorded, s_notRecordable, s_failed, held, pre);
            if (!s_recipe.empty())
                RLOG("RT SHADERS: recipe - %ld queued to build, %ld built, %ld failed, %ld the game made first | %ld scans, %ld copies that didn't check out",
                     s_rcQueued, s_rcBuilt, s_rcFailed, s_rcHad, s_rcPasses, s_rcBadCopies);
            if (s_repQueued)
                RLOG("RT SHADERS: turned-down collections built with a root signature that fits: %ld of %ld (%ld were there already, %ld waiting for a root signature the game hasn't made yet, %ld unreadable; %ld tries) | given to the game %ld",
                     s_repBuilt, s_repQueued, s_repHad, s_repWaiting, s_repNoFit + s_repDescFail, s_repProbes, s_repServed);
            if (s_repQueued)
            {
                std::string fits; char t[96];
                AcquireSRWLockShared(&s_lock);
                for (auto& kv : s_fix)
                    if (fits.size() < 600 && kv.first.size() >= 16)
                    { sprintf_s(t, " %016llX+%016llX->%016llX", *(const UINT64*)kv.first.data(), *(const UINT64*)(kv.first.data() + 8), kv.second); fits += t; }
                ReleaseSRWLockShared(&s_lock);
                RLOG("RT SHADERS: root signature fits (global+local -> global):%s", fits.c_str());
            }
        }
    }
}



// ----------------------------------------------------------------------------
// The recipe: a shipped list of ray tracing state objects with no shader code
// in it ("GPRTRC01" + exe size, then 'R' root signatures and 'O' keys, as in
// the recorded file). Each library a key names is looked for in the game's own
// memory by its digest (the "DXBC" container's checksum, checked again after
// the copy); a key is built in the background once all its libraries are in.
// ----------------------------------------------------------------------------
static void LoadRecipe()
{
    if (!s_recipePath[0]) return;
    FILE* f = NULL;
    if (fopen_s(&f, s_recipePath, "rb") || !f) return;
    _fseeki64(f, 0, SEEK_END); long long size = _ftelli64(f); _fseeki64(f, 0, SEEK_SET);
    if (size < 16 || size > (256ll << 20)) { fclose(f); RLOG("RT SHADERS: %s is unreadable", strrchr(s_recipePath, '\\') + 1); return; }
    s_recipeBuf.resize((size_t)size);
    size_t got = fread(s_recipeBuf.data(), 1, (size_t)size, f);
    fclose(f);
    const BYTE* b = s_recipeBuf.data();
    if (got != (size_t)size || memcmp(b, RECIPE_MAGIC, 8) != 0) { RLOG("RT SHADERS: %s isn't a ray tracing recipe", strrchr(s_recipePath, '\\') + 1); s_recipeBuf.clear(); return; }
    UINT64 exe = *(const UINT64*)(b + 8);
    if (exe != s_exeSize)
    {
        RLOG("RT SHADERS: %s was made for another version of the game (exe %llu bytes, this one %llu) - not used",
             strrchr(s_recipePath, '\\') + 1, (unsigned long long)exe, (unsigned long long)s_exeSize);
        s_recipeBuf.clear(); return;
    }
    size_t rs = 0, have = 0;
    for (size_t q = 16; q + 5 <= (size_t)size;)
    {
        char kind = (char)b[q]; UINT32 len = *(const UINT32*)(b + q + 1);
        if (q + 5 + len > (size_t)size) break;
        const BYTE* pay = b + q + 5;
        if (kind == 'R' && len >= 8)
        {
            UINT64 h = *(const UINT64*)pay;
            if (!s_rsBytes.count(h)) { s_rsBytes[h] = { pay + 8, len - 8 }; ++rs; }
        }
        else if (kind == 'O' && len >= 4)
        {
            RecipeObj o;
            o.key.assign((const char*)pay + 4, len - 4);
            o.kh = Hash16(o.key.data(), o.key.size());
            size_t g; std::vector<UINT64> l;
            if (s_knownObj.count(o.kh)) ++have;   // recorded on this PC already, with its code
            else if (WalkKey(o.key, g, l, &o.libs, &o.deps))
            {
                LearnGlobal(KeyGlobal(o.key));
                for (auto& d : o.libs) if (!s_libBytes.count(d)) s_wantLib.insert(d);
                s_recipe.push_back(std::move(o));
            }
        }
        q += 5 + len;
    }
    s_rcLibsWanted = (LONG)s_wantLib.size();
    RLOG("RT SHADERS: %s - %zu ray tracing state objects to build from the game's own shader code (%zu recorded on this PC already), %zu libraries to find in memory, %zu root signatures",
         strrchr(s_recipePath, '\\') + 1, s_recipe.size(), have, s_wantLib.size(), rs);
}

// Queues every recipe object whose libraries are all in, and whose collections are made or queued. s_lock held.
static LONG RecipeQueueReady()
{
    LONG n = 0;
    for (auto& o : s_recipe)
    {
        if (o.queued) continue;
        bool ok = true;
        for (auto& d : o.libs) if (!s_libBytes.count(d) && !s_memLib.count(d) && !s_ownLib.count(d)) { ok = false; break; }
        for (size_t i = 0; ok && i < o.deps.size(); ++i) if (!s_held.count(o.deps[i])) ok = false;
        if (!ok) continue;
        o.queued = true;
        auto it = s_held.find(o.kh);
        if (it != s_held.end()) { InterlockedIncrement(&s_rcHad); continue; }   // the game asked first
        s_held[o.kh];                                                            // ST_QUEUED: the game builds it itself if it asks first
        s_jobs.push_back({ o.key, 0, true });
        ++n;
    }
    if (n) { InterlockedAdd(&s_rcQueued, n); WakeAllConditionVariable(&s_jobCv); }
    return n;
}

// "DXBC" positions in one region, 16 bytes at a time; read under SEH (the game may free it mid-scan). POD only.
static SIZE_T ScanDxbc(const BYTE* p, SIZE_T n, SIZE_T from, const BYTE** hits, int maxHits, int* got)
{
    *got = 0;
    SIZE_T i = from;
    __try
    {
        const __m128i D = _mm_set1_epi8('D');
        for (; i + 64 <= n; i += 16)
        {
            int m = _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(p + i)), D));
            while (m)
            {
                unsigned long bit; _BitScanForward(&bit, (unsigned long)m); m &= m - 1;
                const BYTE* q = p + i + bit;
                if (*(const UINT32*)q == 0x43425844u && *(const UINT32*)(q + 20) == 1)   // "DXBC", version 1
                {
                    hits[(*got)++] = q;
                    if (*got >= maxHits) return (SIZE_T)(q - p) + 1;
                }
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return (SIZE_T)-1; }
    return n;
}
static bool SafeCopy(void* dst, const void* src, SIZE_T n)
{
    __try { memcpy(dst, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static DWORD WINAPI RecipeScanThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    AcquireSRWLockExclusive(&s_lock);
    RecipeQueueReady();   // the ones that need nothing from memory
    ReleaseSRWLockExclusive(&s_lock);
    LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
    std::vector<const BYTE*> hits(4096);
    std::vector<BYTE> copy;
    for (int pass = 1;; ++pass)
    {
        Sleep(pass == 1 ? 1000 : pass <= 24 ? 5000 : 30000);
        std::unordered_set<std::string> want;
        AcquireSRWLockShared(&s_lock);
        want = s_wantLib;
        ReleaseSRWLockShared(&s_lock);
        if (want.empty()) break;
        LARGE_INTEGER a; QueryPerformanceCounter(&a);
        size_t found = 0, bytes = 0;
        MEMORY_BASIC_INFORMATION mi; const BYTE* at = NULL;
        while (!want.empty() && VirtualQuery(at, &mi, sizeof(mi)) == sizeof(mi))
        {
            const BYTE* base = (const BYTE*)mi.BaseAddress; at = base + mi.RegionSize;
            if (mi.State != MEM_COMMIT || mi.Type == MEM_IMAGE || (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS | PAGE_NOCACHE | PAGE_WRITECOMBINE)) ||
                !(mi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_WRITECOPY))) continue;
            bytes += mi.RegionSize;
            for (SIZE_T from = 0; from < mi.RegionSize;)
            {
                int got = 0;
                SIZE_T next = ScanDxbc(base, mi.RegionSize, from, hits.data(), (int)hits.size(), &got);
                for (int k = 0; k < got; ++k)
                {
                    const BYTE* q = hits[k];
                    BYTE hd[36];   // the region may be gone by now: every read is a guarded copy
                    if (!SafeCopy(hd, q, sizeof(hd))) continue;
                    UINT32 size = *(const UINT32*)(hd + 24);
                    if (size < 64 || size > (64u << 20) || q + size > base + mi.RegionSize) continue;
                    std::string dg((const char*)hd + 4, 16);
                    if (!want.count(dg)) continue;
                    copy.resize(size);
                    if (!SafeCopy(copy.data(), q, size) || memcmp(copy.data() + 4, dg.data(), 16) != 0 || !PsoDxbcOk(copy.data(), size))
                    { InterlockedIncrement(&s_rcBadCopies); continue; }
                    want.erase(dg); ++found;
                    AcquireSRWLockExclusive(&s_lock);
                    s_wantLib.erase(dg);
                    s_memLib.emplace(dg, copy);
                    ReleaseSRWLockExclusive(&s_lock);
                }
                if (next == (SIZE_T)-1) break;
                from = next;
            }
        }
        LARGE_INTEGER z; QueryPerformanceCounter(&z);
        InterlockedIncrement(&s_rcPasses);
        AcquireSRWLockExclusive(&s_lock);
        LONG q = found ? RecipeQueueReady() : 0;
        size_t left = s_wantLib.size();
        ReleaseSRWLockExclusive(&s_lock);
        if (pass <= 2 || found || left == 0 || pass % 20 == 0)
            RLOG("RT SHADERS: recipe scan %d at %.1f s - %.0f MB read in %.0f ms | libraries found %zu (%zu still missing of %ld) | %ld state objects queued to build",
                 pass, (z.QuadPart - t0.QuadPart) / (double)s_freq, bytes / 1048576.0, (z.QuadPart - a.QuadPart) * 1000.0 / s_freq,
                 found, left, s_rcLibsWanted, q);
        if (pass > 24 + 120) { RLOG("RT SHADERS: recipe scan stopped after an hour - %zu libraries never found", left); break; }
    }
    return 0;
}

static DWORD WINAPI LoadThread(LPVOID) { LoadFile(); LoadRecipe(); SetEvent(s_loaded); return 0; }
static void WaitLoaded() { if (s_loaded) WaitForSingleObject(s_loaded, INFINITE); }

// ----------------------------------------------------------------------------
// Entry points (glidepath.cpp)
// ----------------------------------------------------------------------------
void RtPsoInit(const char* ini, const char* dir, PFN_Log log)
{
    s_log = log;
    NvExtInit(log);
    s_on = GetPrivateProfileIntA("Shaders", "RayTracing", 1, ini) ? 1 : 0;
    s_threads = GetPrivateProfileIntA("Shaders", "RayTracingThreads", 0, ini);
    s_repair = GetPrivateProfileIntA("Shaders", "RayTracingRepair", 1, ini) ? 1 : 0;
    if (!s_on) { RLOG("config: [Shaders] RayTracing = 0 - ray tracing pipelines are not recorded or preloaded"); return; }
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = f.QuadPart;
    _snprintf_s(s_path, sizeof(s_path), _TRUNCATE, "%sglidepath_rtpipelines.bin", dir);
    {
        char rp[MAX_PATH] = "";
        GetPrivateProfileStringA("Shaders", "RayTracingRecipe", "glidepath_rtrecipe.bin", rp, sizeof(rp), ini);
        if (rp[0] && strcmp(rp, "0") != 0)
            _snprintf_s(s_recipePath, sizeof(s_recipePath), _TRUNCATE, "%s%s", (rp[0] == '\\' || rp[0] == '/' || rp[1] == ':') ? "" : dir, rp);
    }
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    GetFileAttributesExA(exe, GetFileExInfoStandard, &fa);
    s_exeSize = ((UINT64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    s_loaded = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, LoadThread, NULL, 0, NULL);
    if (t) CloseHandle(t); else SetEvent(s_loaded);
    if ((t = CreateThread(NULL, 0, WriterThread, NULL, 0, NULL))) CloseHandle(t);
}

static DWORD WINAPI PreloadStart(LPVOID)
{
    WaitLoaded();
    if (s_work.empty() && !s_repair && s_recipe.empty()) return 0;
    // 0.7.7: the same start as the regular preload - building while the game still makes its test devices froze
    // Metal Eden inside the NVIDIA driver's shader cache
    PsoWaitPreloadTime("RT SHADERS: preload");
    int n = s_threads;
    if (n <= 0) { n = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) / 4; n = std::max(2, std::min(n, 8)); }
    s_preTotal = (LONG)s_work.size();
    LARGE_INTEGER a; QueryPerformanceCounter(&a); s_preT0 = a.QuadPart;
    s_preRunning = n; s_preStarted = s_preTotal ? 1 : 0;
    if (s_preTotal) RLOG("RT SHADERS: preloading %ld ray tracing state objects on %d background threads", s_preTotal, n);
    if (!s_recipe.empty()) { HANDLE t = CreateThread(NULL, 0, RecipeScanThread, NULL, 0, NULL); if (t) CloseHandle(t); }
    for (int i = 0; i < n; ++i)
    {
        HANDLE t = CreateThread(NULL, 0, PreloadThread, NULL, 0, NULL);
        if (t) CloseHandle(t); else InterlockedDecrement(&s_preRunning);
    }
    return 0;
}

void RtDeviceReady(ID3D12Device* dev, PFN_CSO oCSO, PFN_ATSO oATSO)
{
    if (!s_on || s_dev || !oCSO) return;
    WaitLoaded();
    if (s_otherExe)
    {
        char old[MAX_PATH];
        _snprintf_s(old, sizeof(old), _TRUNCATE, "%s.old", s_path);
        MoveFileExA(s_path, old, MOVEFILE_REPLACE_EXISTING);
        RLOG("RT SHADERS: the game's exe changed since the ray tracing pipelines were recorded - old file kept as .old, recording anew");
        s_otherExe = 0;
    }
    dev->AddRef();
    s_oCSO = oCSO; s_oATSO = oATSO;
    LARGE_INTEGER now; QueryPerformanceCounter(&now); s_t0 = now.QuadPart;
    s_dev = dev;
    HANDLE t = CreateThread(NULL, 0, PreloadStart, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

// Writes a state object the game asked for (made or served) to the file, with what it needs.
static void RecordNew(const std::string& kh, const std::string& key, const KeyParts& parts)
{
    std::vector<UINT64> wantRs;
    AcquireSRWLockShared(&s_lock);
    for (UINT64 r : parts.rss) if (!s_knownRs.count(r)) wantRs.push_back(r);
    ReleaseSRWLockShared(&s_lock);
    // the root signatures' and libraries' bytes first, so the preload never meets a key without them
    std::vector<std::pair<UINT64, std::vector<BYTE>>> rsBlobs;
    for (UINT64 r : wantRs)
    {
        rsBlobs.emplace_back(r, std::vector<BYTE>());
        if (!PsoRootSigBytes(r, rsBlobs.back().second)) { InterlockedIncrement(&s_notRecordable); return; }
    }
    std::vector<std::pair<std::string, Blob>> newLibs;
    AcquireSRWLockExclusive(&s_lock);
    bool fresh = s_knownObj.insert(kh).second;
    if (fresh)
    {
        for (auto& l : parts.libs) if (s_knownLib.insert(l.first).second) newLibs.push_back(l);
        for (auto it = rsBlobs.begin(); it != rsBlobs.end();) it = s_knownRs.insert(it->first).second ? it + 1 : rsBlobs.erase(it);
    }
    ReleaseSRWLockExclusive(&s_lock);
    if (!fresh) return;
    for (auto& rb : rsBlobs)
    {
        std::string pay; Put64(pay, rb.first); pay.append((const char*)rb.second.data(), rb.second.size());
        Record('R', pay);
    }
    for (auto& l : newLibs) { std::string pay = l.first; pay.append((const char*)l.second.p, l.second.n); Record('S', pay); }
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    std::string pay; Put32(pay, (UINT32)((now.QuadPart - s_t0) / s_freq)); pay += key;
    Record('O', pay);
    InterlockedIncrement(&s_recorded);
}

// The game's CreateStateObject (parent NULL) or AddToStateObject.
HRESULT RtCreate(ID3D12Device* d, const D3D12_STATE_OBJECT_DESC* desc, ID3D12StateObject* parent, REFIID riid, void** pp,
                 PFN_CSO oCSO, PFN_ATSO oATSO)
{
    auto orig = [&]() { return parent ? oATSO(d, desc, parent, riid, pp) : oCSO(d, desc, riid, pp); };
    if (!s_on || !s_dev || d != s_dev || !pp) return orig();
    WaitLoaded();
    InterlockedIncrement(&s_asked);
    std::string key;
    KeyParts parts;
    if (!MakeKey(desc, parent, key, &parts)) { InterlockedIncrement(&s_notRecordable); return orig(); }
    std::string kh = Hash16(key.data(), key.size());

    AcquireSRWLockExclusive(&s_lock);
    bool waited = false;
    for (;;)
    {
        Held& h = s_held[kh];
        if (h.state == ST_READY && h.obj)
        {
            HRESULT hr = h.obj->QueryInterface(riid, pp);
            bool rep = s_repairedKh.count(kh) != 0, fresh = !s_knownObj.count(kh);
            ReleaseSRWLockExclusive(&s_lock);
            if (SUCCEEDED(hr))
            {
                InterlockedIncrement(&s_served); if (waited) InterlockedIncrement(&s_waited);
                if (rep) InterlockedIncrement(&s_repServed);
                if (fresh) RecordNew(kh, key, parts);   // a repair the game used: preloaded from the file next time
                static volatile LONG nServed;
                if (InterlockedIncrement(&nServed) <= 1)
                {
                    std::string what; Describe(desc, what);
                    RLOG("RT SHADERS: the game's own %s (type %u, %u subobjects) - served from the preload%s", parent ? "AddToStateObject" : "CreateStateObject",
                         (unsigned)desc->Type, desc->NumSubobjects, what.c_str());
                }
                return hr;
            }
            return orig();
        }
        if (h.state == ST_BUILDING) { waited = true; PsoRaiseBuilder(h.builder); SleepConditionVariableSRW(&s_cv, &s_lock, INFINITE, 0); continue; }
        h.state = ST_BUILDING;   // queued, failed or new: the game's own call builds it
        h.builder = 0;
        break;
    }
    ReleaseSRWLockExclusive(&s_lock);

    HRESULT hr = orig();
    ID3D12StateObject* o = NULL;
    if (SUCCEEDED(hr) && *pp) ((IUnknown*)*pp)->QueryInterface(IID_PPV_ARGS(&o));
    {
        // Cronos: 1162 collections at startup, rejected with or without Glidepath - the first of each outcome described
        static volatile LONG nBad, nGood;
        if (InterlockedIncrement(o ? &nGood : &nBad) <= 1)
        {
            std::string what; Describe(desc, what);
            RLOG("RT SHADERS: the game's own %s (type %u, %u subobjects) -> 0x%08lX%s%s", parent ? "AddToStateObject" : "CreateStateObject",
                 desc ? (unsigned)desc->Type : 0u, desc ? desc->NumSubobjects : 0u, (unsigned long)hr,
                 o ? " - made" : SUCCEEDED(hr) ? " - succeeded with no state object" : " - failed (passed through unchanged; more are only counted)", what.c_str());
        }
    }
    if (o) Tag(o, kh, NvOf(desc, parent));
    AcquireSRWLockExclusive(&s_lock);
    const bool keep = o && s_kept < MAX_KEPT && (!parent || s_grown < MAX_GROWN);
    if (keep) { ++s_kept; if (parent) ++s_grown; }
    const bool firstFull = o && !keep && !s_keepFull;
    if (firstFull) s_keepFull = true;
    Held& h = s_held[kh];
    h.obj = keep ? o : NULL; h.state = keep ? ST_READY : ST_FAILED;   // failed = not here: the next ask is built by the game's own call
    bool fresh = keep && !s_knownObj.count(kh);
    if (o) LearnGlobal(KeyGlobal(key));
    // a collection D3D12 turned down: built again in the background with a global root signature that fits
    bool queue = !o && s_repair && hr == E_INVALIDARG && !parent && desc->Type == D3D12_STATE_OBJECT_TYPE_COLLECTION && s_jobSeen.insert(kh).second;
    if (queue)
    {
        for (auto& l : parts.libs)
            if (!s_libBytes.count(l.first) && !s_ownLib.count(l.first)) s_ownLib.emplace(l.first, std::vector<BYTE>(l.second.p, l.second.p + l.second.n));
        s_jobs.push_back({ key, 0 });
    }
    ReleaseSRWLockExclusive(&s_lock);
    WakeAllConditionVariable(&s_cv);
    if (queue) { InterlockedIncrement(&s_repQueued); WakeConditionVariable(&s_jobCv); }
    InterlockedIncrement(o ? &s_made : &s_failed);
    if (firstFull) RLOG("RT SHADERS: %ld state objects of the game's kept, %ld of them grown from another - %s", s_kept, s_grown,
                        s_kept < MAX_KEPT ? "more grown ones aren't kept or recorded; collections and first pipelines still are"
                                          : "no more of them are kept or recorded");
    if (o && !keep) o->Release();   // our reference only; the game has its own
    if (fresh) RecordNew(kh, key, parts);
    return hr;
}

void RtExit() { if (s_on && s_dev) Flush(true); }
