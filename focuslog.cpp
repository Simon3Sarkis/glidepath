// GLIDEPATH 0.8.1: FOCUS lines (from gpudiag.cpp, 0.6.9). In Wukong runs 60-62 (2026-12-07) every recurring 16-45 ms
// gameplay stall followed the game's window losing the foreground for ~10 ms and taking it back, so a log has to say
// when that happened. One GetForegroundWindow per frame; a line only when the owner changes.
// The other window's title is never read: it can be a mail's subject or a chat's name, and players attach this log to
// public bug reports (0.6.9 to 0.8.0 wrote it). The other program's name is written only with [Diagnostics] Diagnose = 1,
// which the player switches on to learn what interrupts the game.
#include <windows.h>
#include <string.h>

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log;
static bool s_name;

void FocusLogInit(const char* ini, PFN_Log log)
{
    s_log = log;
    s_name = GetPrivateProfileIntA("Diagnostics", "Diagnose", 0, ini) != 0;
}

void FocusLogFrame(double now)
{
    static HWND last = (HWND)(intptr_t)-1;
    static double lostAt = -1;
    static int lines = 0;
    HWND fg = GetForegroundWindow();
    if (fg == last || !s_log) return;
    last = fg;
    if (lines >= 400) return;                                   // a focus-stealing loop must not flood the log
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId())
    {
        if (lostAt >= 0 && ++lines) s_log("FOCUS: at %.1f ms the game is in front again, %.1f ms after losing it", now, now - lostAt);
        lostAt = -1;
        return;
    }
    if (lostAt < 0) lostAt = now;                               // several windows can come and go before the game is back
    ++lines;
    if (!fg) { s_log("FOCUS: at %.1f ms no window is in front (Windows is switching, or the screen mode is changing)", now); return; }
    char exe[MAX_PATH] = "";
    if (pid && s_name)
    {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (h) { DWORD n = MAX_PATH; if (!QueryFullProcessImageNameA(h, 0, exe, &n)) exe[0] = 0; CloseHandle(h); }
        else strcpy_s(exe, "(an administrator's program, name not readable)");
    }
    const char* base = strrchr(exe, '\\'); base = base ? base + 1 : exe;
    s_log("FOCUS: at %.1f ms another window came to the front%s%s", now, base[0] ? ": " : "", base);
}
