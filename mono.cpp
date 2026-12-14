// ============================================================================
//  mono.cpp - GLIDEPATH 0.6.9: [Mono] GCParams
// ----------------------------------------------------------------------------
//  Games built on USharp (Black Myth: Wukong) run their C# code on Mono, which
//  links into the exe. The game hands Mono its garbage collector settings
//  once, as Mono starts: it reads the console variable USharp.Mono.GCParams
//  (Wukong's device profile sets "nursery-size=16M,major=marksweep-conc,
//  minor=simple-par,no-dynamic-nursery") and calls Mono's own
//  g_setenv("MONO_GC_PARAMS", value, 1). An environment variable set
//  beforehand would not get through: the game overwrites it, and Mono answers
//  "get environment variable" from the game's own table (USharp.Mono.HookEnvVar).
//  A device profile value also outranks Engine.ini [SystemSettings]. So
//  Glidepath changes the value at that one call:
//
//    [Mono]
//    GCParams = nursery-size=64M
//
//  Each NAME=VALUE (or bare NAME) replaces the game's option of that name; one
//  the game doesn't pass is added; -NAME removes the game's option. Empty, or no
//  [Mono] section: nothing is changed, but the value the game passed is logged
//  (MONO GC: line), which is the value Mono actually starts with.
//
//  The call is found by its code: lea rcx,"MONO_GC_PARAMS" right after
//  mov r8d,1 (overwrite = TRUE), then call g_setenv. Mono's own read of the
//  variable (g_getenv) has no third argument, so it never matches. A game
//  without that code is left alone (one log line). Glidepath only reads the
//  exe's code to find the call and hooks it in memory; the file is not changed.
//
//  [Mono] CSharpLoaderGateMs (default 10000; 0 = off) - B1CSharpLoader
//  (version.dll + CSharpLoader\b1cs.ini next to the exe) polls once a second
//  for Mono's root domain and starts its C# manager the moment it is set. Mono
//  sets that pointer before its JIT info for the domain exists; a poll that
//  lands in between crashes the game (mini-runtime.c find_method, write to
//  0x898). Glidepath holds the loader's Sleep(1000) poll until this many ms
//  after the game started Mono (the MONO_GC_PARAMS call above). Only the
//  loader's own import of Sleep is redirected, in memory; its early code
//  patches (Sleep(3000) at start) are left alone.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>
#include <algorithm>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
static PFN_Log s_log = NULL;
#define MLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

typedef int (*PFN_SetEnv)(const char* name, const char* value, int overwrite);   // eglib g_setenv (UTF-8)
static PFN_SetEnv o_setenv = NULL;
static char s_ours[1024] = "";
static volatile LONG s_seen = 0;
static volatile ULONGLONG s_envAt = 0;          // GetTickCount64 when the game called g_setenv(MONO_GC_PARAMS)
static DWORD s_gateMs = 10000;
static volatile LONG s_gatePatched = 0, s_gateOpen = 0;
static void (WINAPI* o_LoaderSleep)(DWORD) = NULL;

static void WINAPI h_LoaderSleep(DWORD ms)
{
    if (ms == 1000 && !s_gateOpen)   // the loader's "wait for Mono's domain" poll
    {
        ULONGLONG start = GetTickCount64();
        for (;;)
        {
            ULONGLONG e = s_envAt, now = GetTickCount64();
            if (e && now - e >= s_gateMs) break;
            if (!e && now - start >= 180000) break;   // Mono never seen: don't hold it forever
            o_LoaderSleep(100);
        }
        if (InterlockedExchange(&s_gateOpen, 1) == 0)
            MLOG("CSHARP LOADER: let through %llu ms after Mono started (gate %lu ms)%s",
                 s_envAt ? GetTickCount64() - s_envAt : 0ULL, s_gateMs, s_envAt ? "" : " - Mono start not seen, opened on timeout");
    }
    o_LoaderSleep(ms);
}

// B1CSharpLoader's version.dll next to the exe: point its import of Sleep at the gate
static void GateCSharpLoader()
{
    if (!s_gateMs || s_gatePatched) return;
    HMODULE m = GetModuleHandleW(L"version.dll");
    if (!m) return;
    wchar_t mp[MAX_PATH], ep[MAX_PATH];
    if (!GetModuleFileNameW(m, mp, MAX_PATH) || !GetModuleFileNameW(NULL, ep, MAX_PATH)) return;
    wchar_t* a = wcsrchr(mp, L'\\'); wchar_t* b = wcsrchr(ep, L'\\');
    if (!a || !b) return;
    *a = 0; *b = 0;
    if (_wcsicmp(mp, ep) != 0) return;   // the system's version.dll: not the loader
    wcscat_s(ep, L"\\CSharpLoader\\b1cs.ini");
    if (GetFileAttributesW(ep) == INVALID_FILE_ATTRIBUTES) return;
    if (InterlockedExchange(&s_gatePatched, 1)) return;

    BYTE* base = (BYTE*)m;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    void* real = (void*)GetProcAddress(GetModuleHandleA("kernel32.dll"), "Sleep");
    int done = 0;
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); dir.VirtualAddress && d->Name; ++d)
    {
        if (_stricmp((char*)(base + d->Name), "kernel32.dll") != 0) continue;
        IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        IMAGE_THUNK_DATA* iat = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++iat)
        {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME* n = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (strcmp((char*)n->Name, "Sleep") != 0) continue;
            DWORD old;
            if (!VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) continue;
            o_LoaderSleep = (void (WINAPI*)(DWORD))(iat->u1.Function ? (void*)iat->u1.Function : real);
            iat->u1.Function = (ULONG_PTR)h_LoaderSleep;
            VirtualProtect(&iat->u1.Function, sizeof(void*), old, &old);
            ++done;
        }
    }
    MLOG(done ? "CSHARP LOADER: B1CSharpLoader found - its start is held until %lu ms after Mono starts ([Mono] CSharpLoaderGateMs)"
              : "CSHARP LOADER: B1CSharpLoader found, but not its Sleep import - not gated (%lu)", s_gateMs);
}

static void Split(const std::string& s, std::vector<std::string>& out)
{
    size_t a = 0;
    while (a <= s.size())
    {
        size_t b = s.find(',', a);
        if (b == std::string::npos) b = s.size();
        std::string t = s.substr(a, b - a);
        while (!t.empty() && (t[0] == ' ' || t[0] == '\t')) t.erase(0, 1);
        while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
        if (!t.empty()) out.push_back(t);
        a = b + 1;
    }
}

static std::string Key(const std::string& t)
{
    size_t e = t.find('=');
    return e == std::string::npos ? t : t.substr(0, e);
}

// the game's options with ours applied: same name replaced, new ones added, -NAME removed
static std::string Merge(const char* game, const char* ours)
{
    std::vector<std::string> g, o;
    Split(game ? game : "", g);
    Split(ours, o);
    for (const std::string& t : o)
    {
        bool remove = t[0] == '-';
        std::string k = Key(remove ? t.substr(1) : t);
        bool done = false;
        for (size_t i = 0; i < g.size(); )
        {
            if (_stricmp(Key(g[i]).c_str(), k.c_str()) == 0)
            {
                if (remove || done) { g.erase(g.begin() + i); continue; }
                g[i] = t; done = true;
            }
            ++i;
        }
        if (!remove && !done) g.push_back(t);
    }
    std::string r;
    for (const std::string& t : g) { if (!r.empty()) r += ','; r += t; }
    return r;
}

static int h_setenv(const char* name, const char* value, int overwrite)
{
    if (name && strcmp(name, "MONO_GC_PARAMS") == 0)
    {
        InterlockedIncrement(&s_seen);
        if (!s_envAt) s_envAt = GetTickCount64();
        GateCSharpLoader();   // in case version.dll wasn't loaded when Glidepath started
        if (s_ours[0])
        {
            std::string m = Merge(value, s_ours);
            MLOG("MONO GC: the game passed \"%s\" - Mono starts with \"%s\" ([Mono] GCParams = %s)",
                 value ? value : "(null)", m.c_str(), s_ours);
            return o_setenv(name, m.c_str(), overwrite);
        }
        MLOG("MONO GC: the game passed \"%s\" (unchanged: [Mono] GCParams is empty)", value ? value : "(null)");
    }
    return o_setenv(name, value, overwrite);
}

// address of the first copy of `s` (with its 0) in the exe's non-code sections
static BYTE* FindData(BYTE* base, IMAGE_SECTION_HEADER* sec, int nsec, const char* s)
{
    size_t n = strlen(s) + 1;
    for (int i = 0; i < nsec; ++i)
    {
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        BYTE* p = base + sec[i].VirtualAddress;
        SIZE_T len = sec[i].Misc.VirtualSize;
        MEMORY_BASIC_INFORMATION mbi;
        BYTE* q = p; BYTE* end = p + len;
        while (q < end && VirtualQuery(q, &mbi, sizeof(mbi)))
        {
            BYTE* rs = (BYTE*)mbi.BaseAddress; BYTE* re = rs + mbi.RegionSize; if (re > end) re = end;
            if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && mbi.Protect)
                for (BYTE* x = (q > rs ? q : rs); x + n <= re; ++x)
                    if (*x == (BYTE)s[0] && memcmp(x, s, n) == 0 && (x == base || x[-1] == 0)) return x;
            q = re;
        }
    }
    return NULL;
}

// g_setenv: the target of the call that follows mov r8d,1 / lea rcx,[rip+str]
static void* FindSetEnv(BYTE* base, IMAGE_SECTION_HEADER* sec, int nsec, BYTE* str)
{
    for (int i = 0; i < nsec; ++i)
    {
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        BYTE* p = base + sec[i].VirtualAddress;
        SIZE_T len = sec[i].Misc.VirtualSize;
        MEMORY_BASIC_INFORMATION mbi;
        BYTE* q = p; BYTE* end = p + len;
        while (q < end && VirtualQuery(q, &mbi, sizeof(mbi)))
        {
            BYTE* rs = (BYTE*)mbi.BaseAddress; BYTE* re = rs + mbi.RegionSize; if (re > end) re = end;
            if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && mbi.Protect)
                for (BYTE* x = (q > rs ? q : rs) + 24; x + 7 + 5 <= re; ++x)
                {
                    if (x[0] != 0x48 || x[1] != 0x8D || x[2] != 0x0D) continue;   // lea rcx,[rip+d32]
                    if (x + 7 + *(int*)(x + 3) != str) continue;
                    bool r8 = false;                                            // mov r8d,1 just before
                    for (BYTE* y = x - 24; y < x; ++y)
                        if (y[0] == 0x41 && y[1] == 0xB8 && *(int*)(y + 2) == 1) { r8 = true; break; }
                    if (!r8 || x[7] != 0xE8) continue;                          // call rel32 right after
                    return x + 12 + *(int*)(x + 8);
                }
            q = re;
        }
    }
    return NULL;
}

// ============================================================================
//  [Mono] JitRecord = 1 - write every method Mono had to compile or load
//  (mono_jit_compile_method_with_opt taking >= JitRecordMinUs) with its full
//  name to glidepath_jit_record.txt next to the exe. In JIT mode (B1CSharpLoader
//  EnableJit=1) that is the code compiled on the spot during play - the list a
//  warm-up can compile ahead of time next launch. Read-only: names are logged
//  after the compile returns; nothing is changed.
// ============================================================================
typedef void* (*PFN_Compile)(void* method, unsigned opt, int jitOnly, void* error);
typedef char* (*PFN_FullName)(void* method);
typedef void (*PFN_GFree)(void* p);
static PFN_Compile o_compile = NULL;
static PFN_FullName s_fullName = NULL;
static PFN_GFree s_gfree = NULL;
static LONGLONG s_jitMinTicks = 0, s_qpf = 1;
LONGLONG GpQpc0();   // glidepath.cpp: the clock the hitch log uses ("HITCH .. at N ms")
static SRWLOCK s_jitLock = SRWLOCK_INIT;
static std::vector<void*>* s_jitSeen = NULL;   // sorted
static std::string* s_jitBuf = NULL;
static char s_jitPath[MAX_PATH] = "";
static volatile LONG s_jitCount = 0;
static volatile LONGLONG s_jitTicks = 0;
static __declspec(thread) int t_compileDepth = 0;

static bool JitFresh(void* m)
{
    AcquireSRWLockExclusive(&s_jitLock);
    auto it = std::lower_bound(s_jitSeen->begin(), s_jitSeen->end(), m);
    bool fresh = (it == s_jitSeen->end() || *it != m);
    if (fresh) s_jitSeen->insert(it, m);
    ReleaseSRWLockExclusive(&s_jitLock);
    return fresh;
}

static void* h_compile(void* method, unsigned opt, int jitOnly, void* error)
{
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    int depth = t_compileDepth++;
    void* r = o_compile(method, opt, jitOnly, error);
    t_compileDepth--;
    QueryPerformanceCounter(&b);
    LONGLONG dt = b.QuadPart - a.QuadPart;
    if (r && method && dt >= s_jitMinTicks && JitFresh(method))
    {
        char* n = s_fullName(method);
        if (n)
        {
            char head[64], tail[64];
            sprintf_s(head, "%.3f\t%lu\t%d\t", dt * 1000.0 / s_qpf, GetCurrentThreadId(), depth);
            // when it finished (hitch log's clock), and where its code is: names JIT code ("?+0x...") in the hitch log
            sprintf_s(tail, "\t%.1f\t%llX\n", (b.QuadPart - GpQpc0()) * 1000.0 / s_qpf, (unsigned long long)(ULONG_PTR)r);
            AcquireSRWLockExclusive(&s_jitLock);
            s_jitBuf->append(head).append(n).append(tail);
            ReleaseSRWLockExclusive(&s_jitLock);
            s_gfree(n);
        }
        InterlockedIncrement(&s_jitCount);
        if (depth == 0) InterlockedAdd64(&s_jitTicks, dt);
    }
    return r;
}

static DWORD WINAPI JitWriter(void*)
{
    for (;;)
    {
        Sleep(2000);
        std::string take;
        AcquireSRWLockExclusive(&s_jitLock);
        take.swap(*s_jitBuf);
        ReleaseSRWLockExclusive(&s_jitLock);
        if (take.empty()) continue;
        FILE* f = NULL;
        if (fopen_s(&f, s_jitPath, "ab") == 0 && f) { fwrite(take.data(), 1, take.size(), f); fclose(f); }
    }
}

// [Mono] JitRecordMaxMB (0.6.9): the record grows by one session's list every launch (Wukong: ~13 MB a session). Past
// the cap, keep only the newest sessions - the newest half of the cap, cut at a session line - so the warm-up's list
// stays recent and its read at the title screen stays short. 0 = no cap.
static void JitRecordTrim(const char* path, int maxMB)
{
    if (maxMB <= 0) return;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fa)) return;
    unsigned long long size = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    unsigned long long cap = (unsigned long long)maxMB << 20;
    if (size <= cap) return;
    unsigned long long keep = cap / 2;
    FILE* f = NULL;
    if (fopen_s(&f, path, "rb") != 0 || !f) return;
    std::string tail; tail.resize((size_t)keep);
    bool ok = _fseeki64(f, (long long)(size - keep), SEEK_SET) == 0 && fread(&tail[0], 1, tail.size(), f) == tail.size();
    fclose(f);
    if (!ok) return;
    size_t at = tail.find("\n=== session ");
    char tmp[MAX_PATH]; sprintf_s(tmp, "%s.trim", path);
    FILE* o = NULL;
    if (fopen_s(&o, tmp, "wb") != 0 || !o) return;
    if (at != std::string::npos) fwrite(tail.data() + at + 1, 1, tail.size() - at - 1, o);
    bool wrote = ferror(o) == 0;
    fclose(o);
    if (!wrote || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) { DeleteFileA(tmp); return; }
    MLOG("MONO JIT: the record was %.0f MB (JitRecordMaxMB = %d) - kept its newest sessions, %.0f MB", size / 1048576.0, maxMB,
         at != std::string::npos ? (tail.size() - at - 1) / 1048576.0 : 0.0);
}

// the start of the function holding `p`, from the exe's unwind table (follows chained entries)
static BYTE* FuncStart(BYTE* p)
{
    DWORD64 ib = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)p, &ib, NULL);
    for (int guard = 0; rf && guard < 32; ++guard)
    {
        BYTE* ui = (BYTE*)(ib + rf->UnwindData);
        if (!((ui[0] >> 3) & UNW_FLAG_CHAININFO)) return (BYTE*)(ib + rf->BeginAddress);
        rf = (PRUNTIME_FUNCTION)(ui + 4 + ((ui[2] + 1) & ~1) * 2);
    }
    return NULL;
}

// lea r64,[rip+d32] that points at `target`, within [lo,hi)
static BYTE* FindLeaTo(BYTE* lo, BYTE* hi, BYTE* target)
{
    MEMORY_BASIC_INFORMATION mbi;
    for (BYTE* q = lo; q < hi && VirtualQuery(q, &mbi, sizeof(mbi)); )
    {
        BYTE* rs = (BYTE*)mbi.BaseAddress; BYTE* re = rs + mbi.RegionSize; if (re > hi) re = hi;
        if (mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) && !(mbi.Protect & PAGE_GUARD))
            for (BYTE* x = (q > rs ? q : rs); x + 7 <= re; ++x)
                if ((x[0] == 0x48 || x[0] == 0x4C) && x[1] == 0x8D && (x[2] & 0xC7) == 0x05 && x + 7 + *(int*)(x + 3) == target) return x;
        q = re;
    }
    return NULL;
}

static void JitRecordInit(const char* ini, BYTE* base, IMAGE_SECTION_HEADER* sec, int nsec, BYTE* near_, PFN_Hook hook)
{
    if (!GetPrivateProfileIntA("Mono", "JitRecord", 0, ini)) return;
    DWORD t0 = GetTickCount();
    BYTE* lo = near_ - 0x200000; BYTE* hi = near_ + 0x800000;
    BYTE* s1 = FindData(base, sec, nsec, "mono_jit_compile_method_with_opt");
    BYTE* s2 = FindData(base, sec, nsec, "Method %s emitted at %p to %p (code length %d) [%s]\n");
    if (!s2) s2 = FindData(base, sec, nsec, "Method %s emitted at %p to %p (code length %d) [%s]");
    BYTE* l1 = s1 ? FindLeaTo(lo, hi, s1) : NULL;
    BYTE* l2 = s2 ? FindLeaTo(lo, hi, s2) : NULL;
    BYTE* compile = l1 ? FuncStart(l1) : NULL;
    // just before the message: mov rcx,<method> / call mono_method_get_full_name
    BYTE* full = NULL;
    if (l2)
        for (BYTE* y = l2 - 8; y > l2 - 0x50 && !full; --y)
            if ((y[0] == 0x48 || y[0] == 0x49) && y[1] == 0x8B && (y[2] & 0x38) == 0x08 && (y[2] & 0xC0) != 0xC0 && y[3] == 0xE8)
            {
                BYTE* t = y + 8 + *(int*)(y + 4);
                if (t[0] == 0xBA && *(int*)(t + 1) == 1) full = t;   // mov edx,1 (with signature)
            }
    // just after: call g_print, then mov rcx,<name> / call g_free (test rcx,rcx; je; jmp [free])
    BYTE* gfree = NULL;
    if (l2)
    {
        int calls = 0;
        for (BYTE* y = l2 + 7; y < l2 + 0x24 && !gfree; ++y)
            if (y[0] == 0xE8)
            {
                BYTE* t = y + 5 + *(int*)(y + 1);
                if (++calls == 2 && t[0] == 0x48 && t[1] == 0x85 && t[2] == 0xC9) gfree = t;
                y += 4;
            }
    }
    if (!compile || !full || !gfree)
    {
        MLOG("MONO JIT: [Mono] JitRecord - Mono's compile entry not found (compile %p, name %p, free %p) - not recording", compile, full, gfree);
        return;
    }
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpf = f.QuadPart;
    s_jitMinTicks = s_qpf * GetPrivateProfileIntA("Mono", "JitRecordMinUs", 100, ini) / 1000000;
    s_fullName = (PFN_FullName)full; s_gfree = (PFN_GFree)gfree;
    s_jitSeen = new std::vector<void*>(); s_jitSeen->reserve(65536);
    s_jitBuf = new std::string();
    GetModuleFileNameA(NULL, s_jitPath, MAX_PATH);
    char* sl = strrchr(s_jitPath, '\\'); if (sl) sl[1] = 0;
    strcat_s(s_jitPath, "glidepath_jit_record.txt");
    JitRecordTrim(s_jitPath, GetPrivateProfileIntA("Mono", "JitRecordMaxMB", 64, ini));
    {
        FILE* fh = NULL;
        if (fopen_s(&fh, s_jitPath, "ab") == 0 && fh)
        {
            SYSTEMTIME st; GetLocalTime(&st);
            fprintf(fh, "=== session %04d-%02d-%02d %02d:%02d:%02d | columns: ms, thread, nesting, method, at ms (hitch-log clock), code address\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            fclose(fh);
        }
    }
    if (!hook(compile, (void*)h_compile, (void**)&o_compile))
    {
        MLOG("MONO JIT: hooking mono_jit_compile_method_with_opt at exe+0x%llX FAILED - not recording", (unsigned long long)(compile - base));
        return;
    }
    CloseHandle(CreateThread(NULL, 0, JitWriter, NULL, 0, NULL));
    MLOG("MONO JIT: recording compiles >= %d us to %s (compile exe+0x%llX, name exe+0x%llX, free exe+0x%llX, %lu ms to find)",
         GetPrivateProfileIntA("Mono", "JitRecordMinUs", 100, ini), s_jitPath, (unsigned long long)(compile - base),
         (unsigned long long)(full - base), (unsigned long long)(gfree - base), GetTickCount() - t0);
}

// ---------------------------------------------------------------------------
// GLIDEPATH: [Mono] GcLog = N (ms; 0 = off). Every collection of Mono's garbage collector (sgen) that takes N ms or
// more gets a "MONO GC:" line: how long the collecting thread was held, when it ended (hitch log's clock), which
// thread asked, the generation (0 = nursery, 1 = old) and Mono's own reason - "Nursery full" (a minor collection),
// "Minor allowance" (the old generation grew past its allowance: a major collection starts), "Finish concurrent
// collection", "user request" (the game called GC.Collect). A summary per reason is written at exit, so a run shows
// how many collections fell into play and what each cost. Every collection goes through one function
// (sgen_perform_collection_inner); it is found by the text "Concurrent start", which only that function passes on.
// ---------------------------------------------------------------------------
typedef void (*PFN_Collect)(size_t requested, int generation, const char* reason, int forcedSerial, int stw);
static PFN_Collect o_collect = NULL;
static LONGLONG s_gcMinTicks = 0;
static volatile LONG s_gcLines = 0;
struct GcStat { const char* reason; int gen; LONG n; LONGLONG ticks, worst; };
static GcStat s_gc[16];
static LONG s_gcN = 0;
static SRWLOCK s_gcLock = SRWLOCK_INIT;

static void GcReason(const char* r, char* out, size_t n)
{
    out[0] = 0;
    __try { size_t k = 0; for (; r && k + 1 < n && r[k] >= 32 && r[k] < 127; ++k) out[k] = r[k]; out[k] = 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; }
}

static void h_collect(size_t requested, int generation, const char* reason, int forcedSerial, int stw)
{
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    o_collect(requested, generation, reason, forcedSerial, stw);
    QueryPerformanceCounter(&b);
    LONGLONG dt = b.QuadPart - a.QuadPart;
    AcquireSRWLockExclusive(&s_gcLock);
    GcStat* s = NULL;
    for (LONG i = 0; i < s_gcN && !s; ++i) if (s_gc[i].reason == reason && s_gc[i].gen == generation) s = &s_gc[i];
    if (!s && s_gcN < 16) { s = &s_gc[s_gcN++]; s->reason = reason; s->gen = generation; s->n = 0; s->ticks = s->worst = 0; }
    if (s) { s->n++; s->ticks += dt; if (dt > s->worst) s->worst = dt; }
    ReleaseSRWLockExclusive(&s_gcLock);
    if (dt >= s_gcMinTicks && InterlockedIncrement(&s_gcLines) <= 4000)
    {
        char r[64]; GcReason(reason, r, sizeof(r));
        MLOG("MONO GC: %.1f ms collection ended at %.1f ms (thread %lu): generation %d, \"%s\"%s", dt * 1000.0 / s_qpf,
             (b.QuadPart - GpQpc0()) * 1000.0 / s_qpf, GetCurrentThreadId(), generation, r, forcedSerial ? ", forced (not concurrent)" : "");
    }
}

static void GcLogSummary()
{
    if (!o_collect) return;
    AcquireSRWLockShared(&s_gcLock);
    for (LONG i = 0; i < s_gcN; ++i)
    {
        char r[64]; GcReason(s_gc[i].reason, r, sizeof(r));
        MLOG("MONO GC: summary - generation %d, \"%s\": %ld collections, %.0f ms in all, longest %.1f ms", s_gc[i].gen, r, s_gc[i].n,
             s_gc[i].ticks * 1000.0 / s_qpf, s_gc[i].worst * 1000.0 / s_qpf);
    }
    ReleaseSRWLockShared(&s_gcLock);
}

static void GcLogInit(const char* ini, BYTE* base, IMAGE_SECTION_HEADER* sec, int nsec, BYTE* near_, PFN_Hook hook)
{
    int ms = GetPrivateProfileIntA("Mono", "GcLog", 0, ini);
    if (ms <= 0) return;
    DWORD t0 = GetTickCount();
    BYTE* lo = near_ - 0x200000; BYTE* hi = near_ + 0x800000;
    BYTE* str = FindData(base, sec, nsec, "Concurrent start");
    BYTE* use = str ? FindLeaTo(lo, hi, str) : NULL;
    BYTE* fn = use && !FindLeaTo(use + 7, hi, str) ? FuncStart(use) : NULL;   // used in one place only, or it isn't the function we mean
    if (!fn)
    {
        MLOG("MONO GC: [Mono] GcLog - the collector's entry wasn't found (text %p, used at %p) - collections are not logged", str, use);
        return;
    }
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpf = f.QuadPart;
    s_gcMinTicks = s_qpf * ms / 1000;
    if (!hook(fn, (void*)h_collect, (void**)&o_collect))
    {
        o_collect = NULL;
        MLOG("MONO GC: [Mono] GcLog - hooking the collector's entry at exe+0x%llX FAILED - collections are not logged", (unsigned long long)(fn - base));
        return;
    }
    MLOG("MONO GC: logging collections of %d ms or more (collector entry exe+0x%llX, %lu ms to find)", ms, (unsigned long long)(fn - base), GetTickCount() - t0);
}

// B1CSharpLoader reports its mod loading - and a mod that failed to load - only in the console window it opens, which
// closes with the game. Copy that window's text into our log when the game exits, so a run whose mods never started
// says why (2026-12-08: a bench launch sat on the title screen because no mod loaded; nothing recorded the reason).
void MonoJitSummary();
void LoaderConsoleDump()
{
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1)) return;   // the exit hook runs twice
    GcLogSummary(); MonoJitSummary();
    if (!s_gatePatched) return;                  // no loader in this game   // no loader in this game, or already copied (the exit hook runs twice)
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (!h || h == INVALID_HANDLE_VALUE || !GetConsoleScreenBufferInfo(h, &info)) { MLOG("CSHARP LOADER: no console window to copy at exit"); return; }
    int cols = info.dwSize.X; if (cols > 1024) cols = 1024; if (cols < 1) return;
    int last = info.dwCursorPosition.Y; if (last >= info.dwSize.Y) last = info.dwSize.Y - 1;
    MLOG("CSHARP LOADER: its console window at exit (%d rows used):", last + 1);
    std::vector<wchar_t> w(cols + 1); char line[2048]; int shown = 0;
    for (int y = 0; y <= last && shown < 400; ++y)
    {
        COORD c = { 0, (SHORT)y }; DWORD got = 0;
        if (!ReadConsoleOutputCharacterW(h, w.data(), (DWORD)cols, c, &got)) break;
        while (got && w[got - 1] == L' ') --got;
        if (!got) continue;
        w[got] = 0;
        if (!WideCharToMultiByte(CP_UTF8, 0, w.data(), -1, line, sizeof(line), NULL, NULL)) continue;
        MLOG("  | %s", line); ++shown;
    }
}

// the summary line for the log (called at exit if Glidepath has an exit path; also usable from a timer)
void MonoJitSummary()
{
    if (!o_compile) return;
    MLOG("MONO JIT: %ld methods compiled or loaded (>= threshold), %.0f ms total at top level", s_jitCount, s_jitTicks * 1000.0 / s_qpf);
}

void MonoGcInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    s_log = log;
    GetPrivateProfileStringA("Mono", "GCParams", "", s_ours, sizeof(s_ours), ini);
    char* c = strchr(s_ours, ';'); if (c) *c = 0;   // a comment after the value
    for (char* e = s_ours + strlen(s_ours); e > s_ours && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
    if (!GetPrivateProfileIntA("Mono", "Enabled", 1, ini)) { MLOG("MONO GC: [Mono] Enabled = 0 - not hooked"); return; }
    s_gateMs = (DWORD)GetPrivateProfileIntA("Mono", "CSharpLoaderGateMs", 10000, ini);

    DWORD t0 = GetTickCount();
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    int nsec = nt->FileHeader.NumberOfSections;
    BYTE* str = FindData(base, sec, nsec, "MONO_GC_PARAMS");
    if (!str) return;   // not a Mono game: silent
    void* fn = FindSetEnv(base, sec, nsec, str);
    if (!fn)
    {
        MLOG("MONO GC: Mono found, but not the game's g_setenv(\"MONO_GC_PARAMS\") call - [Mono] GCParams not applied");
        return;
    }
    if (!hook(fn, (void*)h_setenv, (void**)&o_setenv))
    {
        MLOG("MONO GC: hooking g_setenv at exe+0x%llX FAILED - [Mono] GCParams not applied", (unsigned long long)((BYTE*)fn - base));
        return;
    }
    MLOG("MONO GC: g_setenv at exe+0x%llX hooked (%lu ms to find)%s%s%s", (unsigned long long)((BYTE*)fn - base),
         GetTickCount() - t0, s_ours[0] ? " - GCParams = " : " - log only", s_ours, s_seen ? " - NOTE: it ran before the hook" : "");
    if (s_seen && !s_envAt) s_envAt = GetTickCount64();
    GateCSharpLoader();
    JitRecordInit(ini, base, sec, nsec, (BYTE*)fn, hook);
    GcLogInit(ini, base, sec, nsec, (BYTE*)fn, hook);
}
