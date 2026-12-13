// ============================================================================
//  pacing.cpp - GLIDEPATH 0.6: frame pacing helpers and the session recorder
// ----------------------------------------------------------------------------
//  Three small things that sit around the frame limiter in glidepath.cpp:
//
//  1. Timer resolution ([FrameRate] TimerResolution = 1). Windows wakes
//     sleeping threads on a timer tick, 15.6 ms by default. Games that pace
//     themselves with Sleep (and the frame limiter's own wait) are only as
//     even as that tick. This asks for 0.5 ms for the game's process, and
//     tells Windows 11 to keep honouring it when the window is in the
//     background or covered (PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
//     cleared). Since Windows 10 2004 the request only affects this process.
//
//  2. The refresh rate of the screen the game is on, for [FrameRate]
//     AutoCap = 1: a cap just under the refresh rate keeps G-Sync / FreeSync
//     in range, so frames never wait for a vertical blank. The cap is
//     refresh - refresh^2 / 3600 (60 Hz -> 59, 144 -> 138, 240 -> 224), the
//     margin NVIDIA's own Reflex cap uses. Read on the key thread every 2 s,
//     never on the present thread (EnumDisplaySettings can take milliseconds).
//
//  3. The session recorder ([Advanced] FrameTimes = 1): every frame's time
//     and whether the traversal fix was on, into
//     glidepath_sessions\<date-time>.frames next to the game, with a copy of
//     glidepath.ini as it was at launch (<date-time>.ini). Glidepath Manager
//     draws the frame-time graph from it, works out 1% / 0.1% lows and
//     compares sessions (A/B tests). The present thread only puts 8 bytes in
//     a ring; the key thread writes them out. The last 20 sessions are kept.
//
//  File format (little endian): a 32-byte header
//      char magic[4] = "GPFT"; uint32 version = 1;
//      uint64 start (FILETIME, UTC); uint32 flagsMeaning = 1; uint32 reserved[3]
//  then one 8-byte record per frame
//      float ms; uint8 flags; uint8 reserved[3]
//  flags: 1 traversal fix on, 2 the player pressed the marker key,
//         4 a frame limit was active (MaxFps or AutoCap)
//
//  4. GLIDEPATH 0.6.2: benchmark runs ([Benchmark] Key, Seconds). The key
//     starts a timed capture of the same frames into
//     glidepath_benchmarks\<date-time>.frames (same format) with the settings
//     beside it, and stops it after Seconds of play (or on the key again).
//     Glidepath Manager compares up to three runs and tunes settings from them.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <share.h>
#include <stdint.h>
#include <algorithm>

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log = NULL;
#define PLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

void PacingSetLog(PFN_Log fn) { s_log = fn; }

// ---------------------------------------------------------------- timer resolution

#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

static void RaiseTimerResolution()
{
    typedef LONG (NTAPI* PFN_NtSetTimerResolution)(ULONG, BOOLEAN, PULONG);
    typedef LONG (NTAPI* PFN_NtQueryTimerResolution)(PULONG, PULONG, PULONG);
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    auto setRes = (PFN_NtSetTimerResolution)GetProcAddress(nt, "NtSetTimerResolution");
    auto qryRes = (PFN_NtQueryTimerResolution)GetProcAddress(nt, "NtQueryTimerResolution");
    if (!setRes) { PLOG("PACING: timer resolution not available on this Windows"); return; }

    // Windows 11: keep the request in force while the window is minimized or covered
    typedef BOOL (WINAPI* PFN_SetProcessInformation)(HANDLE, int, LPVOID, DWORD);
    auto spi = (PFN_SetProcessInformation)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation");
    bool kept = false;
    if (spi)
    {
        struct { ULONG Version, ControlMask, StateMask; } pt = { 1, PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0 };
        kept = spi(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &pt, sizeof(pt)) != FALSE;
    }

    ULONG minRes = 0, maxRes = 0, cur = 0, actual = 0;
    if (qryRes) qryRes(&minRes, &maxRes, &cur);   // "maximum" resolution = the smallest interval
    ULONG want = 5000;                            // 0.5 ms in 100 ns units
    if (maxRes && want < maxRes) want = maxRes;
    LONG st = setRes(want, TRUE, &actual);
    PLOG("PACING: timer resolution %s: %.2f ms (was %.2f ms)%s", st == 0 ? "raised" : "NOT changed",
         actual / 10000.0, cur / 10000.0, kept ? ", kept while the window is in the background" : "");
}

// ---------------------------------------------------------------- refresh rate (AutoCap)

static volatile HWND s_window = NULL;
static volatile LONG s_autoFps = 0, s_refreshHz = 0;

void PacingNoteWindow(HWND w) { s_window = w; }
HWND PacingGameWindow() { return s_window; }   // readymsg.cpp
int  PacingAutoFps() { return s_autoFps; }

static void PollRefresh(bool wanted)
{
    if (!wanted) { s_autoFps = 0; return; }
    HWND w = s_window;
    HMONITOR mon = w ? MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return;
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) || dm.dmDisplayFrequency < 30) return;
    LONG hz = (LONG)dm.dmDisplayFrequency;
    if (hz == s_refreshHz && s_autoFps) return;
    LONG cap = (LONG)(hz - (double)hz * hz / 3600.0);
    if (cap < 30) cap = 30;
    s_refreshHz = hz;
    s_autoFps = cap;
    PLOG("PACING: AutoCap - the screen runs at %ld Hz, frame rate capped at %ld fps (keeps G-Sync / FreeSync in range)", hz, cap);
}

// ---------------------------------------------------------------- session recorder

struct FrameRec { float ms; uint8_t flags, r0, r1, r2; };
static const LONG RING = 1 << 16;            // ~9 minutes at 120 fps before an unwritten frame is lost
static FrameRec s_ring[RING];
static volatile LONG s_head = 0;             // frames put in (the present thread)
static LONG s_tail = 0;                      // frames written (the key thread)
static volatile LONG s_markPending = 0;
static bool s_record = false;
static FILE* s_file = NULL;
static char s_sessionBase[MAX_PATH] = "";    // ...\glidepath_sessions\20261204-153012
static char s_iniSrc[MAX_PATH] = "";         // source glidepath.ini, copied once the first frame is written
static DWORD s_lastFlush = 0;
static SRWLOCK s_fileLock = SRWLOCK_INIT;
static volatile LONG s_closed = 0;

// the 30-second window's frame times, for the LOWS line
static const LONG WIN_MAX = 120000;
static float s_win[WIN_MAX];
static volatile LONG s_winN = 0;

static SRWLOCK s_lock = SRWLOCK_INIT;   // frames can come from more than one present thread

// benchmark runs: frames from s_benchTail on go to s_bench too (written on the key thread)
static volatile LONG s_benchOn = 0;
static FILE* s_bench = NULL;
static LONG s_benchTail = 0;
static bool s_benchSkipFirst = false;    // the frame in flight at the key press began before the run
static double s_benchMs = 0;               // play time captured so far
static int s_benchLimit = 60;              // seconds, 0 = until the key again
static char s_benchDir[MAX_PATH] = "";
static char s_benchPath[MAX_PATH] = "";
static volatile LONG s_benchSavedTick = 0; // GetTickCount when the last run was saved, for the overlay
static float* s_benchFt = NULL;            // the run's frame times, for the summary line
static LONG s_benchN = 0, s_benchCap = 0;

void PacingOnFrame(double ms, bool fixOn, bool limited)
{
    AcquireSRWLockExclusive(&s_lock);
    LONG n = s_winN;
    if (n < WIN_MAX) { s_win[n] = (float)ms; s_winN = n + 1; }
    if (s_record || s_benchOn)
    {
        LONG i = s_head;
        FrameRec& r = s_ring[i & (RING - 1)];
        r.ms = (float)ms;
        r.flags = (uint8_t)((fixOn ? 1 : 0) | (InterlockedExchange(&s_markPending, 0) ? 2 : 0) | (limited ? 4 : 0));
        r.r0 = r.r1 = r.r2 = 0;
        InterlockedExchange(&s_head, i + 1);   // published once written
    }
    ReleaseSRWLockExclusive(&s_lock);
}

void PacingMark() { InterlockedExchange(&s_markPending, 1); }

// 1% and 0.1% lows of the frames since the last call (the STATS window), then starts a new window.
// A "1% low" is the frame rate at the 99th percentile frame time: only 1 frame in 100 was slower.
void PacingWindowLows(char* out, size_t n)
{
    static float tmp[WIN_MAX];
    AcquireSRWLockExclusive(&s_lock);
    LONG cnt = s_winN;
    memcpy(tmp, s_win, cnt * sizeof(float));
    s_winN = 0;
    ReleaseSRWLockExclusive(&s_lock);
    out[0] = 0;
    if (cnt >= 20)
    {
        LONG i99 = (LONG)(cnt * 0.99), i999 = (LONG)(cnt * 0.999);
        if (i99 >= cnt) i99 = cnt - 1;
        if (i999 >= cnt) i999 = cnt - 1;
        std::nth_element(tmp, tmp + i99, tmp + cnt);
        float p99 = tmp[i99];
        std::nth_element(tmp + i99, tmp + i999, tmp + cnt);
        float p999 = tmp[i999];
        _snprintf_s(out, n, _TRUNCATE, "1%% low %.1f fps (%.1f ms), 0.1%% low %.1f fps (%.1f ms) over %ld frames",
                    p99 > 0 ? 1000.0 / p99 : 0.0, p99, p999 > 0 ? 1000.0 / p999 : 0.0, p999, cnt);
    }
}

static void KeepNewest(const char* dir, int keep);
static void KeepNewestIn(const char* dir, int keep) { KeepNewest(dir, keep); }
static void KeepNewest(const char* dir, int keep)
{
    // the folder's sessions by name (= by time); the oldest go, with their .ini
    char pat[MAX_PATH];
    _snprintf_s(pat, sizeof(pat), _TRUNCATE, "%s\\*.frames", dir);
    static char names[256][64];
    int count = 0;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do { if (count < 256) strncpy_s(names[count++], sizeof(names[0]), fd.cFileName, _TRUNCATE); } while (FindNextFileA(h, &fd));
    FindClose(h);
    if (count <= keep) return;
    qsort(names, count, sizeof(names[0]), [](const void* a, const void* b) { return strcmp((const char*)a, (const char*)b); });
    for (int i = 0; i < count - keep; ++i)
    {
        char p[MAX_PATH];
        _snprintf_s(p, sizeof(p), _TRUNCATE, "%s\\%s", dir, names[i]);
        DeleteFileA(p);
        char* dot = strrchr(p, '.');
        if (dot) { strcpy_s(dot, p + sizeof(p) - dot, ".ini"); DeleteFileA(p); }
    }
}

static void BenchStop(bool atExit);
static void PacingShutdown()
{
    if (s_bench) BenchStop(true);
    if (InterlockedExchange(&s_closed, 1)) return;
    s_record = false;
    if (!TryAcquireSRWLockExclusive(&s_fileLock)) return;
    if (s_file)
    {
        LONG head = s_head;
        if (head - s_tail > RING) s_tail = head - RING;
        while (s_tail != head)
        {
            LONG from = s_tail & (RING - 1);
            LONG run = std::min(head - s_tail, RING - from);
            fwrite(&s_ring[from], sizeof(FrameRec), run, s_file);
            s_tail += run;
        }
        fflush(s_file);
        fclose(s_file);
        s_file = NULL;
    }
    ReleaseSRWLockExclusive(&s_fileLock);
}

static void OpenSession()
{
    char dir[MAX_PATH];
    _snprintf_s(dir, sizeof(dir), _TRUNCATE, "%s", s_sessionBase);
    char* slash = strrchr(dir, '\\');
    if (slash) *slash = 0;
    CreateDirectoryA(dir, NULL);
    KeepNewest(dir, 19);   // plus this one = 20

    char path[MAX_PATH];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s.frames", s_sessionBase);
    s_file = _fsopen(path, "wb", _SH_DENYWR);   // others may read it while the game runs
    if (!s_file) { s_record = false; PLOG("PACING: can't write %s - no frame-time recording this session", path); return; }
    if (s_iniSrc[0])
    {
        char iniCopy[MAX_PATH];
        _snprintf_s(iniCopy, sizeof(iniCopy), _TRUNCATE, "%s.ini", s_sessionBase);
        CopyFileA(s_iniSrc, iniCopy, FALSE);   // the settings this session started with (only once a session actually starts)
    }
    atexit(PacingShutdown);
    struct { char magic[4]; uint32_t version; uint64_t start; uint32_t flagsMeaning, r[3]; } hdr = {};
    memcpy(hdr.magic, "GPFT", 4);
    hdr.version = 1;
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    hdr.start = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    hdr.flagsMeaning = 1;
    fwrite(&hdr, sizeof(hdr), 1, s_file);
    fflush(s_file);
    PLOG("PACING: recording frame times to %s", path);
}

// At launch: the timer, and where this session's frame times go.
void PacingInit(const char* ini, const char* dir, int timerResolution, int frameTimes)
{
    if (timerResolution) RaiseTimerResolution();
    else PLOG("PACING: timer resolution left to Windows (TimerResolution = 0)");
    if (!frameTimes) { PLOG("PACING: frame-time recording off (FrameTimes = 0)"); return; }

    SYSTEMTIME st; GetLocalTime(&st);
    _snprintf_s(s_sessionBase, sizeof(s_sessionBase), _TRUNCATE, "%sglidepath_sessions\\%04d%02d%02d-%02d%02d%02d",
                dir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    strncpy_s(s_iniSrc, sizeof(s_iniSrc), ini ? ini : "", _TRUNCATE);
    s_record = true;                  // the folder, .frames and .ini copy are created on the key thread at the first frame
}

// ---------------------------------------------------------------- benchmark runs

void PacingBenchInit(const char* ini, const char* dir, int seconds)
{
    _snprintf_s(s_benchDir, sizeof(s_benchDir), _TRUNCATE, "%sglidepath_benchmarks", dir);
    if (!s_iniSrc[0]) strncpy_s(s_iniSrc, sizeof(s_iniSrc), ini ? ini : "", _TRUNCATE);
    s_benchLimit = seconds < 0 ? 60 : seconds > 3600 ? 3600 : seconds;
}

static void WriteHeader(FILE* f)
{
    struct { char magic[4]; uint32_t version; uint64_t start; uint32_t flagsMeaning, r[3]; } hdr = {};
    memcpy(hdr.magic, "GPFT", 4);
    hdr.version = 1;
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    hdr.start = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    hdr.flagsMeaning = 1;
    fwrite(&hdr, sizeof(hdr), 1, f);
}

static void KeepNewestIn(const char* dir, int keep);

// The benchmark key: starts a run, or ends the one running. 1 = started, 0 = stopped, -1 = couldn't start.
int PacingBenchToggle()
{
    if (s_bench) { BenchStop(false); return 0; }
    if (!s_benchDir[0] || s_closed) return -1;
    CreateDirectoryA(s_benchDir, NULL);
    KeepNewestIn(s_benchDir, 29);   // plus this one = 30
    SYSTEMTIME st; GetLocalTime(&st);
    char base[MAX_PATH];
    _snprintf_s(base, sizeof(base), _TRUNCATE, "%s\\%04d%02d%02d-%02d%02d%02d", s_benchDir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    _snprintf_s(s_benchPath, sizeof(s_benchPath), _TRUNCATE, "%s.frames", base);
    s_bench = _fsopen(s_benchPath, "wb", _SH_DENYWR);
    if (!s_bench) { PLOG("BENCHMARK: can't write %s", s_benchPath); return -1; }
    if (s_iniSrc[0])
    {
        char iniCopy[MAX_PATH];
        _snprintf_s(iniCopy, sizeof(iniCopy), _TRUNCATE, "%s.ini", base);
        CopyFileA(s_iniSrc, iniCopy, FALSE);
    }
    WriteHeader(s_bench);
    s_benchMs = 0;
    s_benchN = 0;
    if (!s_benchFt) { s_benchCap = 1 << 20; s_benchFt = (float*)malloc(sizeof(float) * s_benchCap); }
    s_benchTail = s_head;
    s_benchSkipFirst = true;
    InterlockedExchange(&s_benchOn, 1);
    if (s_benchLimit) PLOG("BENCHMARK: run started - %d s of play, the key again ends it early", s_benchLimit);
    else PLOG("BENCHMARK: run started - press the key again to end it");
    return 1;
}

static void BenchWrite(LONG head)
{
    if (head - s_benchTail > RING) s_benchTail = head - RING;
    while (s_benchTail != head && s_bench)
    {
        LONG i = s_benchTail & (RING - 1);
        if (s_benchSkipFirst) { s_benchSkipFirst = false; ++s_benchTail; continue; }
        fwrite(&s_ring[i], sizeof(FrameRec), 1, s_bench);
        s_benchMs += s_ring[i].ms;
        if (s_benchFt && s_benchN < s_benchCap) s_benchFt[s_benchN++] = s_ring[i].ms;
        ++s_benchTail;
        if (s_benchLimit && s_benchMs >= s_benchLimit * 1000.0) break;
    }
}

static void BenchStop(bool atExit)
{
    if (!s_bench) return;
    if (!atExit) BenchWrite(s_head);
    InterlockedExchange(&s_benchOn, 0);
    fclose(s_bench);
    s_bench = NULL;
    if (s_benchMs < 5000.0)
    {
        // a few seconds is a slip of the finger, not a run
        DeleteFileA(s_benchPath);
        char* dot = strrchr(s_benchPath, '.');
        if (dot) { strcpy_s(dot, s_benchPath + sizeof(s_benchPath) - dot, ".ini"); DeleteFileA(s_benchPath); }
        PLOG("BENCHMARK: run under 5 s - not kept");
        return;
    }
    char lows[160] = "";
    if (s_benchN >= 20)
    {
        LONG n = s_benchN, i99 = (LONG)(n * 0.99), i999 = (LONG)(n * 0.999);
        if (i999 >= n) i999 = n - 1;
        std::nth_element(s_benchFt, s_benchFt + i99, s_benchFt + n);
        float p99 = s_benchFt[i99];
        std::nth_element(s_benchFt + i99, s_benchFt + i999, s_benchFt + n);
        float p999 = s_benchFt[i999];
        _snprintf_s(lows, sizeof(lows), _TRUNCATE, " | average %.1f fps, 1%% low %.1f fps, 0.1%% low %.1f fps",
                    n * 1000.0 / s_benchMs, 1000.0 / p99, 1000.0 / p999);
    }
    PLOG("BENCHMARK: run saved - %.0f s, %ld frames%s -> %s", s_benchMs / 1000.0, s_benchN, lows, s_benchPath);
    InterlockedExchange(&s_benchSavedTick, (LONG)GetTickCount());
}

// for the overlay: running, seconds so far, the limit, and whether a run was saved in the last 6 s
void PacingBenchState(int* on, double* sec, int* limit, int* justSaved)
{
    *on = s_benchOn ? 1 : 0;
    *sec = s_benchMs / 1000.0;
    *limit = s_benchLimit;
    LONG t = s_benchSavedTick;
    *justSaved = t && (GetTickCount() - (DWORD)t) < 6000 ? 1 : 0;
}

// On the key thread, every ~30 ms: writes the frames that came in, reads the refresh rate every 2 s.
void PacingTick(bool autoCapWanted)
{
    static DWORD lastPoll = 0;
    DWORD now = GetTickCount();
    if (now - lastPoll >= 2000 || !lastPoll) { lastPoll = now; PollRefresh(autoCapWanted); }

    if (s_bench)
    {
        BenchWrite(s_head);
        if (s_benchLimit && s_benchMs >= s_benchLimit * 1000.0) BenchStop(false);
        else if (s_bench) fflush(s_bench);
    }

    if (!s_record || s_closed) return;
    LONG head = s_head;
    if (head == s_tail) return;
    AcquireSRWLockExclusive(&s_fileLock);
    if (!s_closed)
    {
        if (!s_file) OpenSession();
        if (s_file)
        {
            if (head - s_tail > RING) s_tail = head - RING;   // fell behind: the oldest are gone
            while (s_tail != head)
            {
                LONG from = s_tail & (RING - 1);
                LONG run = std::min(head - s_tail, RING - from);
                fwrite(&s_ring[from], sizeof(FrameRec), run, s_file);
                s_tail += run;
            }
            if (now - s_lastFlush >= 1000) { fflush(s_file); s_lastFlush = now; }
        }
    }
    ReleaseSRWLockExclusive(&s_fileLock);
}
