// ============================================================================
//  diagnose.cpp - GLIDEPATH 0.7.7: [Diagnostics] Diagnose - each stutter named, with its cause
// ----------------------------------------------------------------------------
//  Glidepath already times every slow frame (the HITCH lines), and its other
//  logs say what happened around it: a screen the game built (widgetlog.cpp),
//  an asset it stopped to read from disk (preload.cpp), a shader build
//  (pso timeline, GpPsoSpansIn). Reading them together by hand is how the
//  causes were found so far (S.T.A.L.K.E.R. 2, 2026-12-10: the PDA screen
//  and the backpack built on their first open). This module does that
//  reading for every hitch, while the game runs, and writes one line:
//
//    CAUSE <ms> ms at <t> ms | <kind> | <sure|likely|unknown> | <subject> | <details>[ | also: ...]
//
//  kinds:  loading   a loading screen or level load (frames of 1 s or more with an asset wait or 500+ creates)
//          asset     the game thread stopped to load an asset from disk (the package's name)
//          shader    the frame's own thread built a shader (pipeline) - the thread's name
//          shaderbg  a shader built on a background thread ended just before the frame did: the
//                    frame waited for it (Unreal's "waited for PSO creation") - likely
//          screen    the game built a screen's widgets in this frame (its class; first build or
//                    rebuilt, how many pieces) - the rest of the frame is that screen's setup
//          memory    graphics memory requests (create calls) took the frame's time
//          driver    waits in the graphics driver / Windows' graphics kernel
//          unknown   none of these - glidepath_hitches.txt (HitchRecorder) has the threads' samples
//  The Manager's "Why it stuttered" groups these lines and says what fixes each.
//
//  [Diagnostics] Diagnose = 1 also turns on what the causes are read from:
//  HitchRecorder, WidgetLog, [Preload] Learn (reads only) and ExceptionLog
//  (DiagnoseOn, read by each of those modules).
//  Only reads and writes the log: nothing in the game changes.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>

typedef void (*PFN_Log)(const char*, ...);
struct GpPsoSpan { LONGLONG t0, t1; DWORD tid; char kind; bool background; };
int GpPsoSpansIn(LONGLONG from, LONGLONG to, GpPsoSpan* out, int max);   // glidepath.cpp
LONGLONG GpQpc0();

// ---- the switch -----------------------------------------------------------------------------------------------
bool DiagnoseOn(const char* ini)
{
    static int on = -1;
    if (on < 0) on = GetPrivateProfileIntA("Diagnostics", "Diagnose", 0, ini) ? 1 : 0;
    return on != 0;
}

// ---- events from the other modules ------------------------------------------------------------------------------
enum { EV_SCREEN = 1, EV_ASSET = 2 };
struct Ev { double t0, t1; int kind; bool loading, first; char what[96]; };
static const int EVN = 4096;
static Ev s_ev[EVN];
static volatile LONG64 s_evN;
static SRWLOCK s_lock = SRWLOCK_INIT;
static PFN_Log s_log;
static double s_freq;
static bool s_on;

// how often each screen class was built this session (first build or rebuilt)
static char s_seen[512][64];
static int s_seenN[512];
static int s_nSeen;
static int SeenBefore(const char* cls)
{
    for (int i = 0; i < s_nSeen; ++i) if (!strcmp(s_seen[i], cls)) return s_seenN[i]++;
    if (s_nSeen < 512) { strcpy_s(s_seen[s_nSeen], sizeof(s_seen[0]), cls); s_seenN[s_nSeen++] = 1; }
    return 0;
}

static void Add(int kind, double t0, double t1, const char* what, bool loading, bool first)
{
    AcquireSRWLockExclusive(&s_lock);
    Ev& e = s_ev[s_evN++ % EVN];
    e.t0 = t0; e.t1 = t1; e.kind = kind; e.loading = loading; e.first = first;
    strncpy_s(e.what, sizeof(e.what), what ? what : "?", _TRUNCATE);
    ReleaseSRWLockExclusive(&s_lock);
}

// widgetlog.cpp: a widget created outside another one's build (a screen, or a piece a screen adds on its own)
void DiagScreenBuilt(double t0, double t1, const char* cls)
{
    if (!s_on || !cls || !cls[0]) return;
    AcquireSRWLockExclusive(&s_lock);
    bool first = SeenBefore(cls) == 0;
    ReleaseSRWLockExclusive(&s_lock);
    Add(EV_SCREEN, t0, t1, cls, false, first);
}
// preload.cpp: the game thread waited for an asset (package) to load
void DiagAssetWait(double t0, double t1, const wchar_t* package, bool loading)
{
    if (!s_on || !package) return;
    char n[96]; WideCharToMultiByte(CP_UTF8, 0, package, -1, n, sizeof(n), NULL, NULL);
    Add(EV_ASSET, t0, t1, n, loading, false);
}

// ---- thread names (the shader build's thread) ---------------------------------------------------------------------
typedef HRESULT (WINAPI* PFN_GTD)(HANDLE, PWSTR*);
static void ThreadName(DWORD tid, char* out, int cap)
{
    static PFN_GTD gtd = (PFN_GTD)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");
    _snprintf_s(out, cap, _TRUNCATE, "thread %lu", tid);
    HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    if (!h) return;
    PWSTR w = NULL;
    if (gtd && SUCCEEDED(gtd(h, &w)) && w)
    {
        if (w[0]) WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, NULL, NULL);
        LocalFree(w);
    }
    CloseHandle(h);
}

// ---- the reading, at each hitch -----------------------------------------------------------------------------------
struct DiagFrame
{
    double ms, endMs;          // the frame's length and its end (ms since Glidepath's start, the hitch log's clock)
    LONGLONG endQpc;
    LONG creates; double createMs, otherWaitMs;
};

void DiagOnHitch(const DiagFrame& f)
{
    if (!s_on) return;
    static volatile LONG lines;
    if (InterlockedIncrement(&lines) > 20000) return;
    double from = f.endMs - f.ms - 5.0, to = f.endMs;   // the frame, and a little before it (its input)

    // screens and assets in the frame
    struct Scr { char cls[96]; int n; double ms; bool first; } scr[24]; int nScr = 0, pieces = 0; double scrMs = 0;
    char asset[96] = ""; double assetMs = 0, assetLongest = 0; int nAsset = 0; bool loading = false;
    AcquireSRWLockShared(&s_lock);
    LONG64 last = s_evN, firstI = last > EVN ? last - EVN : 0;
    for (LONG64 i = last - 1; i >= firstI; --i)
    {
        const Ev& e = s_ev[i % EVN];
        if (e.t1 < from) { if (e.t1 < from - 10000) break; continue; }
        if (e.t0 > to) continue;
        if (e.kind == EV_ASSET)
        {
            double d = std::min(e.t1, to) - std::max(e.t0, from);
            assetMs += d; ++nAsset; if (e.loading) loading = true;
            if (d > assetLongest) { assetLongest = d; strcpy_s(asset, sizeof(asset), e.what); }
        }
        else if (e.kind == EV_SCREEN)
        {
            ++pieces; scrMs += e.t1 - e.t0;
            int k = 0;
            for (; k < nScr; ++k) if (!strcmp(scr[k].cls, e.what)) break;
            if (k == nScr && nScr < 24) { strcpy_s(scr[k].cls, sizeof(scr[k].cls), e.what); scr[k].n = 0; scr[k].ms = 0; scr[k].first = false; ++nScr; }
            if (k < nScr) { scr[k].n++; scr[k].ms += e.t1 - e.t0; if (e.first) scr[k].first = true; }
        }
    }
    ReleaseSRWLockShared(&s_lock);
    int top = -1;
    for (int k = 0; k < nScr; ++k) if (top < 0 || scr[k].ms > scr[top].ms) top = k;

    // shader builds overlapping the frame
    GpPsoSpan sp[256];
    LONGLONG qTo = f.endQpc, qFrom = f.endQpc - (LONGLONG)((f.ms + 5.0) * s_freq / 1000.0);
    int ns = GpPsoSpansIn(qFrom, qTo, sp, 256);
    double fgMs = 0; DWORD fgTid = 0; double fgLongest = 0;
    double nearGap = 1e30, nearDur = 0; DWORD nearTid = 0; int bg = 0; double bgLongest = 0;
    for (int i = 0; i < ns; ++i)
    {
        LONGLONG e = sp[i].t1 ? sp[i].t1 : qTo;
        double dur = (e - sp[i].t0) * 1000.0 / s_freq;
        double ov = (std::min(e, qTo) - std::max(sp[i].t0, qFrom)) * 1000.0 / s_freq;
        if (!sp[i].background)
        {
            fgMs += ov;
            if (ov > fgLongest) { fgLongest = ov; fgTid = sp[i].tid; }
        }
        else
        {
            ++bg; bgLongest = std::max(bgLongest, dur);
            if (sp[i].t1 && sp[i].t1 <= qTo)
            {
                double gap = (qTo - sp[i].t1) * 1000.0 / s_freq;
                if (gap < nearGap) { nearGap = gap; nearDur = dur; nearTid = sp[i].tid; }
            }
        }
    }

    // the primary cause, then the rest as "also"
    char kind[16] = "unknown", conf[8] = "unknown", subj[128] = "-", det[400] = "", also[400] = "";
    int ap = 0;
    auto Also = [&](const char* fmt, auto... a) {
        ap += _snprintf_s(also + ap, sizeof(also) - ap, _TRUNCATE, ap ? ", " : " | also: ");
        ap += _snprintf_s(also + ap, sizeof(also) - ap, _TRUNCATE, fmt, a...);
    };
    bool shaderFg = fgMs >= 0.3 * f.ms && fgMs >= 3.0;
    bool shaderBg = nearTid && nearGap <= 3.0 && nearDur >= 0.5 * f.ms;
    bool memory = f.createMs >= 5.0 && f.createMs >= 0.25 * f.ms;
    bool driver = f.otherWaitMs >= 5.0 && f.otherWaitMs >= 0.3 * f.ms;
    // 0.7.7: a screen built in this frame is the cause for sure only when building it took a real share of the frame;
    // a smaller one comes after the measured causes (a background shader build, memory, driver waits) as "likely"
    const bool screenSeen = top >= 0 && ((scrMs >= 1.0 && pieces >= 5) || scrMs >= 3.0 || pieces >= 50);   // a real screen, not one small widget
    const bool screenShare = scrMs >= 0.3 * f.ms;
    if (loading || (f.ms >= 1000.0 && (nAsset > 0 || f.creates >= 500)))
    {
        strcpy_s(kind, "loading"); strcpy_s(conf, "sure");
        strcpy_s(subj, sizeof(subj), "loading screen or level load");
        _snprintf_s(det, sizeof(det), _TRUNCATE, "%d asset loads (%.0f ms), %ld graphics memory requests", nAsset, assetMs, f.creates);
    }
    else if (assetMs >= 0.3 * f.ms && assetMs >= 3.0)
    {
        strcpy_s(kind, "asset"); strcpy_s(conf, "sure"); strcpy_s(subj, sizeof(subj), asset);
        _snprintf_s(det, sizeof(det), _TRUNCATE, "the game thread waited %.1f ms for %d asset load(s) from disk, longest %.1f ms", assetMs, nAsset, assetLongest);
    }
    else if (shaderFg)
    {
        char tn[64]; ThreadName(fgTid, tn, sizeof(tn));
        strcpy_s(kind, "shader"); strcpy_s(conf, "sure"); strcpy_s(subj, sizeof(subj), tn);
        _snprintf_s(det, sizeof(det), _TRUNCATE, "%s built shaders for %.1f ms of this frame (the driver compiled them)", tn, fgMs);
    }
    else if (screenSeen && screenShare)
    {
        strcpy_s(kind, "screen"); strcpy_s(conf, "sure"); strcpy_s(subj, sizeof(subj), scr[top].cls);
        _snprintf_s(det, sizeof(det), _TRUNCATE, "%s: %d of this class, %d pieces in all (%d classes), %.1f ms building them; the rest of the frame is setting the screen up",
                    scr[top].first ? "built for the first time" : "built again (the game throws it away when closed)", scr[top].n, pieces, nScr, scrMs);
    }
    else if (shaderBg)
    {
        char tn[64]; ThreadName(nearTid, tn, sizeof(tn));
        strcpy_s(kind, "shaderbg"); strcpy_s(conf, "likely"); strcpy_s(subj, sizeof(subj), tn);
        _snprintf_s(det, sizeof(det), _TRUNCATE, "a %.1f ms shader build on %s ended %.1f ms before the frame did - the frame waited for it", nearDur, tn, nearGap);
    }
    else if (memory)
    {
        strcpy_s(kind, "memory"); strcpy_s(conf, "sure"); strcpy_s(subj, sizeof(subj), "graphics memory requests");
        _snprintf_s(det, sizeof(det), _TRUNCATE, "%ld create calls took %.1f ms of thread time", f.creates, f.createMs);
    }
    else if (driver)
    {
        strcpy_s(kind, "driver"); strcpy_s(conf, "sure"); strcpy_s(subj, sizeof(subj), "graphics driver / Windows waits");
        _snprintf_s(det, sizeof(det), _TRUNCATE, "%.1f ms waiting in the graphics kernel", f.otherWaitMs);
    }
    else if (screenSeen)
    {
        strcpy_s(kind, "screen"); strcpy_s(conf, "likely"); strcpy_s(subj, sizeof(subj), scr[top].cls);
        _snprintf_s(det, sizeof(det), _TRUNCATE, "%s: %d of this class, %d pieces in all (%d classes), %.1f ms building them; setting the screen up is the likely rest of the frame",
                    scr[top].first ? "built for the first time" : "built again (the game throws it away when closed)", scr[top].n, pieces, nScr, scrMs);
    }
    else
    {
        _snprintf_s(det, sizeof(det), _TRUNCATE, "no screen, asset, shader or memory work explains it - see glidepath_hitches.txt at %.0f ms", f.endMs);
        if (bg) { strcpy_s(conf, "unknown"); }
    }
    if (strcmp(kind, "screen") && top >= 0) Also("screen %s (%d pieces, %.1f ms)", scr[top].cls, pieces, scrMs);
    if (strcmp(kind, "asset") && strcmp(kind, "loading") && nAsset) Also("asset waits %.1f ms (%s)", assetMs, asset);
    if (strcmp(kind, "shader") && fgMs >= 1.0) Also("shader builds on the frame's threads %.1f ms", fgMs);
    if (strcmp(kind, "shaderbg") && bg) Also("%d shader build(s) on background threads, longest %.0f ms", bg, bgLongest);
    if (strcmp(kind, "memory") && f.createMs >= 2.0) Also("memory requests %.1f ms", f.createMs);
    if (strcmp(kind, "driver") && f.otherWaitMs >= 2.0) Also("driver waits %.1f ms", f.otherWaitMs);
    s_log("CAUSE %.1f ms at %.1f ms | %s | %s | %s | %s%s", f.ms, f.endMs, kind, conf, subj, det, also);
}

void DiagnoseInit(const char* ini, PFN_Log log)
{
    if (!DiagnoseOn(ini)) return;
    s_log = log; s_on = true;
    LARGE_INTEGER q; QueryPerformanceFrequency(&q); s_freq = (double)q.QuadPart;
    log("DIAGNOSE: on - each stutter gets a CAUSE line; the hitch recorder, WidgetLog, [Preload] Learn and ExceptionLog are on with it "
        "([Diagnostics] Diagnose = 1)");
}
