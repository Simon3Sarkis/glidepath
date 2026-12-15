// readymsg.cpp on its own: a stand-in "game" window, a made-up preload, and checks of what the message may and may not do.
#include "../../readymsg.cpp"
#include <stdarg.h>
static volatile LONG st, focus = 1; static volatile double sh, se; static HWND game;
int PsoReadyProgress(double* a, double* b) { *a = sh; *b = se; return st; }
bool GpGameHasFocus() { return focus != 0; }
HWND PacingGameWindow() { return game; }
static void L(const char* f, ...) { va_list a; va_start(a, f); printf("   log: "); vprintf(f, a); printf("\n"); va_end(a); }
static int bad; static void Check(const char* n, bool ok) { printf("%s  %s\n", ok ? "ok  " : "FAIL", n); if (!ok) ++bad; }
// every change of the window in front: ours or somebody else's (the person at the PC may click around meanwhile)
static int oursTook; static void CALLBACK Front(HWINEVENTHOOK, DWORD, HWND h, LONG, LONG, DWORD, DWORD)
{ DWORD p = 0; GetWindowThreadProcessId(h, &p); char c[64] = ""; GetClassNameA(h, c, 64); bool our = p == GetCurrentProcessId(); oursTook += our; printf("      in front now: %s, class '%s'\n", our ? "OUR window" : "another program's", c); }
static HWND Msg() { return FindWindowA(CLS, NULL); }
static void Wait(int ms) { ULONGLONG e = GetTickCount64() + ms; MSG m; while (GetTickCount64() < e) { while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(10); } }
static void Shot(HWND w, const char* file)
{   // what is on the screen there, as a bitmap file
    RECT r; GetWindowRect(w, &r); int W = r.right - r.left + 60, H = r.bottom - r.top + 40;
    HDC s = GetDC(0), d = CreateCompatibleDC(s); BITMAPINFO bi = {}; bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32 };
    void* p; HBITMAP b = CreateDIBSection(d, &bi, 0, &p, 0, 0); SelectObject(d, b); BitBlt(d, 0, 0, W, H, s, r.left - 30, r.top - 20, SRCCOPY | CAPTUREBLT); GdiFlush();
    BITMAPFILEHEADER fh = { 0x4D42, (DWORD)(54 + W * H * 4), 0, 0, 54 }; FILE* f; fopen_s(&f, file, "wb"); fwrite(&fh, 14, 1, f); fwrite(&bi.bmiHeader, 40, 1, f); fwrite(p, W * H * 4, 1, f); fclose(f);
    DeleteObject(b); DeleteDC(d); ReleaseDC(0, s);
}
static HANDLE Go() { return CreateThread(0, 0, ReadyThread, 0, 0, 0); }
int main()
{
    s_log = L; s_mode = 1;
    WNDCLASSA wc = {}; wc.lpfnWndProc = DefWindowProcA; wc.lpszClassName = "readytestgame"; wc.hbrBackground = CreateSolidBrush(RGB(60, 70, 60)); RegisterClassA(&wc);
    SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, 0, Front, 0, 0, WINEVENT_OUTOFCONTEXT);
    game = CreateWindowExA(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, "readytestgame", "Glidepath test - closes by itself", WS_POPUP, 40, 40, 900, 500, 0, 0, 0, 0);
    ShowWindow(game, SW_SHOWNOACTIVATE); Wait(200);
    HANDLE t = Go(); st = 1; se = 1.4; sh = 0.6; Wait(600); Check("nothing in the first 3 s", !Msg());
    st = 2; Wait(600); Check("a warm start: never a window, thread ended", !Msg() && WaitForSingleObject(t, 0) == WAIT_OBJECT_0);
    t = Go(); st = 1; se = 5; sh = 0.62; Wait(900);
    HWND w = Msg(); Check("shown while busy", w && IsWindowVisible(w));
    Check("no window of ours came to the front", !oursTook);
    LONG ex = GetWindowLongA(w, GWL_EXSTYLE); Check("takes no clicks, no focus, stays on top", (ex & WS_EX_TRANSPARENT) && (ex & WS_EX_NOACTIVATE) && (ex & WS_EX_TOPMOST));
    RECT r, g; GetWindowRect(w, &r); GetWindowRect(game, &g); printf("      %ld x %ld at %ld,%ld\n", r.right - r.left, r.bottom - r.top, r.left, r.top);
    Check("inside the game's window, centred", r.left > g.left && r.right < g.right && r.top > g.top && abs((r.left + r.right) - (g.left + g.right)) <= 2);
    POINT c = { (r.left + r.right) / 2, (r.top + r.bottom) / 2 }; Check("the game's window is what the mouse hits there", WindowFromPoint(c) == game);
    Shot(w, "busy.bmp");
    focus = 0; Wait(600); Check("hidden while another program is in front", !IsWindowVisible(w));
    focus = 1; sh = 0.999; Wait(600); Check("back again", IsWindowVisible(w) != 0);
    sh = -1; Wait(600); Check("game compiling, amount unknown (0.8.1): still shown", IsWindowVisible(w) != 0); Shot(w, "unknown.bmp");
    sh = 0.5; Wait(600); Check("and back to a percentage", IsWindowVisible(w) != 0);
    SetWindowPos(game, 0, 200, 120, 1200, 700, SWP_NOACTIVATE | SWP_NOZORDER); Wait(600); GetWindowRect(w, &r); GetWindowRect(game, &g);
    Check("follows the game's window", abs((r.left + r.right) - (g.left + g.right)) <= 2);
    DWORD gdi0 = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS); for (int i = 0; i < 40; ++i) { sh = i / 40.0; Wait(60); } Wait(300);
    DWORD gdi1 = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS); printf("      drawing objects %lu -> %lu\n", gdi0, gdi1); Check("nothing left behind by drawing", gdi1 <= gdi0 + 2);
    st = 2; sh = 1; Wait(700); Shot(w, "ready.bmp"); Check("says ready", IsWindowVisible(w) != 0);
    Wait(9500); Check("gone for good after that", !Msg() && WaitForSingleObject(t, 0) == WAIT_OBJECT_0);
    t = Go(); st = 1; se = 9; sh = 0.3; Wait(900); bool was = Msg() != NULL; st = 3; Wait(600); Check("the preload gave up: closed, nothing promised", was && !Msg());
    t = Go(); st = 1; Wait(900); was = Msg() != NULL; DestroyWindow(game); Wait(600); Check("the game's window gone: closed", was && !Msg() && WaitForSingleObject(t, 0) == WAIT_OBJECT_0);
    Check("no window of ours ever came to the front", !oursTook);
    printf(bad ? "%d FAILED\n" : "ALL OK\n", bad); return bad;
}
