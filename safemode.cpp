// ============================================================================
//  safemode.cpp - GLIDEPATH 0.6.2: safe mode after repeated crashes
// ----------------------------------------------------------------------------
//  Every launch is noted in glidepath_safemode.txt (one section per game exe):
//  Running = 1 at start, and how it ended (the exit code from NtTerminateProcess,
//  or a GPU crash seen by CrashSeen). A launch counts as a crash when it ended
//  with an exception code (0x80000000 and up, Ctrl+C aside), with Unreal's
//  critical-error code 3, with a GPU crash, or without Glidepath seeing it end
//  at all (killed from outside, a fail-fast, a power cut).
//
//  Two crashed launches in a row -> level 1: the game starts with the optional
//  and experimental parts off (stand-in shaders, building ahead, the extra pool
//  kinds, Unreal Engine.ini and console settings, the stats panel, read-ahead,
//  input replay, the hitch recorder...); the traversal fix itself, the shader
//  recorder and the frame-time recorder stay. Two more at level 1 -> level 2:
//  Glidepath stays out of the game entirely (only passes winmm/version calls
//  on), which tells whether the crashes are Glidepath's at all.
//
//  GLIDEPATH 0.6.8: level 1 then finds the part that crashes. Once a launch with
//  everything optional off has run 2 minutes or more and closed normally, the
//  next launches turn the parts the player had on back on, one group per launch
//  (Step). A group that runs 2+ minutes and closes normally stays on (Kept); one
//  whose launch crashes is blamed (Blamed) and stays off. A launch closed sooner
//  proves nothing, so that group is tried again. When every group has had its
//  turn: none blamed -> back to normal; otherwise level 1 stays with only the
//  blamed groups off, named in Found (and FoundKeys, for the Manager's "keep it
//  off for good"). This is how Alan Wake 2's crash was found by hand
//  (ZeroedGpuWrittenTextures), done by Glidepath itself.
//
//  The user's glidepath.ini is never changed: level 1 reads a copy with the
//  overrides (glidepath_safe.ini). Safe mode ends when glidepath.ini is changed
//  (the player or the Manager did something about it) or when the Manager's
//  "Try normal again" sets Level = 0. [Advanced] SafeMode = 0 turns it off.
//
//  Runs from DllMain (kernel32 + CRT only), before the Engine.ini step.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>

static char s_state[MAX_PATH] = "";
static char s_sec[MAX_PATH] = "";
static int s_level = 0;
static volatile LONG s_exitNoted = 0;

// A launch has to run this long (and close normally) to count as "this part is fine".
static const int SAFE_MIN_SECONDS = 120;

// One setting a group turns off: its section, key, value when off, and its value when the ini doesn't
// name it (the code's own default - it decides whether the player has the part on).
struct Item { const char* sec; const char* key; const char* off; const char* def; };
// Groups are tried in this order, so a group that needs another (needs = its index) comes after it.
struct Group { const char* name; Item items[6]; int needs; bool testable; };
static const Group GROUPS[] =
{
    { "Unreal Engine settings",                           { { "UE", "Enabled", "0", "0" }, { "UE.Live", "Enabled", "0", "0" } }, -1, true },
    { "the zeroed memory pool",                           { { "Fix", "SuballocateZeroed", "0", "0" } }, -1, true },
    { "cleared GPU-written textures in the zeroed pool",  { { "Fix", "ZeroedGpuWrittenTextures", "0", "0" }, { "Fix", "FreshGpuWrittenTextures", "0", "0" } }, 1, true },
    { "screen buffers in the pool",                       { { "Fix", "SuballocateRenderTargets", "0", "0" }, { "Fix", "RenderTargetsNotZeroed", "0", "0" } }, -1, true },
    { "not-resident memory in the pool",                  { { "Fix", "SuballocateNotResident", "0", "0" }, { "Fix", "SuballocateSystemBuffers", "0", "0" } }, -1, true },
    { "GPU-written textures in the pool",                 { { "Advanced", "SuballocateGpuWrittenTextures", "0", "0" } }, -1, true },
    { "freeing memory in the background",                 { { "Fix", "DeferVirtualFree", "0", "0" } }, -1, true },
    { "the adjusted video memory report",                 { { "Fix", "AdjustVramReport", "0", "1" } }, -1, true },
    { "stand-in shaders",                                 { { "Shaders", "Async", "0", "0" }, { "Shaders", "AsyncCompute", "0", "0" } }, -1, true },
    { "building shaders ahead",                           { { "Shaders", "Ahead", "0", "0" }, { "Shaders", "AheadCompute", "0", "1" }, { "Shaders", "AheadLibrary", "0", "0" },
                                                            { "Shaders", "Scout", "0", "0" } }, -1, true },
    { "keeping the game on the cache cores",              { { "Advanced", "CacheCores", "0", "0" } }, -1, true },
    { "loading Direct3D 12 early",                        { { "Advanced", "LoadD3D12Early", "0", "1" } }, -1, true },
    { "the short frame queue",                            { { "FrameRate", "LowLatency", "0", "0" } }, -1, true },
    { "the stats panel",                                  { { "Overlay", "Overlay", "0", "0" }, { "Shaders", "PreloadMessage", "0", "0" } }, -1, true },
    { "reading game files ahead",                         { { "Prefetch", "Prefetch", "0", "0" } }, -1, true },
    { "keeping the display mode lists",                   { { "Fix", "CacheDisplayModes", "0", "0" } }, -1, true },
    { "keeping device names",                             { { "Fix", "CacheDeviceNames", "0", "0" } }, -1, true },
    { "private memory for the graphics driver",           { { "Fix", "DriverHeaps", "0", "0" } }, -1, true },
    { "environment variables for the game",               { { "Environment", "Enabled", "0", "1" } }, -1, true },
    { "ray tracing builds held together",                 { { "Fix", "BatchAccelBuilds", "0", "0" } }, -1, true },
    // tried like the others since 0.8.1: until then they stayed off untried, and a crash of theirs came back without a name.
    // (Diagnose switches the recorder and its hooks back on, whatever their own settings say)
    { "the troubleshooting tools",                                       { { "Diagnostics", "Diagnose", "0", "0" }, { "Diagnostics", "HitchRecorder", "0", "0" }, { "Input", "Mode", "off", "off" },
                                                            { "Advanced", "DebugLayer", "0", "0" }, { "Advanced", "FakeVramMB", "0", "0" } }, -1, true },
    // 0.7.7: the game-code fixes added since (after the old ones, so a saved Step / Kept / Blamed keeps its meaning; the
    // masks are 32-bit ints: 31 groups at most). KeepExtraDevices is left out on purpose: it is a crash fix (Stalker 2).
    { "Witcher 3 parallel proximity work",                { { "Witcher3", "ParallelProximity", "0", "0" } }, -1, true },
    { "the faster garbage clean-up",                      { { "Fix", "GcIncrementalPurge", "0", "0" }, { "Mono", "GCParams", "", "" }, { "Mono", "JitRecord", "0", "0" } }, -1, true },
    { "fast area checks",                                 { { "Fix", "AreaSweepFast", "0", "0" }, { "Fix", "SkyLightNoWait", "0", "0" }, { "Fix", "SkyRecaptureOnChange", "0", "0" },
                                                            { "Fix", "ReflectionUploadsPerFrame", "0", "0" } }, -1, true },
    { "keeping memory size answers",                      { { "Fix", "CacheAllocationInfo", "0", "0" } }, -1, true },
    { "level streaming in time slices",                   { { "Streaming", "TimeSliceBlockingLevels", "0", "0" }, { "Streaming", "TimeSliceBeforeMatchStart", "0", "0" } }, -1, true },
    { "ray tracing without waits",                        { { "Shaders", "RayTracingNoWait", "0", "0" }, { "Shaders", "RayTracingAhead", "0", "0" },
                                                            { "Shaders", "RayTracingBuildPriority", "0", "0" }, { "Shaders", "RayTracingKeepPipeline", "0", "0" } }, -1, true },
    { "loading game files ahead",                         { { "Preload", "Preload", "0", "0" }, { "Preload", "Learn", "0", "0" }, { "Preload", "Keep", "0", "0" } }, -1, true },
    { "screens kept or built ahead",                      { { "Fix", "KeepWidgets", "", "" }, { "Fix", "PrebuildWidgets", "", "" } }, -1, true },
    { "shader preloading",                                { { "Shaders", "Preload", "0", "1" }, { "Shaders", "RayTracing", "0", "1" }, { "Shaders", "AsyncBackground", "0", "0" } }, -1, true },
    { "shortcuts around an upscaler mod",                 { { "Fix", "DirectStreamViews", "0", "0" }, { "Fix", "DlssSpares", "0", "0" } }, -1, true },
};
static_assert(sizeof(GROUPS) / sizeof(GROUPS[0]) <= 31, "Kept / Blamed are 32-bit int masks");
static const int NGROUPS = (int)(sizeof(GROUPS) / sizeof(GROUPS[0]));
static const int STEP_DONE = 99;

static uint64_t FileStamp(const char* path)
{
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fa)) return 0;
    return ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
}

static uint64_t NowStamp()
{
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

static int GetI(const char* key, int def) { return GetPrivateProfileIntA(s_sec, key, def, s_state); }
static uint64_t GetX(const char* key)
{
    char t[32] = "";
    GetPrivateProfileStringA(s_sec, key, "0", t, sizeof(t), s_state);
    return _strtoui64(t, NULL, 16);
}
static void SetI(const char* key, long long v)
{
    char b[32]; _snprintf_s(b, sizeof(b), _TRUNCATE, "%lld", v);
    WritePrivateProfileStringA(s_sec, key, b, s_state);
}
static void SetX(const char* key, uint64_t v)
{
    char b[32]; _snprintf_s(b, sizeof(b), _TRUNCATE, "%llX", (unsigned long long)v);
    WritePrivateProfileStringA(s_sec, key, b, s_state);
}
static void SetS(const char* key, const char* v) { WritePrivateProfileStringA(s_sec, key, v, s_state); }

static bool IsCrashCode(DWORD code)
{
    if (code == 0xC000013A) return false;   // STATUS_CONTROL_C_EXIT: closed from its console
    return code >= 0x80000000u || code == 3;   // exceptions; Unreal's exit after a critical error
}

static bool StillRunning(DWORD pid)
{
    if (!pid || pid == GetCurrentProcessId()) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD code = 0;
    bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    // the same game? (a pid is reused)
    char a[MAX_PATH] = "", b[MAX_PATH] = "";
    DWORD n = MAX_PATH;
    if (alive && QueryFullProcessImageNameA(h, 0, a, &n) && GetModuleFileNameA(NULL, b, MAX_PATH))
        alive = _stricmp(a, b) == 0;
    CloseHandle(h);
    return alive;
}

// Does the player's glidepath.ini have this group on? (any of its settings not at its "off" value)
static bool GroupOn(int g, const char* ini)
{
    for (const Item& it : GROUPS[g].items)
    {
        if (!it.sec) break;
        char v[64] = "";
        GetPrivateProfileStringA(it.sec, it.key, it.def, v, sizeof(v), ini);
        char* p = v; while (*p == ' ' || *p == '\t') ++p;
        char* e = p + strlen(p); while (e > p && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        if (_stricmp(p, it.off) != 0) return true;
    }
    return false;
}

// The next group to try after 'from': on in the player's ini, testable, not decided yet, and the group it
// needs (if any) kept. STEP_DONE when there is none.
static int NextStep(int from, int kept, int blamed, const char* ini)
{
    for (int g = from + 1; g < NGROUPS; ++g)
    {
        if (!GROUPS[g].testable || (kept >> g & 1) || (blamed >> g & 1) || !GroupOn(g, ini)) continue;
        if (GROUPS[g].needs >= 0 && !(kept >> GROUPS[g].needs & 1)) continue;   // stays off with the one it needs
        return g;
    }
    return STEP_DONE;
}

static int CountTestable(const char* ini)
{
    int n = 0;
    for (int g = 0; g < NGROUPS; ++g) if (GROUPS[g].testable && GroupOn(g, ini)) ++n;
    return n;
}

static void ClearSearch()
{
    SetS("Step", NULL); SetS("Kept", NULL); SetS("Blamed", NULL);
    SetS("Testing", NULL); SetS("Found", NULL); SetS("FoundKeys", NULL);
}

// Returns the level for this launch (0 normal, 1 safe, 2 out of the way). effIni gets the ini to
// read: the user's, or the safe copy. summary: a line for the log.
int SafeModeStart(const char* dir, const char* ini, char* effIni, size_t effN, char* summary, size_t sumN)
{
    strncpy_s(effIni, effN, ini, _TRUNCATE);
    summary[0] = 0;
    if (!GetPrivateProfileIntA("Advanced", "SafeMode", 1, ini))
    { _snprintf_s(summary, sumN, _TRUNCATE, "safe mode: off ([Advanced] SafeMode = 0)"); return 0; }

    _snprintf_s(s_state, sizeof(s_state), _TRUNCATE, "%sglidepath_safemode.txt", dir);
    {
        char exe[MAX_PATH] = "";
        GetModuleFileNameA(NULL, exe, MAX_PATH);
        const char* name = strrchr(exe, '\\') ? strrchr(exe, '\\') + 1 : exe;
        strncpy_s(s_sec, sizeof(s_sec), name, _TRUNCATE);
    }

    int level = GetI("Level", 0), crashes = GetI("Crashes", 0);
    if (level < 0 || level > 2) level = 0;
    int step = GetI("Step", -1), kept = GetI("Kept", 0), blamed = GetI("Blamed", 0);
    if (step != STEP_DONE && (step < -1 || step >= NGROUPS)) step = -1;
    char reason[160] = "";
    uint64_t stamp = GetX("IniStamp"), now = FileStamp(ini);
    const char* note = "";
    char progress[200] = "";
    if (level > 0 && stamp && now && stamp != now)
    {
        level = 0; crashes = 0;
        note = " | glidepath.ini changed since safe mode began: normal again";
    }

    // how the last launch ended
    char last[160] = "";
    if (GetI("Running", 0) && !StillRunning((DWORD)GetI("Pid", 0)))
    {
        bool gpu = GetI("GpuCrash", 0) != 0, seen = GetI("HadExit", 0) != 0;
        char codeTxt[32] = "";
        GetPrivateProfileStringA(s_sec, "ExitCode", "0", codeTxt, sizeof(codeTxt), s_state);
        DWORD code = (DWORD)strtoul(codeTxt, NULL, 16);
        bool crash = gpu || !seen || IsCrashCode(code);
        // how long it ran (0.6.8; a launch noted by an older build has no times and counts as long enough)
        uint64_t t0 = GetX("Started"), t1 = GetX("Ended");
        int secs = t0 && t1 && t1 > t0 ? (int)((t1 - t0) / 10000000ull) : -1;
        bool longEnough = secs < 0 || secs >= SAFE_MIN_SECONDS;
        if (gpu) _snprintf_s(last, sizeof(last), _TRUNCATE, "a GPU crash");
        else if (!seen) _snprintf_s(last, sizeof(last), _TRUNCATE, "ended without closing (killed, or a crash Windows ended at once)");
        else if (crash) _snprintf_s(last, sizeof(last), _TRUNCATE, "a crash (exit code 0x%08lX)", code);
        else if (secs >= 0) _snprintf_s(last, sizeof(last), _TRUNCATE, "closed normally after %d:%02d", secs / 60, secs % 60);
        else _snprintf_s(last, sizeof(last), _TRUNCATE, "closed normally");
        crashes = crash ? crashes + 1 : 0;
        if (crash) { SetS("LastCrash", last); }

        // level 1: what that launch says about the part it had back on
        if (level == 1 && step >= 0 && step < NGROUPS)
        {
            if (crash)
            {
                blamed |= 1 << step; crashes = 0;   // a crash with one part back on blames that part, not Glidepath as a whole
                _snprintf_s(progress, sizeof(progress), _TRUNCATE, " | it crashed with %s back on: that stays off", GROUPS[step].name);
                step = NextStep(step, kept, blamed, ini);
            }
            else if (longEnough)
            {
                kept |= 1 << step;
                _snprintf_s(progress, sizeof(progress), _TRUNCATE, " | %s ran fine: it stays on", GROUPS[step].name);
                step = NextStep(step, kept, blamed, ini);
            }
            else
                _snprintf_s(progress, sizeof(progress), _TRUNCATE, " | closed before 2 minutes, so %s is tried again", GROUPS[step].name);
        }
        else if (level == 1 && step == -1 && !crash)
        {
            if (longEnough) step = NextStep(-1, kept, blamed, ini);
            else _snprintf_s(progress, sizeof(progress), _TRUNCATE, " | closed before 2 minutes, so everything optional stays off once more");
        }

        if (crashes >= 2 && level < 2)
        {
            ++level;
            crashes = 0;
            step = -1; kept = 0; blamed = 0;
            _snprintf_s(reason, sizeof(reason), _TRUNCATE, "%s", last);
            SetS("Reason", reason);
            SYSTEMTIME st; GetLocalTime(&st);
            char since[32];
            _snprintf_s(since, sizeof(since), _TRUNCATE, "%04d-%02d-%02d %02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
            SetS("Since", since);
            SetX("IniStamp", now);
        }
    }

    // every part had its turn and none crashed: the earlier crashes didn't come back - normal again
    if (level == 1 && step == STEP_DONE && blamed == 0)
    {
        level = 0; crashes = 0;
        note = " | safe mode turned every part back on one at a time and the crash didn't come back: normal again";
    }

    s_level = level;
    SetI("Level", level);
    SetI("Crashes", crashes);
    SetI("Running", level < 2 ? 1 : 0);   // out of the way: no hooks to see the end, so not counted
    SetI("Pid", GetCurrentProcessId());
    SetI("HadExit", 0); SetS("ExitCode", "0"); SetI("GpuCrash", 0);
    SetX("Started", NowStamp()); SetS("Ended", NULL);
    if (level == 0) { SetS("Reason", NULL); SetS("Since", NULL); SetS("IniStamp", NULL); ClearSearch(); }
    else if (level == 2) ClearSearch();
    else
    {
        SetI("Step", step); SetI("Kept", kept); SetI("Blamed", blamed);
        SetS("Testing", step >= 0 && step < NGROUPS ? GROUPS[step].name : NULL);
        // the blamed parts: names for people, keys for the Manager
        char found[512] = "", keys[512] = "";
        for (int g = 0; g < NGROUPS; ++g)
        {
            if (!(blamed >> g & 1)) continue;
            if (found[0]) strncat_s(found, sizeof(found), ", ", _TRUNCATE);
            strncat_s(found, sizeof(found), GROUPS[g].name, _TRUNCATE);
            for (const Item& it : GROUPS[g].items)
            {
                if (!it.sec) break;
                char kv[96]; _snprintf_s(kv, sizeof(kv), _TRUNCATE, "%s%s:%s=%s", keys[0] ? ";" : "", it.sec, it.key, it.off);
                strncat_s(keys, sizeof(keys), kv, _TRUNCATE);
            }
        }
        SetS("Found", found[0] ? found : NULL);
        SetS("FoundKeys", keys[0] ? keys : NULL);
    }

    if (level >= 1)
    {
        // the safe copy: the user's settings with every part off that isn't kept or being tried
        char safe[MAX_PATH];
        _snprintf_s(safe, sizeof(safe), _TRUNCATE, "%sglidepath_safe.ini", dir);
        if (CopyFileA(ini, safe, FALSE))
        {
            SetFileAttributesA(safe, FILE_ATTRIBUTE_NORMAL);
            for (int g = 0; g < NGROUPS; ++g)
            {
                if (GROUPS[g].testable && ((kept >> g & 1) || g == step)) continue;
                for (const Item& it : GROUPS[g].items)
                {
                    if (!it.sec) break;
                    WritePrivateProfileStringA(it.sec, it.key, it.off, safe);
                }
                if (g == 0)
                {
                    WritePrivateProfileStringA("UE", "RemoveBlock", "1", safe);   // Glidepath's lines come out of the game's Engine.ini
                    WritePrivateProfileStringA("UE.Console", NULL, NULL, safe);
                    WritePrivateProfileStringA("UE.Commands", NULL, NULL, safe);
                }
            }
            strncpy_s(effIni, effN, safe, _TRUNCATE);
        }
        else level = s_level = 2;   // no copy, no safe settings: stay out of the way
    }

    GetPrivateProfileStringA(s_sec, "Reason", "", reason, sizeof(reason), s_state);
    if (level == 0)
        _snprintf_s(summary, sumN, _TRUNCATE, "safe mode: normal (last launch: %s; %d crash%s in a row)%s",
                    last[0] ? last : "first one noted", crashes, crashes == 1 ? "" : "es", note);
    else if (level == 1 && step == -1)
        _snprintf_s(summary, sumN, _TRUNCATE, "SAFE MODE: the game crashed twice in a row (%s) - this launch reads glidepath_safe.ini with "
                    "every optional part off. After a launch of 2 minutes or more without a crash, they come back one launch at a time "
                    "to find the one that crashes.%s", reason, progress);
    else if (level == 1 && step != STEP_DONE)
    {
        int decided = 0;
        for (int g = 0; g < NGROUPS; ++g) if ((kept | blamed) >> g & 1) ++decided;
        _snprintf_s(summary, sumN, _TRUNCATE, "SAFE MODE: finding the part that crashes the game - this launch turns %s back on "
                    "(%d of %d checked). Play 2 minutes or more, then close the game normally.%s",
                    GROUPS[step].name, decided, CountTestable(ini), progress);
    }
    else if (level == 1)
    {
        char found[512] = "";
        GetPrivateProfileStringA(s_sec, "Found", "", found, sizeof(found), s_state);
        _snprintf_s(summary, sumN, _TRUNCATE, "SAFE MODE: found it - %s crashed the game. It stays off for this game "
                    "(glidepath_safe.ini); everything else is back on.%s", found, progress);
    }
    else
        _snprintf_s(summary, sumN, _TRUNCATE, "SAFE MODE: still crashing in safe mode (%s) - Glidepath stays out of this game "
                    "until glidepath.ini changes or the Manager turns it back on.", reason);
    return level;
}

// The process is ending (NtTerminateProcess on itself): its exit code, once.
void SafeModeNoteExit(DWORD code)
{
    if (!s_state[0] || s_level >= 2 || InterlockedExchange(&s_exitNoted, 1)) return;
    char hex[16]; _snprintf_s(hex, sizeof(hex), _TRUNCATE, "%lX", code);
    SetS("ExitCode", hex);   // hex: an exception code doesn't fit GetPrivateProfileInt
    SetX("Ended", NowStamp());
    SetI("HadExit", 1);
}

// A GPU crash (device removed / hung / reset).
void SafeModeNoteGpuCrash()
{
    if (!s_state[0] || s_level >= 2) return;
    SetI("GpuCrash", 1);
}

// GLIDEPATH 0.7.7: the exit watch (NtTerminateProcess hook) couldn't go in, so how this launch ends can't be seen:
// leave it out of the count instead of calling every normal exit a crash.
void SafeModeNoExitWatch()
{
    if (!s_state[0] || !s_sec[0]) return;
    SetI("Running", 0);
}
