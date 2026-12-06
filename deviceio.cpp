// ============================================================================
//  deviceio.cpp - GLIDEPATH 0.6.8: [Fix] CacheDeviceNames, [Diagnostics] SlowCalls
// ----------------------------------------------------------------------------
//  One hook on DeviceIoControl, two uses.
//
//  [Fix] CacheDeviceNames = 1
//  In Black Myth: Wukong the game thread stalls for 80-170 ms whenever the game
//  refreshes its device list: the Steam overlay, called on the game thread, asks
//  every HID device (controllers, keyboards, mice, headsets...) for its product
//  name, and each device answers over USB or Bluetooth in 1-9 ms. A device's
//  name strings don't change while it is plugged in, and Windows gives every
//  plugged-in device a device object name of its own (\Device\000000bd) that
//  isn't used again before the next boot, so the answers are kept per device
//  object: IOCTL_HID_GET_MANUFACTURER_STRING, _PRODUCT_STRING and
//  _SERIAL_NUMBER_STRING are answered from memory after the first time.
//  A request that failed is asked again after 30 s.
//
//  [Diagnostics] SlowCalls = 1
//  Every DeviceIoControl is timed, the slow ones (SlowCallsUs, 1 ms by default)
//  are logged with the request code, the device, the thread and who called, and
//  each 30 s STATS block gets an IOCTL line with the totals per request code.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <intrin.h>
#include <string>
#include <unordered_map>
#include <vector>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
static PFN_Log s_log = NULL;
#define SLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

typedef BOOL (WINAPI* PFN_DIOC)(HANDLE, DWORD, LPVOID, DWORD, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
static PFN_DIOC o_DIOC = NULL;
static bool s_on = false;        // SlowCalls
static bool s_names = false;     // CacheDeviceNames
static double s_minMs = 1.0;   // [Diagnostics] SlowCallsUs (microseconds, default 1000)
static LONGLONG s_freq = 1;
static thread_local int t_in = 0;

struct CodeAcc { DWORD code; volatile LONG calls; volatile LONG64 ticks, longest; };
static CodeAcc s_codes[32];           // request codes seen (first come, first kept)
static volatile LONG s_nCodes = 0, s_other = 0, s_lines = 0;
static SRWLOCK s_lock = SRWLOCK_INIT;

static CodeAcc* Acc(DWORD code)
{
    LONG n = s_nCodes;
    for (LONG i = 0; i < n; ++i) if (s_codes[i].code == code) return &s_codes[i];
    AcquireSRWLockExclusive(&s_lock);
    CodeAcc* a = NULL;
    for (LONG i = 0; i < s_nCodes && !a; ++i) if (s_codes[i].code == code) a = &s_codes[i];
    if (!a && s_nCodes < 32) { a = &s_codes[s_nCodes]; a->code = code; InterlockedIncrement(&s_nCodes); }
    ReleaseSRWLockExclusive(&s_lock);
    return a;
}

// "\Device\Harddisk0\DR0" and the like, for the log line
static void DeviceName(HANDLE h, char* out, size_t n)
{
    strncpy_s(out, n, "?", _TRUNCATE);
    typedef LONG (NTAPI* PFN_NQO)(HANDLE, int, PVOID, ULONG, PULONG);
    static PFN_NQO nqo = (PFN_NQO)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryObject");
    BYTE buf[1024]; ULONG got = 0;
    if (!nqo || nqo(h, 1 /*ObjectNameInformation*/, buf, sizeof(buf) - 2, &got) < 0) return;
    struct UStr { USHORT Length, MaximumLength; PWSTR Buffer; }* u = (UStr*)buf;
    if (!u->Buffer || !u->Length) return;
    int len = WideCharToMultiByte(CP_UTF8, 0, u->Buffer, u->Length / 2, out, (int)n - 1, NULL, NULL);
    out[len > 0 ? len : 0] = 0;
    if (!out[0]) strncpy_s(out, n, "?", _TRUNCATE);
}

// Who called: the first two return addresses that aren't Windows' own forwarding (kernel32 / kernelbase) or Glidepath.
static void Caller(char* out, size_t n)
{
    out[0] = 0;
    void* frames[12]; USHORT got = RtlCaptureStackBackTrace(1, 12, frames, NULL);
    static HMODULE k32 = GetModuleHandleA("kernel32.dll"), kb = GetModuleHandleA("kernelbase.dll"), self = NULL;
    if (!self) GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)&Caller, &self);
    int shown = 0; size_t w = 0;
    for (USHORT i = 0; i < got && shown < 2; ++i)
    {
        HMODULE m = NULL; char path[MAX_PATH] = "";
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)frames[i], &m) || !m) continue;
        if (m == k32 || m == kb || m == self || !GetModuleFileNameA(m, path, MAX_PATH)) continue;
        const char* name = strrchr(path, '\\');
        int k = _snprintf_s(out + w, n - w, _TRUNCATE, "%s%s+0x%llX", shown ? " < " : "", name ? name + 1 : path, (unsigned long long)((BYTE*)frames[i] - (BYTE*)m));
        if (k > 0) w += k;
        ++shown;
    }
    if (!shown) strncpy_s(out, n, "?", _TRUNCATE);
}

// ---- [Fix] CacheDeviceNames
static bool NameRequest(DWORD code)
{
    return code == 0x000B01BA /*IOCTL_HID_GET_MANUFACTURER_STRING*/ || code == 0x000B01BE /*..._PRODUCT_STRING*/ ||
           code == 0x000B01C2 /*..._SERIAL_NUMBER_STRING*/;
}
struct NameEntry { BOOL ret; DWORD err, got; ULONGLONG at; std::vector<BYTE> data; };
static std::unordered_map<std::wstring, NameEntry>& s_nameCache = *new std::unordered_map<std::wstring, NameEntry>;
static SRWLOCK s_nameLock = SRWLOCK_INIT;
static volatile LONG s_nameCalls = 0, s_nameHits = 0;
static volatile LONG64 s_nameTicks = 0;

// The device object's name + request + buffer size; empty when the handle has no name (then nothing is kept).
static std::wstring NameKey(HANDLE h, DWORD code, DWORD outN)
{
    typedef LONG (NTAPI* PFN_NQO)(HANDLE, int, PVOID, ULONG, PULONG);
    static PFN_NQO nqo = (PFN_NQO)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryObject");
    BYTE buf[1024]; ULONG got = 0;
    if (!nqo || nqo(h, 1 /*ObjectNameInformation*/, buf, sizeof(buf) - 2, &got) < 0) return std::wstring();
    struct UStr { USHORT Length, MaximumLength; PWSTR Buffer; }* u = (UStr*)buf;
    if (!u->Buffer || !u->Length) return std::wstring();
    wchar_t tail[40];
    _snwprintf_s(tail, _countof(tail), _TRUNCATE, L"|%lX|%lX", code, outN);
    return std::wstring(u->Buffer, u->Length / 2) + tail;
}

static BOOL WINAPI h_DIOC(HANDLE h, DWORD code, LPVOID in, DWORD inN, LPVOID out, DWORD outN, LPDWORD got, LPOVERLAPPED ov)
{
    if (t_in) return o_DIOC(h, code, in, inN, out, outN, got, ov);
    std::wstring key;
    if (s_names && NameRequest(code) && !ov && out && outN && outN <= 8192)
    {
        InterlockedIncrement(&s_nameCalls);
        key = NameKey(h, code, outN);
        if (!key.empty())
        {
            AcquireSRWLockShared(&s_nameLock);
            auto it = s_nameCache.find(key);
            bool hit = it != s_nameCache.end() && (it->second.ret || GetTickCount64() - it->second.at < 30000);
            BOOL cr = FALSE; DWORD ce = 0;
            if (hit)
            {
                cr = it->second.ret; ce = it->second.err;
                if (cr) memcpy(out, it->second.data.data(), outN);   // the whole buffer as Windows left it
                if (got) *got = it->second.got;
            }
            ReleaseSRWLockShared(&s_nameLock);
            if (hit) { InterlockedIncrement(&s_nameHits); SetLastError(ce); return cr; }
        }
    }
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    ++t_in;
    DWORD gotLocal = 0;
    BOOL r = o_DIOC(h, code, in, inN, out, outN, got ? got : (key.empty() ? got : &gotLocal), ov);
    DWORD err = GetLastError();
    QueryPerformanceCounter(&b);
    LONG64 d = b.QuadPart - a.QuadPart;
    if (!key.empty())
    {
        InterlockedAdd64(&s_nameTicks, d);
        NameEntry e; e.ret = r; e.err = err; e.got = got ? *got : gotLocal; e.at = GetTickCount64();
        if (r) e.data.assign((BYTE*)out, (BYTE*)out + outN);
        AcquireSRWLockExclusive(&s_nameLock);
        if (s_nameCache.size() < 1024) s_nameCache[key] = std::move(e);
        ReleaseSRWLockExclusive(&s_nameLock);
    }
    if (!s_on) { --t_in; SetLastError(err); return r; }
    if (CodeAcc* acc = Acc(code))
    {
        InterlockedIncrement(&acc->calls);
        InterlockedAdd64(&acc->ticks, d);
        for (LONG64 m = acc->longest; d > m; m = acc->longest) if (InterlockedCompareExchange64(&acc->longest, d, m) == m) break;
    }
    else InterlockedIncrement(&s_other);
    double ms = d * 1000.0 / s_freq;
    if (ms >= s_minMs && InterlockedIncrement(&s_lines) <= 400)
    {
        char dev[300], who[300], thread[64] = "";
        DeviceName(h, dev, sizeof(dev));
        Caller(who, sizeof(who));
        PWSTR desc = NULL;
        if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &desc)) && desc)
        { WideCharToMultiByte(CP_UTF8, 0, desc, -1, thread, sizeof(thread) - 1, NULL, NULL); LocalFree(desc); }
        SLOG("SLOWCALL: DeviceIoControl 0x%08lX on %s took %.2f ms (%s, in %lu / out %lu bytes) | thread %lu %s | called from %s",
             code, dev, ms, r ? "ok" : "failed", inN, outN, GetCurrentThreadId(), thread, who);
    }
    --t_in;
    SetLastError(err);
    return r;
}

void DeviceIoInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    s_log = log;
    bool names = GetPrivateProfileIntA("Fix", "CacheDeviceNames", 0, ini) != 0;
    bool slow = GetPrivateProfileIntA("Diagnostics", "SlowCalls", 0, ini) != 0;
    if (!names && !slow) return;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = f.QuadPart ? f.QuadPart : 1;
    HMODULE k = GetModuleHandleA("kernelbase.dll");
    void* p = k ? (void*)GetProcAddress(k, "DeviceIoControl") : NULL;
    if (!p || !hook(p, (void*)h_DIOC, (void**)&o_DIOC)) { SLOG("DEVICES: DeviceIoControl could not be hooked - CacheDeviceNames and SlowCalls are off"); return; }
    s_names = names; s_on = slow;
    s_minMs = GetPrivateProfileIntA("Diagnostics", "SlowCallsUs", 1000, ini) / 1000.0;
    if (names) SLOG("DEVICES: device name strings kept in memory (HID manufacturer / product / serial number requests; [Fix] CacheDeviceNames = 1)");
    if (slow) SLOG("SLOWCALL: DeviceIoControl timed ([Diagnostics] SlowCalls = 1) - calls of %.1f ms or more are logged, totals in each STATS block", s_minMs);
}

// The IOCTL line of the 30 s STATS block: totals per request code, the costliest first.
void DeviceIoStatsLog()
{
    if (s_names)
    {
        LONG c = InterlockedExchange(&s_nameCalls, 0), hits = InterlockedExchange(&s_nameHits, 0);
        LONG64 t = InterlockedExchange64(&s_nameTicks, 0);
        if (c) SLOG("DEVICES 30 s: %ld device name requests | %ld answered from memory | %.1f ms in Windows' calls", c, hits, t * 1000.0 / s_freq);
    }
    if (!s_on) return;
    struct Row { DWORD code; LONG calls; double ms, longest; } rows[32]; int n = 0;
    LONG total = 0; double totalMs = 0;
    for (LONG i = 0; i < s_nCodes; ++i)
    {
        LONG c = InterlockedExchange(&s_codes[i].calls, 0);
        LONG64 t = InterlockedExchange64(&s_codes[i].ticks, 0), l = InterlockedExchange64(&s_codes[i].longest, 0);
        if (!c) continue;
        rows[n++] = { s_codes[i].code, c, t * 1000.0 / s_freq, l * 1000.0 / s_freq };
        total += c; totalMs += t * 1000.0 / s_freq;
    }
    LONG other = InterlockedExchange(&s_other, 0);
    if (!total && !other) return;
    for (int i = 0; i < n; ++i) for (int j = i + 1; j < n; ++j) if (rows[j].ms > rows[i].ms) { Row t = rows[i]; rows[i] = rows[j]; rows[j] = t; }
    char line[700]; int w = 0;
    for (int i = 0; i < n && i < 5; ++i)
        w += _snprintf_s(line + w, sizeof(line) - w, _TRUNCATE, "%s0x%08lX x%ld %.1f ms (longest %.2f)", i ? " | " : "", rows[i].code, rows[i].calls, rows[i].ms, rows[i].longest);
    SLOG("IOCTL 30 s: %ld DeviceIoControl calls, %.1f ms in all%s | %s", total + other, totalMs, other ? " (+ codes past the 32 tracked)" : "", w ? line : "-");
}
