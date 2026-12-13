// ============================================================================
//  preload.cpp - GLIDEPATH 0.7.2: [Preload] Unreal packages the game stops for, loaded ahead
//                0.7.3: Unreal Engine 5.0 to 5.5 (three loader layouts), found from the game's own calls
//                0.7.8: Unreal Engine 4.25 to 4.27 (layout U, found from the loader's virtual table)
// ----------------------------------------------------------------------------
//  Unreal games load many assets the first time they are used: a weapon's
//  sounds when it is equipped, its upgrade data, an animation. When the code
//  asks for the asset synchronously (LoadObject, LoadSynchronous), the game
//  thread calls FlushAsyncLoading and waits until the package and everything
//  it imports are loaded - 10 to 50 ms in Metal Eden, a hitch each time. The
//  engine also throws such assets away again at the next garbage collection
//  when nothing holds them, so the same wait comes back later in the session.
//
//  This module watches the engine's async package loader (UE 5.x, the Zen
//  loader behind GAsyncPackageLoader):
//    Learn = 1    a wait of 2 ms or more on the game thread outside loading
//                 screens is noted with the package's name, logged
//                 ("PRELOAD: waited ..") and saved to glidepath_preload.txt
//                 next to the DLL, merged with earlier sessions.
//    Keep = 1     after such a wait, the package's main asset is kept loaded
//                 for the rest of the session (it is added to the garbage
//                 collector's root set), so the same wait never comes back.
//    Preload = 1  at startup, once the game has run 5 s outside a loading
//                 screen, the packages in glidepath_preload.txt are requested
//                 as ordinary background loads (LoadPackageAsync, a few per
//                 frame) and their main assets are kept loaded once done.
//                 When the game later asks for them they are already there.
//
//    [Preload]
//    Learn = 1
//    Keep = 1
//    Preload = 1
//    MinWaitMs = 2        ; waits shorter than this are not noted
//    MaxPackages = 400    ; the list keeps the packages with the most waited time
//
//  Nothing in the exe file changes. Once the game is rendering (200 command
//  lists submitted - never while Unreal probes adapters), the engine's pieces
//  are found in the exe:
//    - the loader object: the LoadPackageAsync functions log "Requesting async
//      load of .. when async loading is not allowed", load the loader global
//      and call its LoadPackage through the vtable;
//    - the loader's layout, from how the game itself calls it (every
//      "mov rcx,[loader]; mov rax,[rcx]; call [rax+slot]" in the exe and how
//      the second argument is set up before it):
//        A  UE 5.0-5.2  LoadPackage 5, ProcessLoading 6, FlushLoading 11 (int32 id)
//        B  UE 5.3      LoadPackage 5, ProcessLoading 6, FlushLoading 11 (array of ids)
//        C  UE 5.4+     LoadPackage 5 and 6 (two overloads), ProcessLoading 7, FlushLoading 12 (array)
//      Only one layout may fit, or the module stays off;
//    - the object table and the name table, from the shape of the code that
//      indexes them, or else by their contents ("None" as name 0, objects
//      0..31 numbered 0..31);
//    - StaticFindObject (UE 5.0-5.3 message, callers pass text literals); where
//      it isn't found the main asset is looked up in the object table instead
//      (a background thread reads the table, the game thread checks each hit).
//  Each piece is checked before use; anything that doesn't fit switches the
//  module (or just Keep and Preload) off with a log line. Hooks are the
//  loader's own virtual functions (LoadPackage, ProcessLoading, FlushLoading),
//  swapped in its vtable. Keep needs the object table's flags where UE 5.0-5.5
//  has them (checked on the engine's own rooted objects); Learn alone only
//  reads.
//
//  Map packages (UWorld, ULevel) are never kept. Only the main asset of a
//  package is rooted ("/Game/A/B.B", or the class "/Game/A/B.B_C" for a
//  Blueprint); the assets it references stay loaded through it.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>

bool DiagnoseOn(const char* ini);   // GLIDEPATH 0.7.7: diagnose.cpp ([Diagnostics] Diagnose turns this on too)
void DiagAssetWait(double t0, double t1, const wchar_t* package, bool loading);

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log = NULL;
LONGLONG GpQpc0();   // glidepath.cpp: the hitch log's clock
static LONGLONG s_qpf = 1;
static double NowMs() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return (q.QuadPart - GpQpc0()) * 1000.0 / s_qpf; }

static int s_learn = 0, s_keep = 0, s_preload = 0, s_maxPackages = 400;
static double s_minWait = 2.0;
static char s_listPath[MAX_PATH] = "";

// ---- the exe's sections ------------------------------------------------------------------------------------------
struct Sec { BYTE* lo; SIZE_T n; bool code; bool writable; };
static BYTE* s_base = NULL;
static std::vector<Sec>& s_secs = *new std::vector<Sec>;
static bool InSec(const void* p, bool code)
{
    for (auto& s : s_secs) if ((BYTE*)p >= s.lo && (BYTE*)p < s.lo + s.n && s.code == code) return true;
    return false;
}
static bool InData(const void* p) { for (auto& s : s_secs) if ((BYTE*)p >= s.lo && (BYTE*)p < s.lo + s.n && !s.code && s.writable) return true; return false; }
static const Sec* SecOf(const void* p) { for (auto& s : s_secs) if ((BYTE*)p >= s.lo && (BYTE*)p < s.lo + s.n) return &s; return NULL; }
// GLIDEPATH 0.7.7: a section goes into the list as its committed, readable runs only - every scan reads them whole,
// and S.T.A.L.K.E.R. 2's exe has pages in its sections that can't be read at startup (2026-12-10, WidgetLog's scan).
static void AddSec(BYTE* lo, SIZE_T n, bool code, bool writable)
{
    BYTE* p = lo; BYTE* end = lo + n;
    while (p < end)
    {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(p, &mbi, sizeof(mbi))) break;
        BYTE* rend = (BYTE*)mbi.BaseAddress + mbi.RegionSize;
        if (rend > end) rend = end;
        DWORD pr = mbi.Protect;
        bool ok = mbi.State == MEM_COMMIT && !(pr & (PAGE_GUARD | PAGE_NOACCESS)) &&
                  (pr & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
        if (ok)
        {
            if (!s_secs.empty() && s_secs.back().lo + s_secs.back().n == p && s_secs.back().code == code && s_secs.back().writable == writable)
                s_secs.back().n += (SIZE_T)(rend - p);   // same section, next run: one entry
            else
                s_secs.push_back({ p, (SIZE_T)(rend - p), code, writable });
        }
        p = rend;
    }
}
static BYTE* Rip(BYTE* ins, int dispAt, int len) { return ins + len + *(INT32*)(ins + dispAt); }

static BYTE* FindBytes(BYTE* lo, SIZE_T n, const void* pat, SIZE_T len)
{
    const BYTE* p = (const BYTE*)pat;
    for (SIZE_T i = 0; i + len <= n; ++i)
        if (lo[i] == p[0] && memcmp(lo + i, p, len) == 0) return lo + i;
    return NULL;
}
// a UTF-16 message in the read-only data
static BYTE* FindText(const wchar_t* s)
{
    SIZE_T len = wcslen(s) * 2;
    for (auto& sec : s_secs) if (!sec.code && !sec.writable) { BYTE* r = FindBytes(sec.lo, sec.n, s, len); if (r) return r; }
    return NULL;
}
// the static log records that point at a message (UE_LOG keeps the format pointer in a record the code lea's)
static void FindRecords(BYTE* str, std::vector<BYTE*>& out)
{
    UINT64 v = (UINT64)str;
    for (auto& sec : s_secs) if (!sec.code)
        for (SIZE_T i = 0; i + 8 <= sec.n; i += 8)
            if (*(UINT64*)(sec.lo + i) == v) out.push_back(sec.lo + i);
}
// every "lea r64, [rip+x]" whose x is the message itself or a record holding it (up to 0x40 bytes in)
static void FindLeas(BYTE* str, const std::vector<BYTE*>& recs, std::vector<BYTE*>& out)
{
    for (auto& sec : s_secs) if (sec.code)
        for (SIZE_T i = 0; i + 7 <= sec.n; ++i)
        {
            BYTE* p = sec.lo + i;
            if ((p[0] != 0x48 && p[0] != 0x4C) || p[1] != 0x8D || (p[2] & 0xC7) != 0x05) continue;
            BYTE* t = Rip(p, 3, 7);
            if (t == str) { out.push_back(p); continue; }
            for (BYTE* r : recs) if (t <= r && t + 0x40 >= r) { out.push_back(p); break; }
        }
}
// the start of the function holding an address, from the exe's own .pdata (no call into ntdll: its
// function-table lookup takes a lock that a thread suspended mid-load can hold); follows chained unwind info
static BYTE* FuncStart(BYTE* pc)
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(s_base + ((IMAGE_DOS_HEADER*)s_base)->e_lfanew);
    IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (!dir.VirtualAddress || !dir.Size) return NULL;
    RUNTIME_FUNCTION* rf = (RUNTIME_FUNCTION*)(s_base + dir.VirtualAddress);
    size_t lo = 0, hi = dir.Size / sizeof(RUNTIME_FUNCTION);
    DWORD rva = (DWORD)(pc - s_base);
    RUNTIME_FUNCTION* hit = NULL;
    while (lo < hi)
    {
        size_t mid = (lo + hi) / 2;
        if (rva < rf[mid].BeginAddress) hi = mid;
        else if (rva >= rf[mid].EndAddress) lo = mid + 1;
        else { hit = &rf[mid]; break; }
    }
    if (!hit) return NULL;
    DWORD begin = hit->BeginAddress, unwind = hit->UnwindData;
    for (int k = 0; k < 8; ++k)
    {
        BYTE* u = s_base + unwind;
        if (!((u[0] >> 3) & 4)) break;   // UNW_FLAG_CHAININFO
        int n = (u[2] + 1) & ~1;
        RUNTIME_FUNCTION* c = (RUNTIME_FUNCTION*)(u + 4 + n * 2);
        begin = c->BeginAddress; unwind = c->UnwindData;
    }
    return s_base + begin;
}

// ---- reading x64 code --------------------------------------------------------------------------------------------
// "mov r64, [rip+disp32]": the address it reads and the register it loads
static bool RipMov(BYTE* p, BYTE** target, int* reg)
{
    if ((p[0] != 0x48 && p[0] != 0x4C) || p[1] != 0x8B || (p[2] & 0xC7) != 0x05) return false;
    *target = Rip(p, 3, 7); *reg = (((p[0] >> 2) & 1) << 3) | ((p[2] >> 3) & 7);
    return true;
}
// the first virtual call through the object in register src within n bytes: "mov rV,[src]" followed by
// "call/jmp [rV+d8]" or "mov rX,[rV+d8]". Returns the vtable offset (slot * 8) or -1; *jumpAt = the call/jmp.
// The caller keeps p + n + 0x40 inside the section.
static int VirtualCall(const BYTE* p, int n, int src, const BYTE** jumpAt)
{
    if (jumpAt) *jumpAt = NULL;
    for (int i = 0; i < n; ++i)
    {
        const BYTE* q = p + i;
        if ((q[0] & 0xF8) != 0x48 || q[1] != 0x8B) continue;
        BYTE m = q[2];
        if ((m & 0xC0) || (m & 7) == 4 || (m & 7) == 5) continue;   // [reg] only: no SIB, no rip
        if ((((q[0] & 1) << 3) | (m & 7)) != src) continue;
        int dst = (((q[0] >> 2) & 1) << 3) | ((m >> 3) & 7);
        for (int j = 3; j < 0x30; ++j)
        {
            const BYTE* r = q + j; int base = -1, disp = -1; bool jump = false;
            if (r[0] == 0xFF && ((r[1] & 0xF8) == 0x50 || (r[1] & 0xF8) == 0x60) && (r[1] & 7) != 4) { base = r[1] & 7; disp = r[2]; jump = true; }
            else if (r[0] == 0x41 && r[1] == 0xFF && ((r[2] & 0xF8) == 0x50 || (r[2] & 0xF8) == 0x60) && (r[2] & 7) != 4) { base = 8 | (r[2] & 7); disp = r[3]; jump = true; }
            else if ((r[0] & 0xF8) == 0x48 && r[1] == 0x8B && (r[2] & 0xC0) == 0x40 && (r[2] & 7) != 4) { base = ((r[0] & 1) << 3) | (r[2] & 7); disp = r[3]; }
            if (base == dst) { if (jumpAt && jump) *jumpAt = r; return disp; }
        }
        return -1;
    }
    return -1;
}
// how the 2nd argument (rdx) was set up before a call: the nearest matching instruction in the 0x30 bytes before
enum { K_NONE, K_ARRAY, K_INT, K_BOOL, K_KINDS };
static int RdxKind(const BYTE* call)
{
    const int W = 0x30; const BYTE* c = call - W;
    for (int s = W - 2; s >= 0; --s)
    {
        const BYTE* x = c + s; int room = W - s;
        if (room >= 5 && x[0] == 0x48 && x[1] == 0x8D && x[2] == 0x54 && x[3] == 0x24) return K_ARRAY;   // lea rdx,[rsp+d8]
        if (room >= 8 && x[0] == 0x48 && x[1] == 0x8D && x[2] == 0x94 && x[3] == 0x24) return K_ARRAY;   // lea rdx,[rsp+d32]
        if (room >= 4 && x[0] == 0x48 && x[1] == 0x8D && x[2] == 0x55) return K_ARRAY;                   // lea rdx,[rbp+d8]
        if (room >= 7 && x[0] == 0x48 && x[1] == 0x8D && x[2] == 0x95) return K_ARRAY;                   // lea rdx,[rbp+d32]
        if (room >= 5 && x[0] == 0xBA) return K_INT;                                                      // mov edx,imm32
        if (room >= 3 && x[0] == 0x83 && x[1] == 0xCA && x[2] == 0xFF) return K_INT;                      // or edx,-1
        if (room >= 4 && x[0] == 0x8B && x[1] == 0x54 && x[2] == 0x24) return K_INT;                      // mov edx,[rsp+d8]
        if (room >= 3 && x[0] == 0x8B && x[1] == 0x55) return K_INT;                                      // mov edx,[rbp+d8]
        if (room >= 7 && x[0] == 0x8B && x[1] == 0x94 && x[2] == 0x24) return K_INT;                      // mov edx,[rsp+d32]
        if (room >= 2 && x[0] == 0x8B && x[1] >= 0xD0 && x[1] <= 0xD7 && !(s > 0 && (x[-1] & 0xF8) == 0x48)) return K_INT;   // mov edx,r32
        if (room >= 3 && x[0] == 0x41 && x[1] == 0x8B && x[2] >= 0xD0 && x[2] <= 0xD7) return K_INT;      // mov edx,r8d..r15d
        if (room >= 3 && x[0] == 0x0F && x[1] == 0xB6 && x[2] >= 0xD0 && x[2] <= 0xD7) return K_BOOL;     // movzx edx,r8
        if (room >= 4 && x[0] == 0x41 && x[1] == 0x0F && x[2] == 0xB6 && x[3] >= 0xD0 && x[3] <= 0xD7) return K_BOOL;
        if (room >= 2 && x[0] == 0xB2 && x[1] <= 1) return K_BOOL;                                        // mov dl,0/1
    }
    return K_NONE;
}

// ---- engine pieces -----------------------------------------------------------------------------------------------
struct FString { const wchar_t* data; INT32 num, max; };
struct IdView { const INT32* ids; INT32 n; };
typedef INT32 (*PFN_LoadPackageAsyncStr)(const FString* name, const void* guid);
typedef void* (*PFN_StaticFindObject)(void* cls, void* outer, const wchar_t* name, bool exact);
// both LoadPackage overloads pass through as nine 64-bit arguments (no floating-point ones)
typedef INT32 (*PFN_LoadPackage)(void* self, const void* path, UINT64, UINT64, UINT64, UINT64, UINT64, UINT64, UINT64);
typedef INT32 (*PFN_ProcessLoading)(void* self, bool useTimeLimit, bool useFullTimeLimit, double timeLimit);
typedef void (*PFN_FlushLoading)(void* self, const IdView* ids);
typedef void (*PFN_FlushLoadingInt)(void* self, INT32 id);

static void** s_loaderGlobal = NULL;          // GAsyncPackageLoader (a pointer to the loader object)
static PFN_LoadPackageAsyncStr s_loadAsync = NULL;
static PFN_StaticFindObject s_find = NULL;
static BYTE* s_objects = NULL;                // GUObjectArray.ObjObjects (Objects chunk table; NumElements at +0x14)
static BYTE* s_namePool = NULL;               // FNamePool (blocks at +0x10)
static PFN_LoadPackage o_LoadPackage[2] = { NULL, NULL };
static PFN_ProcessLoading o_ProcessLoading = NULL;
static PFN_FlushLoading o_FlushLoading = NULL;
static PFN_FlushLoadingInt o_FlushLoadingInt = NULL;
static char s_layout = 0;                     // 'A' 5.0-5.2, 'B' 5.3, 'C' 5.4+, 'U' UE 4.25-4.27
static std::vector<void**>& s_vt4 = *new std::vector<void**>;   // 'U': the loaders' virtual tables found in the exe
static int s_slotLoad[2] = { 5, -1 }, s_slotProcess = 6, s_slotFlush = 11;
static bool s_flushInt = false;
static bool s_canKeep = false;                // the object table's flags are where UE 5.0-5.5 has them

// FName -> text through the name table (5.x: block = index >> 16, entry at block + 2 * (index & 0xFFFF),
// a 2-byte header: bit 0 wide, length = header >> 6)
static bool NameTextRaw(UINT64 name, wchar_t* out, int cap);
// 0.7.7: guarded - names come from objects and request tables the game may be changing (a bad one must not crash it)
static bool NameText(UINT64 name, wchar_t* out, int cap)
{
    __try { return NameTextRaw(name, out, cap); }
    __except (EXCEPTION_EXECUTE_HANDLER) { if (cap > 0) out[0] = 0; return false; }
}
static bool NameTextRaw(UINT64 name, wchar_t* out, int cap)
{
    if (!s_namePool || cap < 8) return false;
    UINT32 idx = (UINT32)name, num = (UINT32)(name >> 32);
    if ((idx >> 16) >= 8192) return false;   // FNameMaxBlocks
    BYTE* block = ((BYTE**)(s_namePool + 0x10))[idx >> 16];
    if (!block) return false;
    BYTE* e = block + 2 * (idx & 0xFFFF);
    UINT16 h = *(UINT16*)e; int len = h >> 6;
    if (len <= 0 || len + 12 > cap) return false;   // room for the text, "_<number>" and the end
    if (h & 1) memcpy(out, e + 2, len * 2);
    else for (int i = 0; i < len; ++i) out[i] = (wchar_t)e[2 + i];
    out[len] = 0;
    if (num) swprintf(out + len, cap - len, L"_%u", num - 1);
    return true;
}
static BYTE* ItemAt(INT32 idx)
{
    if (idx < 0 || idx >= *(volatile INT32*)(s_objects + 0x14)) return NULL;
    BYTE* chunk = ((BYTE**)*(BYTE**)s_objects)[idx >> 16];
    return chunk ? chunk + 24 * (idx & 0xFFFF) : NULL;
}
static BYTE* ObjItem(void* obj)
{
    BYTE* item = ItemAt(*(INT32*)((BYTE*)obj + 0xC));
    return item && *(void**)item == obj ? item : NULL;   // the item points back at the object: layout confirmed
}

// for sweeplog.cpp (0.7.4): a weak object pointer (index, serial) -> the object, and "Class Name in Outer"
void* PreloadWeakObject(UINT64 weak)
{
    if (!s_objects) return NULL;
    __try
    {
        BYTE* item = ItemAt((INT32)(UINT32)weak);
        if (!item || *(INT32*)(item + 0x10) != (INT32)(weak >> 32)) return NULL;
        return *(void**)item;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }
}
bool PreloadDescribeObject(void* obj, char* out, int cap)
{
    if (!obj || !s_namePool || cap < 16) return false;
    __try
    {
        wchar_t cn[128] = L"?", on[160] = L"?", un[160] = L"";
        void* cls = *(void**)((BYTE*)obj + 0x10);
        void* outer = *(void**)((BYTE*)obj + 0x20);
        if (cls) NameText(*(UINT64*)((BYTE*)cls + 0x18), cn, 128);
        NameText(*(UINT64*)((BYTE*)obj + 0x18), on, 160);
        if (outer) NameText(*(UINT64*)((BYTE*)outer + 0x18), un, 160);
        sprintf_s(out, cap, "%ls %ls%s%ls", cn, on, un[0] ? " in " : "", un);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool PoolLooksRight(BYTE* p);
template <class F> static BYTE* ScanData(F looksRight);
// 0.7.5: names only, for the widget and sweep logs in games where [Preload] is off (Unreal Engine 4 too):
// the name table is found by its contents. Call from a background thread once the game renders.
bool PreloadNamesReady()
{
    static volatile LONG once;
    if (s_namePool) return true;
    if (InterlockedExchange(&once, 1)) return s_namePool != NULL;
    if (s_secs.empty())
    {
        s_base = (BYTE*)GetModuleHandleA(NULL);
        IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(s_base + ((IMAGE_DOS_HEADER*)s_base)->e_lfanew);
        IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
            AddSec(s_base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, (sec[i].Characteristics & IMAGE_SCN_CNT_CODE) != 0,
                   (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) != 0);
    }
    BYTE* pool = ScanData(PoolLooksRight);
    if (pool) s_namePool = pool;
    return pool != NULL;
}

// ---- checks by content: these read memory the pattern only guessed at ---------------------------------------------
// 0.7.8: never let a guessed read fault. Some games run their own vectored exception handler, which sees every access
// violation before our __try does and may treat it as a crash (FF7 Rebirth froze ~2 s after a burst of them from the
// name-table scan). So each guessed pointer is checked first; __try stays only as a last guard against a race.
static thread_local UINT64 t_rdLo = 0, t_rdHi = 0;
static thread_local bool t_rdOk = false;
static void CanReadReset() { t_rdLo = t_rdHi = 0; t_rdOk = false; }
static bool CanRead(const void* p, size_t n)
{
    UINT64 a = (UINT64)p, e = a + n;
    if (a < 0x10000 || e < a || e > 0x7FFFFFFF0000ull) return false;
    for (;;)
    {
        if (a >= t_rdLo && a < t_rdHi)
        {
            if (!t_rdOk) return false;
            if (e <= t_rdHi) return true;
            a = t_rdHi;
            continue;
        }
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) return false;
        t_rdLo = (UINT64)mbi.BaseAddress; t_rdHi = t_rdLo + mbi.RegionSize;
        DWORD pr = mbi.Protect & 0xFF;
        t_rdOk = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
                 (pr == PAGE_READONLY || pr == PAGE_READWRITE || pr == PAGE_WRITECOPY || pr == PAGE_EXECUTE_READ ||
                  pr == PAGE_EXECUTE_READWRITE || pr == PAGE_EXECUTE_WRITECOPY);
    }
}
// FUObjectArray::ObjObjects: chunk table, MaxElements, NumElements, MaxChunks, NumChunks; objects 0..31 numbered 0..31
static bool ObjectsLookRight(BYTE* o)
{
    __try
    {
        if (!CanRead(o, 0x20)) return false;
        BYTE** chunks = *(BYTE***)o;
        INT32 maxEl = *(INT32*)(o + 0x10), num = *(INT32*)(o + 0x14), maxCh = *(INT32*)(o + 0x18), numCh = *(INT32*)(o + 0x1C);
        if ((UINT64)chunks < 0x10000 || ((UINT64)chunks & 7) || num < 1000 || num > maxEl || maxEl > (1 << 28)) return false;
        if (numCh < 1 || numCh > maxCh || maxCh < maxEl / 65536 || maxCh > maxEl / 65536 + 1) return false;
        if (!CanRead(chunks, 8)) return false;
        BYTE* c0 = chunks[0];
        if ((UINT64)c0 < 0x10000 || !CanRead(c0, 24 * 32)) return false;
        int ok = 0;
        for (int i = 0; i < 32; ++i)
        {
            BYTE* obj = *(BYTE**)(c0 + 24 * i);
            if (!obj) continue;
            if (!CanRead(obj + 0xC, 4)) return false;
            if (*(INT32*)(obj + 0xC) != i) return false;
            ++ok;
        }
        return ok >= 16;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// ---- 0.7.5: object helpers for widgetlog.cpp ([Fix] KeepWidgets), any Unreal 4 or 5 game -------------------------------
static int RootedAtStart();
// the object table, found by its contents; true once it reads right and the engine's first objects show the
// root-set flag where these helpers set it (bit 30 of the int32 after the object pointer)
bool PreloadObjectsReady()
{
    static volatile LONG once, ok;
    if (InterlockedCompareExchange(&once, 1, 0) == 0)
    {
        PreloadNamesReady();   // sets up s_secs too
        if (s_objects && !ObjectsLookRight(s_objects)) s_objects = NULL;
        if (!s_objects) s_objects = ScanData(ObjectsLookRight);
        InterlockedExchange(&ok, s_objects && RootedAtStart() >= 56 ? 1 : 0);
        InterlockedExchange(&once, 2);
    }
    while (once == 1) Sleep(1);
    return ok != 0;
}
// the object's own name (not its class)
bool PreloadObjectName(void* obj, wchar_t* out, int cap)
{
    if (!obj || !s_namePool) return false;
    __try { return NameText(*(UINT64*)((BYTE*)obj + 0x18), out, cap); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// keep an object from garbage collection (the engine's AddToRoot / RemoveFromRoot); game thread only
bool PreloadSetRoot(void* obj, bool on)
{
    if (!obj || !s_objects) return false;
    __try
    {
        BYTE* item = ObjItem(obj);
        if (!item) return false;
        if (on) _InterlockedOr((volatile long*)(item + 8), 0x40000000);
        else _InterlockedAnd((volatile long*)(item + 8), ~0x40000000);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// true while the object is alive: in the table, not marked for removal (PendingKill, Unreachable) or being destroyed
bool PreloadObjectAlive(void* obj)
{
    if (!obj || !s_objects) return false;
    __try
    {
        BYTE* item = ObjItem(obj);
        if (!item) return false;
        INT32 internal = *(volatile INT32*)(item + 8);
        INT32 flags = *(volatile INT32*)((BYTE*)obj + 0x08);   // EObjectFlags: RF_BeginDestroyed 0x8000, RF_FinishDestroyed 0x10000
        return !(internal & (0x20000000 | 0x10000000)) && !(flags & (0x8000 | 0x10000));
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// 0.7.7 (widgetlog.cpp, [Fix] PrebuildWidgets): the classes with these names - objects so named whose own class's
// name ends in "Class" (a widget Blueprint's WidgetBlueprintGeneratedClass) - in one pass over the object table.
// out[k] stays NULL for a name not found (not loaded yet). Returns how many were found.
static bool ClassNamedAt(INT32 i, const wchar_t* const* names, int n, void** out, int* hit)
{
    __try
    {
        BYTE* item = ItemAt(i);
        BYTE* obj = item ? *(BYTE**)item : NULL;
        if (!obj) return false;
        UINT64 nm = *(UINT64*)(obj + 0x18);
        if (nm >> 32) return false;   // a numbered name: not a class
        wchar_t t[128];
        if (!NameText(nm, t, 128)) return false;
        for (int k = 0; k < n; ++k)
        {
            if (out[k] || _wcsicmp(t, names[k])) continue;
            void* cls = *(void**)(obj + 0x10);
            wchar_t cn[128];
            if (!cls || !NameText(*(UINT64*)((BYTE*)cls + 0x18), cn, 128)) return false;
            size_t L = wcslen(cn);
            if (L < 5 || _wcsicmp(cn + L - 5, L"Class")) return false;
            out[k] = obj; *hit = k;
            return true;
        }
        return false;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
int PreloadFindClasses(const wchar_t* const* names, int n, void** out)
{
    if (!s_objects || !s_namePool || n <= 0) return 0;
    int found = 0;
    INT32 num = *(volatile INT32*)(s_objects + 0x14);
    for (INT32 i = 0; i < num && found < n; ++i) { int k; if (ClassNamedAt(i, names, n, out, &k)) ++found; }
    return found;
}

// FNamePool: block 0 starts with "None" and "ByteProperty" (names 0 and 1)
static bool PoolLooksRight(BYTE* p)
{
    __try
    {
        if (!CanRead(p + 0x10, 8)) return false;
        BYTE* b0 = *(BYTE**)(p + 0x10);
        if ((UINT64)b0 < 0x10000 || (UINT64)b0 > 0x7FFFFFFFFFFFull || !CanRead(b0, 20)) return false;
        UINT16 h = *(UINT16*)b0;
        if ((h & 1) || (h >> 6) != 4 || memcmp(b0 + 2, "None", 4)) return false;
        UINT16 h2 = *(UINT16*)(b0 + 6);
        return !(h2 & 1) && (h2 >> 6) == 12 && !memcmp(b0 + 8, "ByteProperty", 12);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
template <class F> static BYTE* ScanData(F looksRight)
{
    CanReadReset();   // the readable-region cache lives for one scan only
    for (auto& s : s_secs) if (!s.code && s.writable)
        for (SIZE_T i = 0; i + 0x20 <= s.n; i += 8)
            if (looksRight(s.lo + i)) return s.lo + i;
    return NULL;
}
// how many of the first 64 objects (the engine's own classes and packages, all rooted) carry the root-set
// flag where UE 5.0-5.5 keeps it (bit 30 of the int32 after the object pointer)
static int RootedAtStart()
{
    __try
    {
        int n = 0;
        for (int i = 0; i < 64; ++i) { BYTE* item = ItemAt(i); if (item && *(void**)item && (*(INT32*)(item + 8) & 0x40000000)) ++n; }
        return n;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// ---- the list ----------------------------------------------------------------------------------------------------
struct Entry { std::wstring name; int waits = 0; double ms = 0; bool listed = false, kept = false, missing = false; };
static CRITICAL_SECTION s_cs;
static std::unordered_map<std::wstring, Entry>& s_list = *new std::unordered_map<std::wstring, Entry>;
static volatile LONG s_dirty = 0;

static void LoadList()
{
    FILE* f = NULL; if (!s_listPath[0] || fopen_s(&f, s_listPath, "rt, ccs=UTF-8") || !f) return;
    wchar_t line[1024];
    while (fgetws(line, 1024, f))
    {
        if (line[0] == L'#' || line[0] == L'\n') continue;
        int waits = 0; double ms = 0; wchar_t name[900] = L"";
        if (swscanf_s(line, L"%d %lf %899ls", &waits, &ms, name, (unsigned)_countof(name)) == 3 && name[0] == L'/')
        {
            Entry& e = s_list[name]; e.name = name; e.waits = waits; e.ms = ms; e.listed = true;
        }
    }
    fclose(f);
}
static void SaveList()
{
    std::vector<Entry> v;
    EnterCriticalSection(&s_cs);
    for (auto& kv : s_list) if (!kv.second.missing) v.push_back(kv.second);
    LeaveCriticalSection(&s_cs);
    std::sort(v.begin(), v.end(), [](const Entry& a, const Entry& b) { return a.ms > b.ms; });
    if ((int)v.size() > s_maxPackages) v.resize(s_maxPackages);
    char tmp[MAX_PATH]; sprintf_s(tmp, "%s.tmp", s_listPath);
    FILE* f = NULL; if (fopen_s(&f, tmp, "wt, ccs=UTF-8") || !f) return;
    fwprintf(f, L"# Glidepath [Preload]: Unreal packages the game thread stopped to load during play, most waited time first.\n"
                L"# Loaded in the background at the next launch (Preload = 1). Delete this file to start over.\n"
                L"# waits\ttotal ms\tpackage\n");
    for (auto& e : v) fwprintf(f, L"%d\t%.1f\t%ls\n", e.waits, e.ms, e.name.c_str());
    fclose(f);
    MoveFileExA(tmp, s_listPath, MOVEFILE_REPLACE_EXISTING);
}

// ---- keeping an asset loaded -------------------------------------------------------------------------------------
static volatile LONG s_rooted = 0;
static bool IsMapClassRaw(void* obj)
{
    void* cls = *(void**)((BYTE*)obj + 0x10);
    wchar_t cn[128] = L"";
    return cls && NameText(*(UINT64*)((BYTE*)cls + 0x18), cn, 128) && (!wcscmp(cn, L"World") || !wcscmp(cn, L"Level"));
}
static bool IsMapClass(void* obj)   // unreadable: treated as a map (never kept)
{
    __try { return IsMapClassRaw(obj); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return true; }
}
static void Root(BYTE* item)
{
    if (!(*(volatile LONG*)(item + 8) & 0x40000000))
    {
        _InterlockedOr((volatile LONG*)(item + 8), 0x40000000);   // EInternalObjectFlags::RootSet
        InterlockedIncrement(&s_rooted);
    }
}

// Without StaticFindObject the main asset is looked up in the object table: the game thread asks, a background
// thread reads the table (outer-less packages by name, then their objects named like the package), the game
// thread checks each hit against the table again before rooting it.
struct ScanHit { std::wstring pkg; INT32 idx; void* obj; void* outer; UINT64 name; };
static std::unordered_map<std::wstring, int>& s_scanState = *new std::unordered_map<std::wstring, int>;   // 0 asked, 1 kept, -1 nothing to keep, 2 not loaded
static std::unordered_map<std::wstring, int>& s_scanTries = *new std::unordered_map<std::wstring, int>;
static std::vector<std::wstring>& s_scanAsk = *new std::vector<std::wstring>;
static std::vector<ScanHit>& s_scanHits = *new std::vector<ScanHit>;
static HANDLE s_scanEvent = NULL;
static volatile LONG s_keptLogs = 0;

static int ReadObjects(int pass, void* const* pkgs, int npkg, INT32* idx, void** obj, void** outer, UINT64* name, int cap)
{
    int n = 0;
    __try
    {
        INT32 num = *(volatile INT32*)(s_objects + 0x14);
        BYTE** chunks = *(BYTE***)s_objects;
        for (INT32 i = 0; i < num && n < cap; ++i)
        {
            BYTE* chunk = chunks[i >> 16];
            if (!chunk) { i |= 0xFFFF; continue; }
            BYTE* o = *(BYTE**)(chunk + 24 * (i & 0xFFFF));
            if (!o) continue;
            void* ou = *(void**)(o + 0x20);
            if (pass == 0 ? ou != NULL : !std::binary_search(pkgs, pkgs + npkg, ou)) continue;
            idx[n] = i; obj[n] = o; outer[n] = ou; name[n] = *(UINT64*)(o + 0x18); ++n;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return n;
}
static void ScanPass()
{
    std::vector<std::wstring> ask;
    EnterCriticalSection(&s_cs); ask.swap(s_scanAsk); LeaveCriticalSection(&s_cs);
    if (ask.empty()) return;
    std::unordered_set<std::wstring> want(ask.begin(), ask.end());
    int cap = *(volatile INT32*)(s_objects + 0x14) + 4096;
    std::vector<INT32> idx(cap); std::vector<void*> obj(cap), outer(cap); std::vector<UINT64> name(cap);
    int n = ReadObjects(0, NULL, 0, idx.data(), obj.data(), outer.data(), name.data(), cap);
    std::unordered_map<void*, std::wstring> pkgOf;
    wchar_t text[600];
    for (int i = 0; i < n; ++i)
        if (NameText(name[i], text, 600) && want.count(text)) pkgOf[obj[i]] = text;
    std::vector<void*> pkgs; for (auto& kv : pkgOf) pkgs.push_back(kv.first);
    std::sort(pkgs.begin(), pkgs.end());
    int m = pkgs.empty() ? 0 : ReadObjects(1, pkgs.data(), (int)pkgs.size(), idx.data(), obj.data(), outer.data(), name.data(), cap);
    std::unordered_set<std::wstring> found;
    std::vector<ScanHit> hits;
    for (int i = 0; i < m; ++i)
    {
        auto it = pkgOf.find(outer[i]);
        if (it == pkgOf.end() || !NameText(name[i], text, 600)) continue;
        const std::wstring& pkg = it->second;
        std::wstring shortName = pkg.substr(pkg.rfind(L'/') + 1);
        if (text != shortName && text != shortName + L"_C") continue;
        hits.push_back({ pkg, idx[i], obj[i], outer[i], name[i] });
        found.insert(pkg);
    }
    EnterCriticalSection(&s_cs);
    for (auto& h : hits) s_scanHits.push_back(h);
    for (auto& p : ask)
    {
        if (found.count(p)) continue;
        bool loaded = false; for (auto& kv : pkgOf) if (kv.second == p) { loaded = true; break; }
        // a package that is there without its asset may still be loading: three looks before giving up
        if (loaded && ++s_scanTries[p] >= 3) s_scanState[p] = -1; else s_scanState[p] = 2;
    }
    LeaveCriticalSection(&s_cs);
}
// game thread: root the hits the scanner found, after checking them against the table again
static void ApplyScanHits()
{
    std::vector<ScanHit> hits;
    EnterCriticalSection(&s_cs); hits.swap(s_scanHits); LeaveCriticalSection(&s_cs);
    for (auto& h : hits)
    {
        BYTE* item = ItemAt(h.idx);
        int st = 2;
        if (item && *(void**)item == h.obj && *(void**)((BYTE*)h.obj + 0x20) == h.outer && *(UINT64*)((BYTE*)h.obj + 0x18) == h.name)
        {
            if (IsMapClass(h.obj)) st = -1;
            else { Root(item); st = 1; }
        }
        EnterCriticalSection(&s_cs);
        int& cur = s_scanState[h.pkg];
        if (cur != 1) cur = st;
        if (st != 2) { Entry& e = s_list[h.pkg]; if (e.name.empty()) e.name = h.pkg; if (st == 1) e.kept = true; else e.missing = true; }
        LeaveCriticalSection(&s_cs);
        if (st == 1 && InterlockedIncrement(&s_keptLogs) <= 200) s_log("PRELOAD: %ls is kept loaded from now on", h.pkg.c_str());
    }
}

// game thread only: find the package's main asset and add it to the root set. 1 kept, 0 not loaded (yet), -1 never
static int Keep(const std::wstring& pkg)
{
    size_t sl = pkg.rfind(L'/');
    if (sl == std::wstring::npos || sl + 1 >= pkg.size()) return -1;
    if (!s_find)
    {
        EnterCriticalSection(&s_cs);
        auto it = s_scanState.find(pkg);
        int st = it == s_scanState.end() ? 2 : it->second;
        if (st == 2) { s_scanState[pkg] = 0; s_scanAsk.push_back(pkg); }
        LeaveCriticalSection(&s_cs);
        if (st == 2) SetEvent(s_scanEvent);
        return st == 1 || st == -1 ? st : 0;
    }
    std::wstring shortName = pkg.substr(sl + 1);
    void* obj = s_find(NULL, NULL, (pkg + L"." + shortName).c_str(), false);
    if (!obj) obj = s_find(NULL, NULL, (pkg + L"." + shortName + L"_C").c_str(), false);
    if (!obj)
    {
        void* package = s_find(NULL, NULL, pkg.c_str(), false);
        return package ? -1 : 0;   // loaded but without an asset of its own name: nothing to keep
    }
    if (IsMapClass(obj)) return -1;
    BYTE* item = ObjItem(obj);
    if (!item) return -1;
    Root(item);
    return 1;
}

// ---- hooks -------------------------------------------------------------------------------------------------------
static DWORD s_gameTid = 0;
static double s_loadingUntil = 1e30, s_lastFrame = 0;   // "in a loading screen" until this time (ms)
static const int IDS = 8192;
static volatile LONG s_idKey[IDS];
static volatile LONG64 s_idName[IDS];
static volatile LONG s_waitLogs = 0;

// 0.7.7 (widgetlog.cpp [Fix] PrebuildWidgets): requests for these packages are logged (when and on which thread), and
// widgetlog gets a call each game-thread frame
static wchar_t s_watch[16][96];
static int s_watchN;
static volatile LONG s_watchLogs;
void WidgetFrame(double now, bool loading);   // widgetlog.cpp
void UeConGameFrame();                         // uecon.cpp
void PreloadWatchPackages(const wchar_t* const* names, int n)
{
    for (int i = 0; i < n && s_watchN < 16; ++i)
    {
        wcsncpy_s(s_watch[s_watchN], names[i], _TRUNCATE);
        size_t L = wcslen(s_watch[s_watchN]);
        if (L > 2 && !_wcsicmp(s_watch[s_watchN] + L - 2, L"_C")) s_watch[s_watchN][L - 2] = 0;   // the class's package
        _wcslwr_s(s_watch[s_watchN]);
        ++s_watchN;
    }
}
static double NowMs();
// UE 4's loader takes the package's name as text: kept by request id
static std::wstring* const s_idStr = new std::wstring[IDS];
static SRWLOCK s_idStrLock = SRWLOCK_INIT;
static bool TextRaw(const FString* f, wchar_t* out, int cap)
{
    __try
    {
        if (!f || !f->data || f->num < 2 || f->num > cap) return false;
        memcpy(out, f->data, (size_t)f->num * 2); out[f->num - 1] = 0;
        return out[0] == L'/';
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// the package behind a request id, "" when it isn't known
static bool RequestName(INT32 id, wchar_t* out, int cap)
{
    int k = id & (IDS - 1);
    if (s_idKey[k] != id) return false;
    if (s_layout != 'U') return NameText((UINT64)s_idName[k], out, cap);
    AcquireSRWLockShared(&s_idStrLock);
    wcsncpy_s(out, cap, s_idStr[k].c_str(), _TRUNCATE);
    ReleaseSRWLockShared(&s_idStrLock);
    return out[0] != 0;
}
static void NoteLoad4(INT32 id, const wchar_t* name)
{
    if (id <= 0 || !name[0]) return;
    int k = id & (IDS - 1);
    AcquireSRWLockExclusive(&s_idStrLock);
    s_idStr[k] = name;
    ReleaseSRWLockExclusive(&s_idStrLock);
    InterlockedExchange(&s_idKey[k], id);
}
// UE 4: (self, FString const& name, guid*, TCHAR const* file, delegate*, flags, PIE instance, priority, context*)
static INT32 h_LoadPackage4(void* self, const void* path, UINT64 a, UINT64 b, UINT64 c, UINT64 d, UINT64 e, UINT64 f, UINT64 g)
{
    wchar_t name[600]; name[0] = 0;
    if (!TextRaw((const FString*)path, name, 600)) name[0] = 0;
    INT32 id = o_LoadPackage[0](self, path, a, b, c, d, e, f, g);
    NoteLoad4(id, name);
    return id;
}
static bool RequestLoad(const std::wstring& name)   // game thread: an ordinary background load
{
    FString fs = { name.c_str(), (INT32)name.size() + 1, (INT32)name.size() + 1 };
    if (s_layout != 'U') return s_loadAsync(&fs, NULL) > 0;
    UINT64 noDelegate[2] = { 0, 0 };                 // an unbound delegate; the loader destroys its copy, which holds nothing
    return o_LoadPackage[0](*s_loaderGlobal, &fs, 0, 0, (UINT64)noDelegate, 0, (UINT64)(UINT32)-1, 0, 0) > 0;
}
static void NoteLoad(INT32 id, const void* path)
{
    if (s_watchN && path && s_watchLogs < 200)
    {
        wchar_t name[600];
        if (NameText(*(UINT64*)path, name, 600))
        {
            const wchar_t* leaf = wcsrchr(name, L'/'); leaf = leaf ? leaf + 1 : name;
            wchar_t low[128]; wcsncpy_s(low, leaf, _TRUNCATE); _wcslwr_s(low);
            for (int i = 0; i < s_watchN; ++i)
                if (!wcscmp(low, s_watch[i]) && InterlockedIncrement(&s_watchLogs) <= 200)
                    s_log("PRELOAD: at %.1f ms %ls requested (id %d) on %s", NowMs(), name, id,
                          GetCurrentThreadId() == s_gameTid ? "the game thread" : "another thread");
        }
    }
    if (id > 0 && path)
    {
        int k = id & (IDS - 1);
        InterlockedExchange64(&s_idName[k], *(LONG64*)path);   // FPackagePath starts with the package's FName
        InterlockedExchange(&s_idKey[k], id);
    }
}
static INT32 h_LoadPackage0(void* self, const void* path, UINT64 a, UINT64 b, UINT64 c, UINT64 d, UINT64 e, UINT64 f, UINT64 g)
{
    INT32 id = o_LoadPackage[0](self, path, a, b, c, d, e, f, g);
    NoteLoad(id, path);
    return id;
}
static INT32 h_LoadPackage1(void* self, const void* path, UINT64 a, UINT64 b, UINT64 c, UINT64 d, UINT64 e, UINT64 f, UINT64 g)
{
    INT32 id = o_LoadPackage[1](self, path, a, b, c, d, e, f, g);
    NoteLoad(id, path);
    return id;
}

// after the game thread waited for these requests: note, keep and log them
static void Waited(const INT32* ids, int n, double t0, double t1)
{
    double ms = t1 - t0;
    if (ms < s_minWait) return;
    // a loading screen: recently a long frame, or this frame already ran 100 ms before the wait (a level load)
    bool loading = t0 < s_loadingUntil || t0 - s_lastFrame > 100 || ms > 1000;
    bool reported = false;
    for (int i = 0; i < n; ++i)
    {
        INT32 id = ids[i];
        wchar_t name[600] = L"";
        if (!RequestName(id, name, 600) || name[0] != L'/') continue;
        int kept = 0;
        if (!loading)
        {
            EnterCriticalSection(&s_cs);
            Entry& e = s_list[name];
            if (e.name.empty()) e.name = name;
            e.waits++; e.ms += ms / n; e.missing = false;
            bool keepIt = s_keep && s_canKeep && !e.kept;
            LeaveCriticalSection(&s_cs);
            // 0.7.7: kept assets stay in memory for the rest of the session - no more than MaxPackages of them
            if (keepIt && s_rooted >= s_maxPackages)
            {
                keepIt = false;
                static volatile LONG once = 0;
                if (!InterlockedExchange(&once, 1))
                    s_log("PRELOAD: %ld assets kept loaded - the limit ([Preload] MaxPackages = %d); later ones are not kept", (long)s_rooted, s_maxPackages);
            }
            if (s_learn) InterlockedExchange(&s_dirty, 1);
            if (keepIt && (kept = Keep(name)) != 0)
            {
                EnterCriticalSection(&s_cs);
                if (kept > 0) s_list[name].kept = true; else s_list[name].missing = true;   // -1: nothing to keep, not worth preloading
                LeaveCriticalSection(&s_cs);
            }
        }
        if (!reported) { DiagAssetWait(t0, t1, name, loading); reported = true; }   // 0.7.7: diagnose.cpp, once per wait
        if (InterlockedIncrement(&s_waitLogs) <= 3000)
            s_log("PRELOAD: at %.1f ms waited %.1f ms for %ls%s%s", t1, ms, name, loading ? " (loading screen)" : "",
                  kept > 0 ? " - kept loaded from now on" : "");
    }
}
static void h_FlushLoading(void* self, const IdView* ids)   // UE 5.3+: an array of request ids
{
    if (GetCurrentThreadId() != s_gameTid || !ids || ids->n <= 0 || ids->n > 64) { o_FlushLoading(self, ids); return; }
    double t0 = NowMs();
    o_FlushLoading(self, ids);
    Waited(ids->ids, ids->n, t0, NowMs());
}
static void h_FlushLoadingInt(void* self, INT32 id)         // UE 5.0-5.2: one request id, -1 for everything
{
    if (GetCurrentThreadId() != s_gameTid || id <= 0) { o_FlushLoadingInt(self, id); return; }
    double t0 = NowMs();
    o_FlushLoadingInt(self, id);
    Waited(&id, 1, t0, NowMs());
}

// the preload queue, worked on the game thread a few packages per frame
static std::vector<std::wstring>& s_queue = *new std::vector<std::wstring>;
static size_t s_next = 0;
struct Pending { std::wstring name; double since; };
static std::vector<Pending>& s_pending = *new std::vector<Pending>;
static double s_preloadAt = 0, s_lastCheck = 0;
static int s_preloadSent = 0, s_preloadKept = 0, s_preloadLost = 0;
static bool s_preloadDone = false;

static void PreloadTick(double now)
{
    if (s_preloadAt == 0 || now < s_preloadAt || now < s_loadingUntil) return;
    for (int n = 0; n < 4 && s_next < s_queue.size(); ++n, ++s_next)
    {
        const std::wstring& name = s_queue[s_next];
        if (Keep(name) == 1) { ++s_preloadKept; continue; }   // already loaded: just keep it
        if (RequestLoad(name)) { s_pending.push_back({ name, now }); ++s_preloadSent; }
    }
    if (now - s_lastCheck >= 100 && !s_pending.empty())
    {
        s_lastCheck = now;
        for (size_t i = 0; i < s_pending.size() && i < 16;)
        {
            int r = Keep(s_pending[i].name);
            bool timeout = now - s_pending[i].since > 60000;
            if (r != 0 || timeout)
            {
                if (r == 1) ++s_preloadKept; else ++s_preloadLost;
                EnterCriticalSection(&s_cs);
                Entry& e = s_list[s_pending[i].name];
                if (r == 1) e.kept = true; else e.missing = true;   // never arrived, or nothing to keep: dropped from the list
                LeaveCriticalSection(&s_cs);
                s_pending.erase(s_pending.begin() + i);
            }
            else ++i;
        }
    }
    if (!s_preloadDone && s_next >= s_queue.size() && s_pending.empty())
    {
        s_preloadDone = true;
        s_log("PRELOAD: preload done at %.1f ms - %d packages kept loaded (%d were already loaded or loaded now), %d not found",
              now, s_preloadKept, s_preloadKept, s_preloadLost);
    }
}

static INT32 h_ProcessLoading(void* self, bool useTimeLimit, bool useFullTimeLimit, double timeLimit)
{
    static thread_local int depth = 0;
    if (!s_gameTid)   // UE calls ProcessLoading once a frame from the game thread (StaticTick)
    {
        s_gameTid = GetCurrentThreadId();
        s_log("PRELOAD: the loader's per-frame call runs on thread %lu - that is the game thread", s_gameTid);
    }
    if (GetCurrentThreadId() == s_gameTid && depth == 0)
    {
        double now = NowMs();
        if (s_lastFrame > 0 && now - s_lastFrame > 150) s_loadingUntil = now + 2000;   // a long frame: a loading screen
        else if (s_loadingUntil > 1e29) s_loadingUntil = now + 2000;                 // the first frame
        s_lastFrame = now;
        if (s_preload && s_preloadAt == 0 && !s_queue.empty() && now >= s_loadingUntil) s_preloadAt = now + 3000;
        ++depth;
        if (!s_find && s_canKeep) ApplyScanHits();
        PreloadTick(now);
        if (s_layout != 'U')
        {
            WidgetFrame(now, now < s_loadingUntil);   // 0.7.7
            UeConGameFrame();                         // 0.7.7: [UE.Live.Set] made on the game thread
        }
        --depth;
    }
    return o_ProcessLoading(self, useTimeLimit, useFullTimeLimit, timeLimit);
}

// ---- setup -------------------------------------------------------------------------------------------------------
static bool SwapSlot(void** vt, int slot, void* fn, void** orig)
{
    DWORD old;
    if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
    *orig = vt[slot];
    InterlockedExchangePointer(&vt[slot], fn);
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
    return true;
}

// calls to f that pass a UTF-16 text literal as the 3rd argument (lea r8,[rip+text]): a StaticFindObject that
// takes const TCHAR* (UE 5.0-5.3), not a string view
static int TextLiteralCallers(BYTE* f)
{
    int lit = 0;
    for (auto& sec : s_secs) if (sec.code)
        for (SIZE_T i = 0x28; i + 5 <= sec.n; ++i)
        {
            BYTE* p = sec.lo + i;
            if (p[0] != 0xE8 || Rip(p, 1, 5) != f) continue;
            for (int s = 0x28 - 7; s >= 0; --s)
            {
                BYTE* x = p - 0x28 + s;
                if (x[0] == 0x4C && x[1] == 0x8D && x[2] == 0x05)
                {
                    BYTE* t = Rip(x, 3, 7);
                    if (InSec(t, false) && !InData(t) && t[1] == 0 && t[0] >= 32 && t[0] < 127) ++lit;
                    break;
                }
                if ((x[0] == 0x4C && x[1] == 0x8D && (x[2] == 0x44 || x[2] == 0x45 || x[2] == 0x85)) || ((x[0] == 0x4C || x[0] == 0x4D) && x[1] == 0x8B)) break;
            }
        }
    return lit;
}

struct Cand { BYTE* g; int votes; int slots; BYTE* asyncFn; bool asyncAmbiguous; int kinds[16][K_KINDS]; };

// UE 4.25-4.27: the loader object's virtual table (destructor, InitializeLoading, ShutdownLoading, StartThread,
// LoadPackage 4, ProcessLoading 5, ProcessLoadingUntilComplete, Cancel, Suspend, Resume, FlushLoading 10), known by its
// FlushLoading, which carries the message below. Checked in Stellar Blade's LoadPackageAsync (slot 4, nine arguments)
// and LoadPackageInternal (request id, then slot 10). An exe can hold two loaders; the one in use is seen at run time.
static void FindVt4()
{
    std::vector<BYTE*> recs, leas; std::unordered_set<BYTE*> fns;
    const wchar_t* text = L"Cannot Flush Async Loading while async loading is suspended"; SIZE_T len = wcslen(text) * 2;
    for (auto& sec : s_secs) if (!sec.code && !sec.writable)
        for (SIZE_T i = 0; i + len <= sec.n; i += 2)
            if (*(const wchar_t*)(sec.lo + i) == text[0] && memcmp(sec.lo + i, text, len) == 0) { recs.clear(); FindRecords(sec.lo + i, recs); FindLeas(sec.lo + i, recs, leas); i += len; }
    for (BYTE* l : leas) if (BYTE* f = FuncStart(l)) fns.insert(f);
    if (fns.empty()) return;
    for (auto& sec : s_secs) if (!sec.code && !sec.writable)
        for (SIZE_T i = 0x50; i + 8 <= sec.n; i += 8)
        {
            BYTE* v = *(BYTE**)(sec.lo + i);
            if (!InSec(v, true) || !fns.count(v)) continue;
            void** vt = (void**)(sec.lo + i - 0x50);
            bool code = fns.count((BYTE*)vt[6]) != 0;   // ProcessLoadingUntilComplete says it too: tells a real table from a shifted one
            for (int k = 0; k < 10 && code; ++k) code = InSec(vt[k], true);
            if (code) s_vt4.push_back(vt);
        }
}
static bool LooksLikeLoader4(BYTE* g)   // a global holding the loader object
{
    __try
    {
        void** obj = *(void***)g;
        if (!obj || ((UINT64)obj & 7) || !CanRead(obj, 8)) return false;
        for (void** vt : s_vt4) if (*obj == (void*)vt) return true;
        return false;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
int PreloadFindersTest(BYTE* img, char* out, int cap)   // tools/preloadtest: the same search on an exe that isn't running
{
    s_base = img; s_secs.clear(); s_vt4.clear();
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(img + ((IMAGE_DOS_HEADER*)img)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
        AddSec(img + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, (sec[i].Characteristics & IMAGE_SCN_CNT_CODE) != 0, (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) != 0);
    FindVt4();
    int n = sprintf_s(out, cap, "loaders=%zu", s_vt4.size());
    for (void** vt : s_vt4) n += sprintf_s(out + n, cap - n, " vt=0x%llX load=0x%llX process=0x%llX flush=0x%llX", (UINT64)((BYTE*)vt - img), (UINT64)((BYTE*)vt[4] - img), (UINT64)((BYTE*)vt[5] - img), (UINT64)((BYTE*)vt[10] - img));
    return (int)s_vt4.size();
}
static bool Locate4()
{
    FindVt4();
    if (s_vt4.empty()) return false;
    s_layout = 'U'; s_slotLoad[0] = 4; s_slotLoad[1] = -1; s_slotProcess = 5; s_slotFlush = 10; s_flushInt = true;
    for (int i = 0; i < 100 && !s_loaderGlobal; ++i) { s_loaderGlobal = (void**)ScanData(LooksLikeLoader4); if (!s_loaderGlobal) Sleep(200); }
    if (!s_loaderGlobal) { s_log("PRELOAD: UE 4's loader is in the exe (%zu kinds) but no object of it was found - [Preload] off", s_vt4.size()); return false; }
    s_log("PRELOAD: UE 4 loader object exe+0x%llX, its virtual table exe+0x%llX (%zu in the exe)", (unsigned long long)((BYTE*)s_loaderGlobal - s_base),
          (unsigned long long)((BYTE*)**(void***)s_loaderGlobal - s_base), s_vt4.size());
    return true;
}

static bool Locate()
{
    // 1. GAsyncPackageLoader and its LoadPackage slot(s): the LoadPackageAsync overloads log "Requesting async load
    //    of .. when async loading is not allowed", load the global and call LoadPackage through its vtable; the
    //    FString one passes PIE instance -1 as a constant
    BYTE* msg = FindText(L"Requesting async load of \"%s\" when async loading is not allowed");
#ifdef PRELOADTEST_UE4
    msg = NULL;   // the test exe holds this very message
#endif
    if (!msg)
    {
        if (Locate4()) return true;   // 0.7.8
        if (s_vt4.empty()) s_log("PRELOAD: the loader's message isn't in this exe (not a UE 5 Zen-loader game, nor UE 4.25-4.27) - [Preload] off");
        return false;
    }
    std::vector<BYTE*> recs, leas; FindRecords(msg, recs); FindLeas(msg, recs, leas);
    std::vector<Cand> cands;
    static const BYTE pieMinus1[] = { 0xC7, 0x44, 0x24, 0x28, 0xFF, 0xFF, 0xFF, 0xFF }, pieOr1[] = { 0x83, 0x4C, 0x24, 0x28, 0xFF };
    for (BYTE* l : leas)
    {
        BYTE* f = FuncStart(l);
        BYTE* win[2] = { l, f }; int len[2] = { 0xA0, 0x180 };
        for (int w = 0; w < 2; ++w)
        {
            if (!win[w]) continue;
            const Sec* sec = SecOf(win[w]);
            if (!sec || win[w] + len[w] + 0x100 > sec->lo + sec->n) continue;
            for (BYTE* p = win[w]; p < win[w] + len[w]; ++p)
            {
                BYTE* g; int reg;
                if (!RipMov(p, &g, &reg) || !InData(g)) continue;
                int disp = VirtualCall(p + 7, 0x60, reg, NULL);
                if (disp != 0x28 && disp != 0x30) continue;
                Cand* c = NULL;
                for (auto& x : cands) if (x.g == g) c = &x;
                if (!c) { cands.push_back(Cand{}); c = &cands.back(); c->g = g; }
                c->votes++; c->slots |= 1 << (disp / 8);
                if (FindBytes(p, 0xA0, pieMinus1, sizeof(pieMinus1)) || FindBytes(p, 0xA0, pieOr1, sizeof(pieOr1)))
                {
                    BYTE* fs = FuncStart(p);
                    if (fs && c->asyncFn && c->asyncFn != fs) c->asyncAmbiguous = true;
                    else if (fs) c->asyncFn = fs;
                }
            }
        }
    }
    if (cands.empty()) { s_log("PRELOAD: the loader object isn't loaded next to the loader's message - [Preload] off"); return false; }
    // 2. the loader's layout, from every call the game makes through each candidate global
    for (auto& sec : s_secs) if (sec.code && sec.n > 0x100)
        for (SIZE_T i = 0x30; i + 0x100 <= sec.n; ++i)
        {
            BYTE* p = sec.lo + i; BYTE* g; int reg;
            if (!RipMov(p, &g, &reg)) continue;
            for (auto& c : cands) if (c.g == g)
            {
                const BYTE* jump;
                int disp = VirtualCall(p + 7, 0x40, reg, &jump);
                if (disp >= 0 && disp % 8 == 0 && disp / 8 < 16) c.kinds[disp / 8][jump ? RdxKind(jump) : K_NONE]++;
            }
        }
    Cand* pick = NULL; int fitting = 0; char layout = 0;
    for (auto& c : cands)
    {
        bool cOk = c.kinds[7][K_BOOL] >= 1 && c.kinds[12][K_ARRAY] >= 1;
        bool abOk = c.kinds[6][K_BOOL] >= 1 && c.kinds[11][K_ARRAY] != c.kinds[11][K_INT];
        char lay = 0;
        if (c.slots & (1 << 6)) lay = cOk ? 'C' : 0;
        else if (abOk && !cOk) lay = c.kinds[11][K_ARRAY] > c.kinds[11][K_INT] ? 'B' : 'A';
        else if (cOk && !abOk) lay = 'C';
        s_log("PRELOAD: loader candidate exe+0x%llX: %d calls from LoadPackageAsync (slots %s%s), slot 6 %d/%d bool, slot 7 %d bool, slot 11 %d array %d int, slot 12 %d array -> %s",
              (unsigned long long)(c.g - s_base), c.votes, (c.slots & 32) ? "5 " : "", (c.slots & 64) ? "6" : "",
              c.kinds[6][K_BOOL], c.kinds[6][K_NONE] + c.kinds[6][K_ARRAY] + c.kinds[6][K_INT] + c.kinds[6][K_BOOL], c.kinds[7][K_BOOL],
              c.kinds[11][K_ARRAY], c.kinds[11][K_INT], c.kinds[12][K_ARRAY],
              lay == 'A' ? "UE 5.0-5.2 layout" : lay == 'B' ? "UE 5.3 layout" : lay == 'C' ? "UE 5.4+ layout" : "no layout fits");
        if (lay) { ++fitting; pick = &c; layout = lay; }
    }
    if (fitting != 1) { s_log("PRELOAD: %d loader candidates fit a known layout (one must) - [Preload] off", fitting); return false; }
    s_loaderGlobal = (void**)pick->g;
    s_layout = layout;
    if (layout == 'C') { s_slotLoad[0] = 5; s_slotLoad[1] = 6; s_slotProcess = 7; s_slotFlush = 12; s_flushInt = false; }
    else { s_slotLoad[0] = 5; s_slotLoad[1] = -1; s_slotProcess = 6; s_slotFlush = 11; s_flushInt = layout == 'A'; }
    if (!pick->asyncAmbiguous) s_loadAsync = (PFN_LoadPackageAsyncStr)pick->asyncFn;

    // 3. StaticFindObject(Class, Outer, const TCHAR*, bExact) (UE 5.0-5.3): logs the StaticFindObjectFast message,
    //    starts by testing Outer against ANY_PACKAGE (cmp rdx, -1), and callers pass text literals as the name
    msg = FindText(L"Illegal call to StaticFindObjectFast() while serializing object data or garbage collecting!");
    int literals = 0;
    if (msg)
    {
        recs.clear(); leas.clear(); FindRecords(msg, recs); FindLeas(msg, recs, leas);
        static const BYTE cmpRdxM1[] = { 0x48, 0x83, 0xFA, 0xFF };
        for (BYTE* l : leas)
        {
            BYTE* f = FuncStart(l);
            if (f && FindBytes(f, 0x20, cmpRdxM1, sizeof(cmpRdxM1)))
            {
                literals = TextLiteralCallers(f);
                if (literals >= 5) s_find = (PFN_StaticFindObject)f;
                break;
            }
        }
    }
    // 4. the object table: inlined IndexToObject everywhere - mov r64,[rip+Objects] ; mov r64,[r64+r64*8]
    // 5. the name table: inlined FName lookups - cmp byte [rip+init],0 ; je ; lea r64,[rip+FNamePool]
    //    (both checked by their contents once the game runs, and searched by content if these don't fit)
    std::unordered_map<BYTE*, int> objs, pools;
    for (auto& sec : s_secs) if (sec.code)
        for (SIZE_T i = 0; i + 16 <= sec.n; ++i)
        {
            BYTE* p = sec.lo + i;
            if ((p[0] == 0x48 || p[0] == 0x4C) && p[1] == 0x8B && (p[2] & 0xC7) == 0x05 && (p[2] & 0x38) <= 0x18
                && (p[7] & 0xF0) == 0x40 && p[8] == 0x8B && (p[9] & 0xC7) == 0x04 && p[10] >= 0xC0)
                objs[Rip(p, 3, 7)]++;
            else if (p[0] == 0x80 && p[1] == 0x3D && p[6] == 0x00 && p[7] == 0x74
                     && (p[9] == 0x48 || p[9] == 0x4C) && p[10] == 0x8D && (p[11] & 0xC7) == 0x05)
                pools[Rip(p + 9, 3, 7)]++;
        }
    auto top = [](std::unordered_map<BYTE*, int>& m, int* n) { BYTE* b = NULL; *n = 0; for (auto& kv : m) if (kv.second > *n) { *n = kv.second; b = kv.first; } return b; };
    int on = 0, pn = 0;
    BYTE* o = top(objs, &on); BYTE* pl = top(pools, &pn);
    if (o && on >= 100 && InData(o)) s_objects = o;
    if (pl && pn >= 5 && InData(pl)) s_namePool = pl;
    s_log("PRELOAD: loader global exe+0x%llX (%s, LoadPackage slot %d%s, ProcessLoading %d, FlushLoading %d with %s), LoadPackageAsync exe+0x%llX, "
          "StaticFindObject exe+0x%llX (%d text callers), objects exe+0x%llX (%d uses), names exe+0x%llX (%d uses)",
          (unsigned long long)((BYTE*)s_loaderGlobal - s_base), layout == 'A' ? "UE 5.0-5.2" : layout == 'B' ? "UE 5.3" : "UE 5.4+",
          s_slotLoad[0], s_slotLoad[1] >= 0 ? " and 6" : "", s_slotProcess, s_slotFlush, s_flushInt ? "one id" : "an id list",
          s_loadAsync ? (unsigned long long)((BYTE*)s_loadAsync - s_base) : 0ull,
          s_find ? (unsigned long long)((BYTE*)s_find - s_base) : 0ull, literals, s_objects ? (unsigned long long)(s_objects - s_base) : 0ull, on,
          s_namePool ? (unsigned long long)(s_namePool - s_base) : 0ull, pn);
    return true;
}

bool GpUseSpareCores();   // glidepath.cpp: the calling thread off the game's big-cache cores, if it can leave them
LONG GpSubmits();   // glidepath.cpp: command lists the game has submitted
static DWORD WINAPI SetupThread(void*)
{
    // nothing runs while Unreal is still probing adapters and setting its device up: a launch froze in
    // the driver there (2026-12-09) while this thread scanned the exe. Wait until the game renders.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"Glidepath preload");
    GpUseSpareCores();   // 0.7.8: its searches read the whole object table
    int waited = 0;
    while (GpSubmits() < 200 && waited < 300000) { Sleep(100); waited += 100; }
    if (GpSubmits() < 200) { s_log("PRELOAD: the game never started rendering - [Preload] off"); return 0; }
    DWORD t0 = GetTickCount();
    if (!Locate()) return 0;
    s_log("PRELOAD: engine functions found in %lu ms", GetTickCount() - t0);
    // the loader object exists once the engine has started its async loading
    void* loader = NULL;
    for (int i = 0; i < 2400 && !(loader = *s_loaderGlobal); ++i) Sleep(50);
    if (!loader) { s_log("PRELOAD: the engine's loader never started - [Preload] off"); return 0; }
    // the name table must read back name 0 as "None"; else it is searched by its contents
    CanReadReset();
    if (s_namePool && !PoolLooksRight(s_namePool)) s_namePool = NULL;
    if (!s_namePool && (s_namePool = ScanData(PoolLooksRight)) != NULL)
        s_log("PRELOAD: name table found by its contents at exe+0x%llX", (unsigned long long)(s_namePool - s_base));
    wchar_t none[32] = L"";
    if (!NameText(0, none, 32) || wcscmp(none, L"None")) { s_log("PRELOAD: the name table doesn't read back \"None\" - [Preload] off"); return 0; }
    // the object table: checked by its contents, searched by them if the code pattern didn't fit
    if (s_objects && !ObjectsLookRight(s_objects)) s_objects = NULL;
    if (!s_objects && (s_objects = ScanData(ObjectsLookRight)) != NULL)
        s_log("PRELOAD: object table found by its contents at exe+0x%llX", (unsigned long long)(s_objects - s_base));
    int rooted = s_objects ? RootedAtStart() : -1;
    s_canKeep = s_objects && rooted >= 56;
    if (!s_canKeep && (s_keep || s_preload))
        s_log("PRELOAD: %s - Keep and Preload off, Learn stays on", !s_objects ? "the object table wasn't found"
              : "the object table's flags aren't where UE 5.0-5.5 keeps them (the engine's own objects don't show the root-set flag there)");
    if (!s_find && s_canKeep)
    {
        s_scanEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
        s_log("PRELOAD: StaticFindObject not used here - main assets are looked up in the object table instead");
    }
    if (s_preload && !s_loadAsync && s_layout != 'U') s_log("PRELOAD: LoadPackageAsync(name) wasn't found - Preload off, Learn and Keep stay on");
    void** vt = *(void***)loader;
    bool slotsOk = InSec(vt, false) && InSec(vt[s_slotLoad[0]], true) && InSec(vt[s_slotProcess], true) && InSec(vt[s_slotFlush], true)
                   && (s_slotLoad[1] < 0 || InSec(vt[s_slotLoad[1]], true));
    if (!slotsOk) { s_log("PRELOAD: the loader's virtual functions aren't code where this layout has them - [Preload] off"); return 0; }
    LoadList();
    for (auto& kv : s_list) s_queue.push_back(kv.first);
    std::sort(s_queue.begin(), s_queue.end(), [](const std::wstring& a, const std::wstring& b) { return s_list[a].ms > s_list[b].ms; });
    const bool canLoad = s_loadAsync != NULL || s_layout == 'U';
    if (!s_preload || !s_canKeep || !canLoad) s_queue.clear();
    bool ok = SwapSlot(vt, s_slotLoad[0], s_layout == 'U' ? (void*)h_LoadPackage4 : (void*)h_LoadPackage0, (void**)&o_LoadPackage[0])
           && (s_slotLoad[1] < 0 || SwapSlot(vt, s_slotLoad[1], (void*)h_LoadPackage1, (void**)&o_LoadPackage[1]))
           && (s_flushInt ? SwapSlot(vt, s_slotFlush, (void*)h_FlushLoadingInt, (void**)&o_FlushLoadingInt)
                          : SwapSlot(vt, s_slotFlush, (void*)h_FlushLoading, (void**)&o_FlushLoading))
           && SwapSlot(vt, s_slotProcess, (void*)h_ProcessLoading, (void**)&o_ProcessLoading);
    if (!ok) { s_log("PRELOAD: VirtualProtect on the loader's vtable failed - [Preload] off"); return 0; }
    s_log("PRELOAD: on (learn %d, keep %d, preload %d; %d of the first 64 objects rooted) - %zu packages listed in %s; waits of %.1f ms or more on the game thread are noted",
          s_learn, s_keep && s_canKeep, s_preload && s_canKeep && canLoad, rooted, s_queue.size(), s_listPath, s_minWait);
    // saves the list every 10 s while it changes; looks assets up in the object table when asked
    DWORD lastSave = GetTickCount(), lastScan = 0;
    for (;;)
    {
        if (s_scanEvent) WaitForSingleObject(s_scanEvent, 1000); else Sleep(1000);
        if (s_scanEvent && GetTickCount() - lastScan >= 250) { lastScan = GetTickCount(); ScanPass(); }
        if (GetTickCount() - lastSave >= 10000)
        {
            lastSave = GetTickCount();
            if (s_learn && InterlockedExchange(&s_dirty, 0)) SaveList();
        }
    }
}

// 0.7.4: the game is ending - save what was learned since the last 10-second save (Cronos: the in-game menu's
// widget, learned 3 s before the game was closed, never reached the list, so the game stopped for it every launch)
void PreloadExit()
{
    if (!s_learn || !s_listPath[0] || !InterlockedExchange(&s_dirty, 0)) return;
    // a thread killed while holding the lock would hang a plain EnterCriticalSection
    for (int i = 0; i < 50; ++i)
    {
        if (TryEnterCriticalSection(&s_cs)) { LeaveCriticalSection(&s_cs); SaveList(); return; }
        Sleep(1);
    }
}

void PreloadInit(const char* ini, const char* dir, PFN_Log log)
{
    s_log = log;
    s_learn = GetPrivateProfileIntA("Preload", "Learn", 0, ini) || DiagnoseOn(ini) ? 1 : 0;   // 0.7.7: Diagnose reads the waits too
    s_keep = GetPrivateProfileIntA("Preload", "Keep", 0, ini);
    s_preload = GetPrivateProfileIntA("Preload", "Preload", 0, ini);
    if (!s_learn && !s_keep && !s_preload) return;
    s_minWait = GetPrivateProfileIntA("Preload", "MinWaitMs", 2, ini);
    s_maxPackages = std::max(10, (int)GetPrivateProfileIntA("Preload", "MaxPackages", 400, ini));
    sprintf_s(s_listPath, "%s\\glidepath_preload.txt", dir);
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpf = f.QuadPart;
    InitializeCriticalSection(&s_cs);
    s_base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(s_base + ((IMAGE_DOS_HEADER*)s_base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s)
        AddSec(s_base + sec[s].VirtualAddress, sec[s].Misc.VirtualSize, (sec[s].Characteristics & IMAGE_SCN_CNT_CODE) != 0,
               (sec[s].Characteristics & IMAGE_SCN_MEM_WRITE) != 0);
    HANDLE h = CreateThread(NULL, 0, SetupThread, NULL, 0, NULL);
    if (h) CloseHandle(h); else log("PRELOAD: couldn't start its setup thread - [Preload] off");
}
