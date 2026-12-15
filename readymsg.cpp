// ============================================================================
//  readymsg.cpp - "Preparing shaders 62%" / "Ready to play" ([Shaders] PreloadMessage, 0.7.8)
// ----------------------------------------------------------------------------
//  With every cache empty (a new graphics driver) the shader preload takes about
//  a minute; RE4 played without one stutter for a user who waited in the main
//  menu until the processor calmed down (2026-12-13). This says when that is.
//
//  Nothing of it touches the game's picture: the in-game panel (overlay.cpp)
//  draws on the game's own queue, next to frame generation and other overlays;
//  this is a small window of its own over the game's, on a thread of its own,
//  that takes no clicks and no focus. It only reads two counters of the preload.
//  It appears when the preload is still busy after 3 s (a warm start takes 1-2 s:
//  nothing is shown), hides while another program is in front, and is gone for
//  good a few seconds after "Ready to play". An exclusive fullscreen picture
//  covers it; borderless and windowed ones don't.
//
//  Off by default. 1 = on, 2 = also while another program is in front (tests).
//  0.8.1: with [Shaders] PreloadMessageGame = 1 also while the game compiles its own pipelines (its menu precompile,
//  Witchfire): "Preparing shaders..." without a percentage, since how many are left isn't known.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

typedef void (*PFN_Log)(const char*, ...);
int  PsoReadyProgress(double* share, double* secs);     // pso.cpp: 0 not started, 1 busy, 2 done, 3 stopped (0.8.0: with
                                                        // AheadDuringCompile also the compute build-ahead and the game's compile screen)
bool GpGameHasFocus();                                  // glidepath.cpp
HWND PacingGameWindow();                                // pacing.cpp: the window the game presents to

static PFN_Log s_log;
#define RLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)
static int s_mode = 0;
static const char CLS[] = "GlidepathReadyMessage";
static const double SHOW_AFTER_S = 3.0;
static const ULONGLONG READY_MS = 8000;

// the message as a picture with transparency (bar: 0-1, below 0 = none); false = keep the last one
static bool Paint(HWND w, const char* text, double bar, const RECT& game)
{
    int gh = game.bottom - game.top, gw = game.right - game.left;
    int px = gh * 22 / 1440; if (px < 14) px = 14; if (px > 48) px = 48;
    HDC scr = GetDC(NULL);
    if (!scr) return false;
    HDC dc = CreateCompatibleDC(scr);
    HFONT font = CreateFontA(-px, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, "Segoe UI");
    bool ok = false;
    if (dc && font)
    {
        HGDIOBJ of = SelectObject(dc, font);
        SIZE ts = {}, wide = {};
        GetTextExtentPoint32A(dc, text, (int)strlen(text), &ts);
        GetTextExtentPoint32A(dc, "Preparing shaders 00%", 21, &wide);   // one width for all, so it doesn't move about
        int pad = px * 3 / 4, barH = px / 6 < 3 ? 3 : px / 6;
        int W = (wide.cx > ts.cx ? wide.cx : ts.cx) + 2 * pad, H = pad + ts.cy + pad / 2 + barH + pad;
        BITMAPINFO bi = {}; bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
        DWORD* p = NULL;
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&p, NULL, 0);
        if (bmp && p)
        {
            HGDIOBJ ob = SelectObject(dc, bmp);
            memset(p, 0, (size_t)W * H * 4);
            SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255));
            TextOutA(dc, (W - ts.cx) / 2, pad, text, (int)strlen(text));
            GdiFlush();
            int by = pad + ts.cy + pad / 2, bx1 = pad + (int)((W - 2 * pad) * (bar < 0 ? 0 : bar > 1 ? 1 : bar));
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x)
                {
                    DWORD& d = p[(size_t)y * W + x];
                    int cov = (d >> 8) & 0xFF;                      // the text's coverage
                    int r = 10, g = 11, b = 13, a = 200;            // the plate
                    if (y >= by && y < by + barH && x >= pad && x < W - pad && bar >= 0)
                    { bool full = x < bx1; r = full ? 120 : 60; g = full ? 200 : 63; b = full ? 140 : 70; a = 230; }
                    r += (238 - r) * cov / 255; g += (240 - g) * cov / 255; b += (242 - b) * cov / 255; a += (255 - a) * cov / 255;
                    d = ((DWORD)a << 24) | ((DWORD)(r * a / 255) << 16) | ((DWORD)(g * a / 255) << 8) | (DWORD)(b * a / 255);
                }
            POINT at = { game.left + (gw - W) / 2, game.top + gh / 24 }, from = { 0, 0 };
            SIZE sz = { W, H };
            BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
            ok = UpdateLayeredWindow(w, scr, &at, &sz, dc, &from, 0, &bf, ULW_ALPHA) != FALSE;
            SelectObject(dc, ob);
        }
        if (bmp) DeleteObject(bmp);
        SelectObject(dc, of);
    }
    if (font) DeleteObject(font);
    if (dc) DeleteDC(dc);
    ReleaseDC(NULL, scr);
    return ok;
}

static void Run()
{
    // physical pixels, whatever the game told Windows about scaling
    typedef HANDLE (WINAPI* PFN_Dpi)(HANDLE);
    auto dpi = (PFN_Dpi)GetProcAddress(GetModuleHandleA("user32.dll"), "SetThreadDpiAwarenessContext");
    if (dpi) dpi((HANDLE)-4);   // per monitor, v2

    double share = 0, secs = 0;
    for (int i = 0; ; ++i)
    {
        Sleep(250);
        if (i > 1200) { RLOG("READY MESSAGE: not shown - no shader work in 5 minutes"); return; }   // there is nothing to say
        int st = PsoReadyProgress(&share, &secs);
        if (st >= 2) { RLOG("READY MESSAGE: not shown - the shader work %s %.1f s after it began", st == 2 ? "was done" : "stopped", secs); return; }   // a warm start
        if (st == 1 && secs >= SHOW_AFTER_S && PacingGameWindow()) break;
    }
    HINSTANCE me = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)&Run, (HMODULE*)&me);
    WNDCLASSA wc = {}; wc.lpfnWndProc = DefWindowProcA; wc.hInstance = me; wc.lpszClassName = CLS;
    RegisterClassA(&wc);
    HWND w = CreateWindowExA(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, CLS, "", WS_POPUP,
                             0, 0, 1, 1, NULL, NULL, me, NULL);
    if (!w) { RLOG("READY MESSAGE: no window (error %lu) - not shown", GetLastError()); UnregisterClassA(CLS, me); return; }
    RLOG("READY MESSAGE: the shader work is still busy after %.0f s - showing how far it is", secs);
    bool shown = false; int lastPct = -1, lastState = 0; RECT last = {}; ULONGLONG readyFor = 0, tick = GetTickCount64();
    for (;;)
    {
        MsgWaitForMultipleObjects(0, NULL, FALSE, 250, QS_ALLINPUT);
        MSG m; while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
        ULONGLONG now = GetTickCount64(), passed = now - tick; tick = now;
        int st = PsoReadyProgress(&share, &secs);
        if (st == 3) break;                              // the preload gave up: say nothing that isn't so
        HWND game = PacingGameWindow(); RECT r = {};
        if (!IsWindow(game)) break;
        bool want = !IsIconic(game) && (s_mode == 2 || GpGameHasFocus()) && GetWindowRect(game, &r) && r.bottom > r.top;
        if (want)
        {
            int pct = st == 2 ? 100 : share < 0 ? -1 : (int)(share * 100.0);   // -1: how much is left isn't known (0.8.1)
            if (st != 2 && pct > 99) pct = 99;
            if (pct != lastPct || st != lastState || memcmp(&r, &last, sizeof(r)))
            {
                char t[64];
                if (st == 2 && lastState != 2) RLOG("READY MESSAGE: \"Ready to play\" %.0f s after the shader work began", secs);
                if (st == 2) strcpy_s(t, "Ready to play");
                else if (pct < 0) strcpy_s(t, "Preparing shaders...");
                else _snprintf_s(t, sizeof(t), _TRUNCATE, "Preparing shaders %d%%", pct);
                if (!Paint(w, t, st == 2 ? 1.0 : share, r)) { RLOG("READY MESSAGE: couldn't be drawn (error %lu)", GetLastError()); break; }
                lastPct = pct; lastState = st; last = r;
            }
            if (st == 2) { readyFor += shown ? passed : 0; if (readyFor >= READY_MS) break; }
        }
        if (want != shown)
        {
            SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING | (want ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
            shown = want;
        }
    }
    DestroyWindow(w);
    UnregisterClassA(CLS, me);
    RLOG("READY MESSAGE: closed (%s)", lastState == 2 ? "said \"Ready to play\"" : "before the preload was done");
}

static DWORD WINAPI ReadyThread(LPVOID)
{
    SetThreadDescription(GetCurrentThread(), L"Glidepath ready message");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    __try { Run(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { RLOG("READY MESSAGE: failed (0x%08lX) - the game and the preload go on without it", GetExceptionCode()); }
    return 0;
}

void ReadyMsgInit(const char* ini, PFN_Log log)
{
    s_log = log;
    s_mode = GetPrivateProfileIntA("Shaders", "PreloadMessage", 0, ini);
    if (s_mode < 1 || s_mode > 2) { s_mode = 0; return; }
    if (!GetPrivateProfileIntA("Shaders", "Preload", 1, ini)) return;
    HANDLE t = CreateThread(NULL, 0, ReadyThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}
