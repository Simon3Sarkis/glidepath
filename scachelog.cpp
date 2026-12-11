// ============================================================================
//  scachelog.cpp - GLIDEPATH 0.7.7: [Diagnostics] ShaderCacheLog (off by default)
// ----------------------------------------------------------------------------
//  Logs what happens to Windows' own shader cache (D3DSCache.dll, the SQLite
//  files under %LOCALAPPDATA%\D3DSCache that the graphics driver keeps its
//  compiled shaders in) to glidepath_scache.txt beside the DLL.
//
//  Why: S.T.A.L.K.E.R. 2 (2026-12-10) stopped launching. Its log shows a few
//  pipelines failing with E_OUTOFMEMORY right after the engine starts; then an
//  access violation inside ShaderCache_AddValue1 -> RtlEnterCriticalSection
//  (writing 0x24: a critical section whose memory is gone), called by the
//  NVIDIA driver while the game compiles on 24 threads. The cache's files are
//  healthy, so a cache object is being torn down while other threads still add
//  to it. This names who creates, destroys and clears each cache, which calls
//  fail and with what, and whether anything uses a cache after it was destroyed.
//
//  Only watches: every call goes on unchanged with the same arguments and its
//  result comes back unchanged. The signatures aren't documented, so each hook
//  takes and passes on 8 pointer-sized arguments (x64: 4 in registers, the rest
//  read from the caller's stack - harmless when the function has fewer).
//  The text goes straight to the file with WriteFile.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "third_party/minhook/include/MinHook.h"

typedef void (*PFN_Log)(const char*, ...);
typedef INT64 (*PFN8)(void*, void*, void*, void*, void*, void*, void*, void*);

static HANDLE s_file = INVALID_HANDLE_VALUE;
static LARGE_INTEGER s_freq, s_t0;
static SRWLOCK s_lock = SRWLOCK_INIT;
static volatile LONG s_inside = 0;         // threads inside AddValue / FindValue right now
static volatile LONG s_adds = 0, s_finds = 0, s_addFails = 0, s_findFails = 0, s_afterDestroy = 0;
static void* s_destroyed[256];              // handles passed to ShaderCache_Destroy
static int s_nDestroyed = 0;

static void Out(const char* fmt, ...)
{
    if (s_file == INVALID_HANDLE_VALUE) return;
    char b[2048];
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    int p = _snprintf_s(b, sizeof(b), _TRUNCATE, "%9.1f ms | thread %5lu | ", (double)(q.QuadPart - s_t0.QuadPart) * 1000.0 / s_freq.QuadPart,
                        GetCurrentThreadId());
    if (p < 0) p = 0;
    va_list ap; va_start(ap, fmt);
    int k = _vsnprintf_s(b + p, sizeof(b) - p, _TRUNCATE, fmt, ap);
    va_end(ap);
    p = k < 0 ? (int)strlen(b) : p + k;
    if (p > (int)sizeof(b) - 3) p = (int)sizeof(b) - 3;
    b[p++] = '\r'; b[p++] = '\n';
    DWORD w; AcquireSRWLockExclusive(&s_lock); WriteFile(s_file, b, (DWORD)p, &w, NULL); ReleaseSRWLockExclusive(&s_lock);
}

static int Where(char* out, size_t n, void* a)
{
    HMODULE m = NULL;
    if (a && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)a, &m) && m)
    {
        char path[MAX_PATH];
        DWORD l = GetModuleFileNameA(m, path, MAX_PATH);
        const char* b = path;
        for (DWORD i = 0; i < l && i < MAX_PATH; ++i) if (path[i] == '\\') b = path + i + 1;
        return _snprintf_s(out, n, _TRUNCATE, "%s+0x%llX", l ? b : "?", (unsigned long long)((char*)a - (char*)m));
    }
    return _snprintf_s(out, n, _TRUNCATE, "%p", a);
}

static void Stack(const char* what)
{
    void* fr[24];
    USHORT n = RtlCaptureStackBackTrace(2, 24, fr, NULL);
    char s[1500]; int p = 0;
    for (USHORT i = 0; i < n && p < (int)sizeof(s) - 80; ++i)
    {
        if (i) p += _snprintf_s(s + p, sizeof(s) - p, _TRUNCATE, " < ");
        int k = Where(s + p, sizeof(s) - p, fr[i]);
        if (k > 0) p += k;
    }
    s[p < (int)sizeof(s) ? p : (int)sizeof(s) - 1] = 0;
    Out("  %s stack: %s", what, s);
}

static bool WasDestroyed(void* h)
{
    bool hit = false;
    AcquireSRWLockShared(&s_lock);
    for (int i = 0; i < s_nDestroyed && !hit; ++i) hit = s_destroyed[i] == h;
    ReleaseSRWLockShared(&s_lock);
    return hit;
}

// reads a pointer the call wrote, guarded (the signatures aren't documented)
static void* ReadPtr(void* p)
{
    void* v = NULL;
    __try { if (p) v = *(void* volatile*)p; } __except (EXCEPTION_EXECUTE_HANDLER) { v = NULL; }
    return v;
}

// one hook per export: its name, the original, and what kind of call it is
enum Kind { K_LIFE, K_ADD, K_FIND, K_OTHER };
struct Hook { const char* name; Kind kind; PFN8 orig; };
static Hook s_hooks[] =
{
    { "ShaderCache_Create", K_LIFE }, { "ShaderCache_Destroy", K_LIFE }, { "ShaderCache_Clear", K_LIFE },
    { "ShaderCache_Delete", K_LIFE }, { "ShaderCache_Flush", K_OTHER },
    { "ShaderCache_AddValue", K_ADD }, { "ShaderCache_AddValue1", K_ADD },
    { "ShaderCache_FindValue", K_FIND }, { "ShaderCache_FindValue1", K_FIND },
    { "ShaderCache_SetApplicationIdentity", K_OTHER }, { "ShaderCache_SetCompilerIdentity", K_OTHER },
};

template <int I>
static INT64 Det(void* a, void* b, void* c, void* d, void* e, void* f, void* g, void* h)
{
    Hook& k = s_hooks[I];
    if (k.kind == K_ADD || k.kind == K_FIND)
    {
        if (WasDestroyed(a) && InterlockedIncrement(&s_afterDestroy) <= 20)
        {
            Out("%s on cache %p AFTER it was destroyed", k.name, a);
            Stack(k.name);
        }
        InterlockedIncrement(&s_inside);
        InterlockedIncrement(k.kind == K_ADD ? &s_adds : &s_finds);
        INT64 r = k.orig(a, b, c, d, e, f, g, h);
        InterlockedDecrement(&s_inside);
        HRESULT hr = (HRESULT)(INT32)r;
        if (FAILED(hr))
        {
            LONG n = InterlockedIncrement(k.kind == K_ADD ? &s_addFails : &s_findFails);
            // a lookup that misses is normal; anything else, and every failed add, is written (the first 200)
            if (k.kind == K_ADD || hr != (HRESULT)0x80070490)
                if (n <= 200)
                {
                    Out("%s on cache %p FAILED 0x%08lX (%ld threads inside the cache)", k.name, a, (unsigned long)hr, s_inside + 1);
                    if (n <= 40) Stack(k.name);
                }
        }
        return r;
    }
    if (I == 1)   // ShaderCache_Destroy
    {
        Out("%s cache %p | %ld threads inside AddValue/FindValue right now | adds %ld (%ld failed), finds %ld",
            k.name, a, s_inside, s_adds, s_addFails, s_finds);
        Stack(k.name);
        AcquireSRWLockExclusive(&s_lock);
        if (s_nDestroyed < 256) s_destroyed[s_nDestroyed++] = a;
        ReleaseSRWLockExclusive(&s_lock);
        INT64 r = k.orig(a, b, c, d, e, f, g, h);
        Out("%s cache %p -> 0x%08lX", k.name, a, (unsigned long)(INT32)r);
        return r;
    }
    INT64 r = k.orig(a, b, c, d, e, f, g, h);
    Out("%s (%p, %p, %p, %p) -> 0x%08lX", k.name, a, b, c, d, (unsigned long)(INT32)r);
    if (k.kind == K_LIFE) Stack(k.name);
    if (I == 0 && SUCCEEDED((HRESULT)(INT32)r))   // ShaderCache_Create: the new cache comes back through the second argument
    {
        void* h = ReadPtr(b);
        Out("  new cache %p", h);
        // a new cache can reuse the address of one destroyed before: that one is no longer "destroyed"
        AcquireSRWLockExclusive(&s_lock);
        for (int i = 0; i < s_nDestroyed; ++i) if (s_destroyed[i] == h) s_destroyed[i] = s_destroyed[--s_nDestroyed];
        ReleaseSRWLockExclusive(&s_lock);
    }
    return r;
}

static void* const s_dets[] = { (void*)Det<0>, (void*)Det<1>, (void*)Det<2>, (void*)Det<3>, (void*)Det<4>, (void*)Det<5>,
                                (void*)Det<6>, (void*)Det<7>, (void*)Det<8>, (void*)Det<9>, (void*)Det<10> };
static_assert(sizeof(s_dets) / sizeof(s_dets[0]) == sizeof(s_hooks) / sizeof(s_hooks[0]), "one detour per hook");

void SCacheLogInit(const char* ini, const char* dir, PFN_Log log)
{
    if (!GetPrivateProfileIntA("Diagnostics", "ShaderCacheLog", 0, ini)) return;
    QueryPerformanceFrequency(&s_freq); QueryPerformanceCounter(&s_t0);
    char path[MAX_PATH];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%sglidepath_scache.txt", dir);
    s_file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (s_file == INVALID_HANDLE_VALUE) { log("SHADER CACHE LOG: can't write %s", path); return; }
    bool already = GetModuleHandleW(L"D3DSCache.dll") != NULL;
    HMODULE m = LoadLibraryExW(L"D3DSCache.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) { log("SHADER CACHE LOG: D3DSCache.dll didn't load"); return; }
    SYSTEMTIME st; GetLocalTime(&st);
    Out("=== %04d-%02d-%02d %02d:%02d:%02d | D3DSCache.dll %s at Glidepath's start | ms since this line",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, already ? "already loaded" : "loaded now");
    int ok = 0;
    for (int i = 0; i < (int)(sizeof(s_hooks) / sizeof(s_hooks[0])); ++i)
    {
        void* f = (void*)GetProcAddress(m, s_hooks[i].name);
        if (f && MH_CreateHook(f, s_dets[i], (void**)&s_hooks[i].orig) == MH_OK && MH_EnableHook(f) == MH_OK) ++ok;
        else Out("  %s not hooked", s_hooks[i].name);
    }
    log("SHADER CACHE LOG: on - %d of %d D3DSCache calls watched, written to glidepath_scache.txt ([Diagnostics] ShaderCacheLog)",
        ok, (int)(sizeof(s_hooks) / sizeof(s_hooks[0])));
}
