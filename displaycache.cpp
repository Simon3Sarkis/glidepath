// ============================================================================
//  displaycache.cpp - GLIDEPATH 0.6.8: [Fix] CacheDisplayModes
// ----------------------------------------------------------------------------
//  Black Myth: Wukong's game thread asks Windows for the screen's display modes
//  while you play (user32 EnumDisplaySettings / EnumDisplayDevices, from the
//  game's own code): in the hitch recorder those calls took up to 300 ms of a
//  frame. A mode list only changes when a screen is plugged in or out or the
//  driver changes, so the answers can be kept:
//
//   - the mode list (mode 0, 1, 2... until Windows says there are no more) and
//     the list of display devices are answered from memory once seen;
//   - the current and registry settings (ENUM_CURRENT_SETTINGS,
//     ENUM_REGISTRY_SETTINGS) are kept for 250 ms only, so a burst of calls in
//     one frame is answered once and a mode change shows up at once;
//   - a background thread fills the cache a few seconds after launch (the mode
//     list of every screen) and every 2 s compares the screens and their current
//     modes with what it saw; when anything differs the whole cache is dropped
//     and filled again in the background.
//
//  1 = on, 2 = measure only (the calls are timed and counted, nothing is kept),
//  0 = off (nothing hooked). A DISPLAY line in each 30 s STATS block says how
//  many calls the game made, how long Windows took and how many the cache
//  answered. Only the W (wide) functions are hooked - the ones Unreal uses.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string>
#include <unordered_map>
#include <set>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
static PFN_Log s_log = NULL;
#define DLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

typedef BOOL (WINAPI* PFN_EDS)(LPCWSTR, DWORD, DEVMODEW*);
typedef BOOL (WINAPI* PFN_EDSEx)(LPCWSTR, DWORD, DEVMODEW*, DWORD);
typedef BOOL (WINAPI* PFN_EDD)(LPCWSTR, DWORD, PDISPLAY_DEVICEW, DWORD);
static PFN_EDS   o_EDS = NULL;
static PFN_EDSEx o_EDSEx = NULL;
static PFN_EDD   o_EDD = NULL;

static int s_mode = 0;                  // 0 off, 1 cache, 2 measure only
static thread_local int t_depth = 0;    // our own calls and user32's inner calls go straight through
static thread_local bool t_background = false;   // the watch thread: not counted as the game's calls
static SRWLOCK s_lock = SRWLOCK_INIT;
static volatile LONG s_gen = 0;         // bumped when the screens change: every entry older is dropped

struct Entry
{
    LONG gen;
    ULONGLONG at;        // GetTickCount64 when stored
    BOOL ret;
    DWORD err;           // GetLastError after the call (kept for FALSE answers)
    DWORD size;          // bytes of data that are valid
    BYTE data[sizeof(DEVMODEW) > sizeof(DISPLAY_DEVICEW) ? sizeof(DEVMODEW) : sizeof(DISPLAY_DEVICEW)];
};
// key: kind (S = EnumDisplaySettingsW, X = ...ExW, D = devices) | caller's struct size | flags | number | device name (lower case)
static std::unordered_map<std::wstring, Entry>& s_cache = *new std::unordered_map<std::wstring, Entry>;
// (device, flags) pairs the game enumerated modes for: filled again in the background after a change.
// flags PLAIN = the call without Ex: Windows answers it a little differently (dmSize 188, not 220), so it is kept apart.
static const DWORD PLAIN = 0xFFFFFFFF;
static std::set<std::pair<std::wstring, DWORD>>& s_enumerated = *new std::set<std::pair<std::wstring, DWORD>>;

// counters for the DISPLAY line (this window / whole session)
static volatile LONG s_callsModes = 0, s_callsCurrent = 0, s_callsDevices = 0, s_hits = 0, s_notKept = 0;
static volatile LONG64 s_ticksIn = 0, s_ticksLongest = 0;
static volatile LONG s_flushes = 0, s_flushesWin = 0;
static LONGLONG s_qpcFreq = 1;

static std::wstring Lower(LPCWSTR s)
{
    std::wstring r = s ? s : L"";
    for (auto& c : r) c = (wchar_t)towlower(c);
    return r;
}

static std::wstring Key(wchar_t kind, DWORD size, LPCWSTR dev, DWORD num, DWORD flags)
{
    wchar_t head[64];
    _snwprintf_s(head, _countof(head), _TRUNCATE, L"%c|%lX|%lX|%lX|", kind, size, flags, num);
    return head + Lower(dev);
}

static void Timed(LONGLONG t0)
{
    LARGE_INTEGER t1; QueryPerformanceCounter(&t1);
    LONG64 d = t1.QuadPart - t0;
    InterlockedAdd64(&s_ticksIn, d);
    LONG64 cur = s_ticksLongest;
    while (d > cur && InterlockedCompareExchange64(&s_ticksLongest, d, cur) != cur) cur = s_ticksLongest;
}

// Looks the call up; on a miss calls Windows (call() fills 'out') and keeps the answer.
// kind S = the plain EnumDisplaySettingsW: Windows ignores the caller's dmSize and dmDriverExtra there and always
//          writes the same bytes (188 of them, dmSize set to 188) - checked with dmSize 0, 50, 300 and junk - so
//          the key has no size and a game that never fills dmSize in (Wukong) is served too;
// kind X = EnumDisplaySettingsExW: writes the caller's dmSize bytes, so the size is part of the key;
// kind D = EnumDisplayDevicesW: the caller's cb bytes.
// The kept bytes go back exactly as Windows wrote them. ttlMs 0 = until the screens change.
template <class F>
static BOOL Serve(wchar_t kind, const std::wstring& key, void* out, DWORD inSize, DWORD ttlMs, F call)
{
    bool can = kind == L'S' ? true
             : kind == L'X' ? inSize >= offsetof(DEVMODEW, dmFields) + sizeof(DWORD) && inSize <= sizeof(DEVMODEW)
             : inSize >= sizeof(DWORD) && inSize <= sizeof(DISPLAY_DEVICEW);
    if (s_mode == 1 && can)
    {
        AcquireSRWLockShared(&s_lock);
        auto it = s_cache.find(key);
        bool hit = it != s_cache.end() && it->second.gen == s_gen &&
                   (!ttlMs || GetTickCount64() - it->second.at <= ttlMs);
        Entry e;
        if (hit) e = it->second;
        ReleaseSRWLockShared(&s_lock);
        if (hit)
        {
            if (!t_background) InterlockedIncrement(&s_hits);
            if (e.ret) memcpy(out, e.data, e.size);   // what Windows wrote
            SetLastError(e.err);
            return e.ret;
        }
    }
    LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
    LONG genBefore = s_gen;   // the screens may change while Windows answers (up to ~300 ms): such an answer isn't kept
    ++t_depth;
    BOOL ret = call();
    DWORD err = GetLastError();
    --t_depth;
    if (!t_background) Timed(t0.QuadPart);   // the background fill isn't the game's time
    // how much Windows wrote; a settings answer with driver data after the struct isn't kept (its size would vary)
    DWORD wrote = !ret ? 0 : kind == L'S' ? ((DEVMODEW*)out)->dmSize : inSize;
    bool keep = can && wrote <= sizeof(Entry::data) && !(kind != L'D' && ret && ((DEVMODEW*)out)->dmDriverExtra);
    if (s_mode == 1 && !keep && !t_background) InterlockedIncrement(&s_notKept);
    if (s_mode == 1 && keep)
    {
        Entry e;
        e.gen = genBefore; e.at = GetTickCount64(); e.ret = ret; e.err = err; e.size = wrote;
        memcpy(e.data, out, wrote);
        AcquireSRWLockExclusive(&s_lock);
        if (s_cache.size() < 20000 && s_gen == genBefore) s_cache[key] = e;
        ReleaseSRWLockExclusive(&s_lock);
    }
    SetLastError(err);
    return ret;
}

static bool CurrentLike(DWORD num) { return num == ENUM_CURRENT_SETTINGS || num == ENUM_REGISTRY_SETTINGS; }

static BOOL Settings(LPCWSTR dev, DWORD num, DEVMODEW* dm, DWORD flags, bool ex)
{
    auto call = [&]() { return ex ? o_EDSEx(dev, num, dm, flags) : o_EDS(dev, num, dm); };
    if (t_depth || !dm) return call();
    if (CurrentLike(num)) InterlockedIncrement(&s_callsCurrent);
    else
    {
        InterlockedIncrement(&s_callsModes);
        if (num == 0 && s_mode == 1)
        {
            AcquireSRWLockExclusive(&s_lock);
            if (s_enumerated.size() < 64) s_enumerated.insert({ Lower(dev), ex ? flags : PLAIN });
            ReleaseSRWLockExclusive(&s_lock);
        }
    }
    // dmDriverExtra on the way in is often junk: Windows ignores it unless the driver has private data to add, and
    // then the answer says so in its own dmDriverExtra - such answers aren't kept (Serve)
    DWORD size = ex ? dm->dmSize : 0;
    return Serve(ex ? L'X' : L'S', Key(ex ? L'X' : L'S', size, dev, num, flags), dm, size, CurrentLike(num) ? 250 : 0, call);
}

static BOOL WINAPI h_EDS(LPCWSTR dev, DWORD num, DEVMODEW* dm) { return Settings(dev, num, dm, 0, false); }
static BOOL WINAPI h_EDSEx(LPCWSTR dev, DWORD num, DEVMODEW* dm, DWORD flags) { return Settings(dev, num, dm, flags, true); }
static BOOL WINAPI h_EDD(LPCWSTR dev, DWORD num, PDISPLAY_DEVICEW dd, DWORD flags)
{
    if (t_depth || !dd) return o_EDD(dev, num, dd, flags);
    InterlockedIncrement(&s_callsDevices);
    return Serve(L'D', Key(L'D', dd->cb, dev, num, flags), dd, dd->cb, 0, [&]() { return o_EDD(dev, num, dd, flags); });
}

// ---- the background thread: fill the cache, watch the screens
static std::wstring Signature()
{
    std::wstring sig;
    ++t_depth;
    for (DWORD i = 0; i < 16; ++i)
    {
        DISPLAY_DEVICEW dd = { sizeof(dd) };
        if (!o_EDD(NULL, i, &dd, 0)) break;
        wchar_t b[128];
        DEVMODEW dm = {}; dm.dmSize = sizeof(dm);
        BOOL cur = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) && o_EDSEx(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm, 0);
        _snwprintf_s(b, _countof(b), _TRUNCATE, L"%s:%lX:%lux%lu@%lu/%lu;", dd.DeviceName, dd.StateFlags,
                     cur ? dm.dmPelsWidth : 0, cur ? dm.dmPelsHeight : 0, cur ? dm.dmDisplayFrequency : 0, cur ? dm.dmBitsPerPel : 0);
        sig += b;
    }
    --t_depth;
    return sig;
}

// Fills the mode lists the game will ask for: every screen's with the plain call (what Unreal uses), and the
// calls and flags the game used.
static void Prewarm()
{
    std::set<std::pair<std::wstring, DWORD>> want;
    AcquireSRWLockShared(&s_lock);
    want = s_enumerated;
    ReleaseSRWLockShared(&s_lock);
    want.insert({ L"", PLAIN });
    {
        ++t_depth;
        for (DWORD i = 0; i < 16; ++i)
        {
            DISPLAY_DEVICEW dd = { sizeof(dd) };
            if (!o_EDD(NULL, i, &dd, 0)) break;
            if (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) want.insert({ Lower(dd.DeviceName), PLAIN });
        }
        --t_depth;
    }
    for (auto& w : want)
        for (DWORD n = 0; n < 4096; ++n)
        {
            DEVMODEW dm = {}; dm.dmSize = sizeof(dm);
            LPCWSTR dev = w.first.empty() ? NULL : w.first.c_str();
            bool plain = w.second == PLAIN;
            BOOL ok = Serve(plain ? L'S' : L'X', Key(plain ? L'S' : L'X', plain ? 0 : sizeof(dm), dev, n, plain ? 0 : w.second), &dm, sizeof(dm), 0,
                            [&]() { return plain ? o_EDS(dev, n, &dm) : o_EDSEx(dev, n, &dm, w.second); });
            if (!ok) break;
        }
    for (DWORD n = 0; n < 16; ++n)
    {
        DISPLAY_DEVICEW dd = { sizeof(dd) };
        if (!Serve(L'D', Key(L'D', sizeof(dd), NULL, n, 0), &dd, sizeof(dd), 0, [&]() { return o_EDD(NULL, n, &dd, 0); })) break;
    }
}

// the game (or Windows on its behalf) changes the display mode: drop the kept answers at once, not 2 s later
typedef LONG (WINAPI* PFN_CDSEx)(LPCWSTR, DEVMODEW*, HWND, DWORD, LPVOID);
static PFN_CDSEx o_CDSEx = NULL;
static LONG WINAPI h_CDSEx(LPCWSTR dev, DEVMODEW* dm, HWND hwnd, DWORD flags, LPVOID param)
{
    LONG r = o_CDSEx(dev, dm, hwnd, flags, param);
    if (r == DISP_CHANGE_SUCCESSFUL && !(flags & CDS_TEST))
    {
        InterlockedIncrement(&s_gen);
        AcquireSRWLockExclusive(&s_lock);
        s_cache.clear();
        ReleaseSRWLockExclusive(&s_lock);
    }
    return r;
}

static DWORD WINAPI WatchThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    t_background = true;
    Sleep(3000);
    std::wstring sig = Signature();
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    Prewarm();
    QueryPerformanceCounter(&b);
    size_t n; AcquireSRWLockShared(&s_lock); n = s_cache.size(); ReleaseSRWLockShared(&s_lock);
    DLOG("DISPLAY: mode lists kept in memory - %zu answers ready after %.1f ms (filled in the background)", n,
         (b.QuadPart - a.QuadPart) * 1000.0 / s_qpcFreq);
    for (;;)
    {
        Sleep(2000);
        std::wstring now = Signature();
        if (now == sig) continue;
        sig = now;
        InterlockedIncrement(&s_gen);
        InterlockedIncrement(&s_flushes); InterlockedIncrement(&s_flushesWin);
        AcquireSRWLockExclusive(&s_lock);
        s_cache.clear();
        ReleaseSRWLockExclusive(&s_lock);
        DLOG("DISPLAY: the screens changed - the kept mode lists were dropped and are filled again");
        Prewarm();
    }
}

void DisplayCacheInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    s_log = log;
    s_mode = GetPrivateProfileIntA("Fix", "CacheDisplayModes", 0, ini);
    if (s_mode != 1 && s_mode != 2) { s_mode = 0; return; }
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpcFreq = f.QuadPart ? f.QuadPart : 1;
    HMODULE u = LoadLibraryA("user32.dll");
    void* eds = u ? (void*)GetProcAddress(u, "EnumDisplaySettingsW") : NULL;
    void* edsEx = u ? (void*)GetProcAddress(u, "EnumDisplaySettingsExW") : NULL;
    void* edd = u ? (void*)GetProcAddress(u, "EnumDisplayDevicesW") : NULL;
    if (!eds || !edsEx || !edd) { DLOG("DISPLAY: user32 display functions not found - off"); s_mode = 0; return; }
    bool ok = hook(edsEx, (void*)h_EDSEx, (void**)&o_EDSEx) && hook(eds, (void*)h_EDS, (void**)&o_EDS) && hook(edd, (void*)h_EDD, (void**)&o_EDD);
    if (!ok) { DLOG("DISPLAY: hooking the display functions failed - off"); s_mode = 0; return; }
    if (s_mode == 1)
    {
        void* cds = (void*)GetProcAddress(u, "ChangeDisplaySettingsExW");
        if (!cds || !hook(cds, (void*)h_CDSEx, (void**)&o_CDSEx)) DLOG("DISPLAY: ChangeDisplaySettingsExW not hooked - a mode change is seen within 2 s instead");
    }
    DLOG("DISPLAY: %s (EnumDisplaySettingsW/ExW, EnumDisplayDevicesW hooked; [Fix] CacheDisplayModes = %d)",
         s_mode == 1 ? "mode lists kept in memory" : "display calls measured only", s_mode);
    if (s_mode == 1)
    {
        HANDLE t = CreateThread(NULL, 0, WatchThread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
}

// The DISPLAY line of the 30 s STATS block (nothing when the game made no such calls).
void DisplayCacheStatsLog()
{
    if (!s_mode) return;
    LONG m = InterlockedExchange(&s_callsModes, 0), c = InterlockedExchange(&s_callsCurrent, 0), d = InterlockedExchange(&s_callsDevices, 0);
    LONG hits = InterlockedExchange(&s_hits, 0), fl = InterlockedExchange(&s_flushesWin, 0), nk = InterlockedExchange(&s_notKept, 0);
    LONG64 in = InterlockedExchange64(&s_ticksIn, 0), lng = InterlockedExchange64(&s_ticksLongest, 0);
    if (!m && !c && !d && !fl) return;
    char extra[64] = "";
    if (nk) _snprintf_s(extra, sizeof(extra), _TRUNCATE, " | %ld not keepable", nk);
    DLOG("DISPLAY 30 s: the game asked for %ld modes, %ld current settings, %ld devices | %ld answered from memory | "
         "%.1f ms in Windows' calls (longest %.2f ms)%s%s",
         m, c, d, hits, in * 1000.0 / s_qpcFreq, lng * 1000.0 / s_qpcFreq, extra, fl ? " | screens changed, lists dropped" : "");
}
