// ============================================================================
//  driverheap.cpp - GLIDEPATH 0.6.8: [Fix] DriverHeaps
// ----------------------------------------------------------------------------
//  The graphics driver's user-mode parts (NVIDIA: nvwgf2umx.dll, nvgpucomp64.dll,
//  nvrtum64.dll) each carry their own C runtime, and each of those takes its
//  memory from the process heap - the same heap the game's own threads, overlays
//  and Direct3D use, behind one lock.
//
//  Black Myth: Wukong, full ray tracing, first launch (2026-12-06): when a new
//  effect appears the game compiles its ray-tracing shaders on a dozen or more
//  worker threads at once (CreateStateObject), plus the driver's own four
//  background threads. All of them allocate and free in the process heap's slow
//  path. Measured in the frames of a first spell cast: the compiling threads
//  waited for the heap's lock 90% of the time, and the thread that presents
//  frames (its own allocations, the overlay's) 47-85% of each frame - a 150 ms
//  frame, then a second of 30-55 ms frames.
//
//  With DriverHeaps on, memory those driver modules ask for comes from private
//  heaps instead (one per thread, by a hash of the thread id), so:
//    - the driver's compile threads no longer queue behind each other, and
//    - the game's threads no longer queue behind the driver.
//
//  How:
//    - HeapAlloc in the import table of each listed driver module points to
//      DrvAlloc here. Only calls for the process heap are redirected.
//    - A block from a private heap carries a 16-byte header right before the
//      pointer the driver gets: a key xor that pointer, and which heap.
//    - RtlFreeHeap, RtlReAllocateHeap, RtlSizeHeap and RtlValidateHeap (ntdll)
//      are hooked for the whole process: a call on the process heap whose
//      pointer carries the header goes to the block's own heap, whoever makes
//      it; every other call passes through untouched.
//  Blocks the driver took before the redirect stay where they are.
//  The game's executable is not touched.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <intrin.h>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
static PFN_Log s_log = NULL;
#define SLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

typedef PVOID     (NTAPI* PFN_Alloc)(PVOID heap, ULONG flags, SIZE_T size);
typedef ULONG_PTR (NTAPI* PFN_Free)(PVOID heap, ULONG flags, PVOID p);      // the whole of RAX is passed back
typedef PVOID     (NTAPI* PFN_ReAlloc)(PVOID heap, ULONG flags, PVOID p, SIZE_T size);
typedef SIZE_T    (NTAPI* PFN_Size)(PVOID heap, ULONG flags, LPCVOID p);
typedef ULONG_PTR (NTAPI* PFN_Validate)(PVOID heap, ULONG flags, LPCVOID p);

static const int MAXH = 64;
static const SIZE_T EXTRA = 32;          // asked of the private heap on top of the caller's size
struct Hdr { UINT64 magic; UINT16 heap; UINT16 off; UINT32 pad; };   // the 16 bytes before the caller's pointer
struct alignas(64) Count { volatile LONG64 allocs, frees, reallocs, bytes; };

static HANDLE   s_heaps[MAXH];
static Count    s_count[MAXH];
static int      s_n = 0;                 // 0 = off
static PVOID    s_proc = NULL;
static UINT64   s_key = 0;
static PFN_Alloc    s_alloc = NULL;      // ntdll!RtlAllocateHeap itself (not hooked)
static PFN_Free     o_free = NULL;
static PFN_ReAlloc  o_realloc = NULL;
static PFN_Size     o_size = NULL;
static PFN_Validate o_validate = NULL;
static char     s_modules[512] = "nvwgf2umx.dll,nvgpucomp64.dll,nvrtum64.dll";

static inline int Index()
{
    DWORD t = GetCurrentThreadId();
    return (int)((((t >> 2) * 2654435761u) >> 16) % (DWORD)s_n);
}

// The caller's pointer for a block at `raw`: 16 bytes in, or 32 when 16 would be the first byte of a page -
// so a pointer of ours never lies in a page's first 16 bytes, and Ours() can read the header of any pointer
// that doesn't without leaving that pointer's page.
static inline UINT16 OffFor(const BYTE* raw) { return (((UINT_PTR)raw + 16) & 0xFFF) == 0 ? 32 : 16; }

static Hdr* Ours(LPCVOID p)
{
    UINT_PTR a = (UINT_PTR)p;
    if (!a || (a & 15) || (a & 0xFFF) < 16) return NULL;
    __try
    {
        Hdr* h = (Hdr*)a - 1;
        if (h->magic == (s_key ^ (UINT64)a) && h->heap < (UINT16)s_n && (h->off == 16 || h->off == 32)) return h;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return NULL;
}

static inline PVOID Stamp(BYTE* raw, UINT16 off, int heap)
{
    BYTE* user = raw + off;
    Hdr* h = (Hdr*)user - 1;
    h->heap = (UINT16)heap; h->off = off; h->pad = 0;
    h->magic = s_key ^ (UINT64)(UINT_PTR)user;
    return user;
}

// HeapAlloc as the listed driver modules import it
static PVOID NTAPI DrvAlloc(PVOID heap, ULONG flags, SIZE_T size)
{
    if (heap != s_proc || !s_n || size > ((SIZE_T)1 << 40)) return s_alloc(heap, flags, size);
    int i = Index();
    BYTE* raw = (BYTE*)s_alloc(s_heaps[i], flags & ~(ULONG)HEAP_NO_SERIALIZE, size + EXTRA);
    if (!raw) return s_alloc(heap, flags, size);
    _InterlockedIncrement64(&s_count[i].allocs); _InterlockedExchangeAdd64(&s_count[i].bytes, (LONG64)size);
    return Stamp(raw, OffFor(raw), i);
}

static ULONG_PTR NTAPI h_Free(PVOID heap, ULONG flags, PVOID p)
{
    Hdr* h;
    if (heap == s_proc && (h = Ours(p)) != NULL)
    {
        int i = h->heap;
        BYTE* raw = (BYTE*)p - h->off;
        h->magic = 0;
        _InterlockedIncrement64(&s_count[i].frees);
        return o_free(s_heaps[i], flags & ~(ULONG)HEAP_NO_SERIALIZE, raw);
    }
    return o_free(heap, flags, p);
}

static PVOID NTAPI h_ReAlloc(PVOID heap, ULONG flags, PVOID p, SIZE_T size)
{
    Hdr* h;
    if (heap == s_proc && (h = Ours(p)) != NULL)
    {
        if (size > ((SIZE_T)1 << 40)) return NULL;
        int i = h->heap;
        UINT16 off = h->off;
        BYTE* raw = (BYTE*)p - off;
        ULONG f = flags & ~(ULONG)HEAP_NO_SERIALIZE;
        SIZE_T rs = o_size(s_heaps[i], 0, raw);
        SIZE_T oldSize = rs != (SIZE_T)-1 && rs >= EXTRA ? rs - EXTRA : 0;   // what the caller asked for last time
        UINT64 magic = h->magic;
        h->magic = 0;                     // a moved block leaves no valid header behind in freed memory
        BYTE* nraw = (BYTE*)o_realloc(s_heaps[i], f, raw, size + EXTRA);
        if (!nraw) { h->magic = magic; return NULL; }                         // the old block stands, still ours
        UINT16 want = nraw == raw ? off : OffFor(nraw);
        if (want != off) memmove(nraw + want, nraw + off, oldSize < size ? oldSize : size);
        PVOID user = Stamp(nraw, want, i);
        if ((f & HEAP_ZERO_MEMORY) && size > oldSize) memset((BYTE*)user + oldSize, 0, size - oldSize);
        _InterlockedIncrement64(&s_count[i].reallocs);
        return user;
    }
    return o_realloc(heap, flags, p, size);
}

static SIZE_T NTAPI h_Size(PVOID heap, ULONG flags, LPCVOID p)
{
    Hdr* h;
    if (heap == s_proc && (h = Ours(p)) != NULL)
    {
        SIZE_T rs = o_size(s_heaps[h->heap], flags & ~(ULONG)HEAP_NO_SERIALIZE, (const BYTE*)p - h->off);
        return rs == (SIZE_T)-1 || rs < EXTRA ? (SIZE_T)-1 : rs - EXTRA;
    }
    return o_size(heap, flags, p);
}

static ULONG_PTR NTAPI h_Validate(PVOID heap, ULONG flags, LPCVOID p)
{
    Hdr* h;
    if (p && heap == s_proc && (h = Ours(p)) != NULL)
        return o_validate(s_heaps[h->heap], flags & ~(ULONG)HEAP_NO_SERIALIZE, (const BYTE*)p - h->off);
    return o_validate(heap, flags, p);
}

// ----------------------------------------------------------------------------
// The driver modules' import tables
// ----------------------------------------------------------------------------
static int PatchModule(HMODULE m, int* other)
{
    int done = 0;
    __try
    {
        BYTE* base = (BYTE*)m;
        IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
        IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;
        IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress) return 0;
        for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); d->Name; ++d)
        {
            if (!d->OriginalFirstThunk || !d->FirstThunk) continue;
            IMAGE_THUNK_DATA64* names = (IMAGE_THUNK_DATA64*)(base + d->OriginalFirstThunk);
            IMAGE_THUNK_DATA64* slots = (IMAGE_THUNK_DATA64*)(base + d->FirstThunk);
            for (; names->u1.AddressOfData; ++names, ++slots)
            {
                if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
                IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
                if (strcmp((const char*)ibn->Name, "HeapAlloc") != 0 && strcmp((const char*)ibn->Name, "RtlAllocateHeap") != 0) continue;
                void** slot = (void**)&slots->u1.Function;
                if (*slot == (void*)DrvAlloc) { ++done; continue; }
                if (*slot != (void*)s_alloc) { ++*other; continue; }   // someone else's hook: left alone
                DWORD old = 0;
                if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) continue;
                InterlockedExchangePointer(slot, (void*)DrvAlloc);
                VirtualProtect(slot, sizeof(void*), old, &old);
                ++done;
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return done;
}

static DWORD WINAPI Watch(LPVOID)
{
    SetThreadDescription(GetCurrentThread(), L"Glidepath driver heaps");
    char names[16][64]; HMODULE seen[16] = {}; int n = 0;
    {
        char list[512]; strncpy_s(list, sizeof(list), s_modules, _TRUNCATE);
        char* ctx = NULL;
        for (char* w = strtok_s(list, ", ", &ctx); w && n < 16; w = strtok_s(NULL, ", ", &ctx)) strncpy_s(names[n++], 64, w, _TRUNCATE);
    }
    LONG64 lastAllocs = -1; DWORD lastLog = GetTickCount();
    for (;;)
    {
        for (int k = 0; k < n; ++k)
        {
            HMODULE m = NULL;
            if (!GetModuleHandleExA(0, names[k], &m) || !m) { seen[k] = NULL; continue; }   // holds the module while we work
            if (m != seen[k])
            {
                int other = 0, done = PatchModule(m, &other);
                seen[k] = m;
                if (done) SLOG("HEAP: %s now takes its memory from the private heaps", names[k]);
                else SLOG("HEAP: %s left on the process heap (%s)", names[k], other ? "its HeapAlloc import is already hooked by something else" : "no HeapAlloc import found");
            }
            FreeLibrary(m);
        }
        DWORD now = GetTickCount();
        if (now - lastLog >= 30000)
        {
            lastLog = now;
            LONG64 a = 0, f = 0, r = 0, b = 0; int used = 0;
            for (int i = 0; i < s_n; ++i) { a += s_count[i].allocs; f += s_count[i].frees; r += s_count[i].reallocs; b += s_count[i].bytes; if (s_count[i].allocs) ++used; }
            if (a != lastAllocs)
            {
                lastAllocs = a;
                SLOG("HEAP: driver memory on private heaps - %lld blocks asked (%.0f MB in all), %lld freed, %lld resized | %lld live | %d of %d heaps used",
                     a, b / 1048576.0, f, r, a - f, used, s_n);
            }
        }
        Sleep(200);
    }
}

void DriverHeapInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    s_log = log;
    int want = GetPrivateProfileIntA("Fix", "DriverHeaps", 0, ini);
    GetPrivateProfileStringA("Fix", "DriverHeapModules", s_modules, s_modules, sizeof(s_modules), ini);
    if (want <= 0) { SLOG("config: [Fix] DriverHeaps = 0"); return; }
    int n = want == 1 ? 32 : (want > MAXH ? MAXH : want);
    SLOG("config: [Fix] DriverHeaps = %d (%d private heaps) | DriverHeapModules = %s", want, n, s_modules);

    HMODULE nt = GetModuleHandleA("ntdll.dll");
    s_alloc = (PFN_Alloc)GetProcAddress(nt, "RtlAllocateHeap");
    void* tFree = (void*)GetProcAddress(nt, "RtlFreeHeap");
    void* tRe   = (void*)GetProcAddress(nt, "RtlReAllocateHeap");
    void* tSize = (void*)GetProcAddress(nt, "RtlSizeHeap");
    void* tVal  = (void*)GetProcAddress(nt, "RtlValidateHeap");
    if (!s_alloc || !tFree || !tRe || !tSize || !tVal) { SLOG("HEAP: ntdll's heap functions not found - DriverHeaps off"); return; }
    s_proc = GetProcessHeap();
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    s_key = (UINT64)__rdtsc() * 0x9E3779B97F4A7C15ull ^ (UINT64)q.QuadPart << 17 ^ (UINT64)GetCurrentProcessId() << 40 ^ (UINT64)(UINT_PTR)&q;
    s_key |= 0x8000000000000001ull;   // never zero, never a plausible pointer after the xor
    for (int i = 0; i < n; ++i)
    {
        s_heaps[i] = HeapCreate(0, 0, 0);
        if (!s_heaps[i]) { SLOG("HEAP: could not create private heap %d (error %lu) - DriverHeaps off", i, GetLastError()); return; }
    }
    // the four hooks first; blocks of ours exist only once they are all in
    if (!hook(tFree, (void*)h_Free, (void**)&o_free) || !hook(tRe, (void*)h_ReAlloc, (void**)&o_realloc) ||
        !hook(tSize, (void*)h_Size, (void**)&o_size) || !hook(tVal, (void*)h_Validate, (void**)&o_validate))
    { SLOG("HEAP: could not hook ntdll's heap functions - DriverHeaps off (nothing redirected)"); return; }
    s_n = n;
    HANDLE t = CreateThread(NULL, 0, Watch, NULL, 0, NULL);
    if (t) CloseHandle(t);
    SLOG("HEAP: on - %d private heaps for the graphics driver's memory%s", n, t ? "" : " (watch thread FAILED to start: nothing redirected)");
}
