// ============================================================================
//  excelog.cpp - GLIDEPATH 0.7.2: [Diagnostics] ExceptionLog (off by default)
// ----------------------------------------------------------------------------
//  Writes the first N serious exceptions the game process raises (codes
//  0xC0000000 and up: access violations, illegal instructions, stack
//  overflows, heap corruption...) to glidepath_exceptions.txt beside the DLL:
//  the time, the code, where it happened (module+offset), the address an
//  access violation touched, and the call stack.
//
//  Why: The Witcher 3 once hung 5 s into a launch with its own crash reporter
//  stuck writing an empty dump - the exception that started it was never seen.
//  This sees every exception first (a vectored handler at the front of the
//  list), writes it, and passes it on unchanged: the game, its crash reporter
//  and other mods get it exactly as before. It never handles anything.
//
//  Safety: nothing here takes a lock the game could hold or allocates; the
//  text goes straight to the file with WriteFile (it is on disk even if the
//  process then freezes or dies). One exception is written at a time (others
//  arriving meanwhile are only counted), the stack walk only reads memory and
//  is guarded, and an exception inside the handler itself is ignored.
//  The file is appended to, one header line per launch, so the launch that
//  went wrong is still there after the next one.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>

bool DiagnoseOn(const char* ini);   // GLIDEPATH 0.7.7: diagnose.cpp ([Diagnostics] Diagnose turns this on too)

static HANDLE s_file = INVALID_HANDLE_VALUE;
static volatile LONG s_count = 0, s_busy = 0, s_missed = 0;
static int s_max = 0;
static char s_buf[4096];
static CONTEXT s_ctx;

static int Where(char* out, size_t n, ULONG64 a)
{
    HMODULE m = NULL;
    if (a && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)a, &m) && m)
    {
        char path[MAX_PATH];
        DWORD l = GetModuleFileNameA(m, path, MAX_PATH);
        const char* b = path;
        for (DWORD i = 0; i < l && i < MAX_PATH; ++i) if (path[i] == '\\') b = path + i + 1;
        return _snprintf_s(out, n, _TRUNCATE, "%s+0x%llX", l ? b : "?", (unsigned long long)(a - (ULONG64)m));
    }
    return _snprintf_s(out, n, _TRUNCATE, "0x%llX", (unsigned long long)a);
}

static int Add(int p, const char* fmt, ...)
{
    if (p < 0 || p >= (int)sizeof(s_buf) - 1) return p;
    va_list ap; va_start(ap, fmt);
    int k = _vsnprintf_s(s_buf + p, sizeof(s_buf) - p, _TRUNCATE, fmt, ap);
    va_end(ap);
    return k < 0 ? (int)strlen(s_buf) : p + k;
}

// The stack from the faulting instruction: each frame's caller found with the
// unwind data of the module (RtlLookupFunctionEntry + RtlVirtualUnwind).
static int Walk(int p)
{
    char w[300];
    __try
    {
        for (int i = 0; i < 24 && s_ctx.Rip; ++i)
        {
            Where(w, sizeof(w), s_ctx.Rip);
            p = Add(p, "%s%s", i ? " < " : "", w);
            ULONG64 base = 0;
            PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(s_ctx.Rip, &base, NULL);
            if (!fe) { s_ctx.Rip = *(ULONG64*)s_ctx.Rsp; s_ctx.Rsp += 8; }   // a leaf function: the return address is on top
            else
            {
                PVOID hd = NULL; ULONG64 ef = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, s_ctx.Rip, fe, &s_ctx, &hd, &ef, NULL);
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { p = Add(p, " (walk stopped)"); }
    return p;
}

static LONG CALLBACK OnException(EXCEPTION_POINTERS* ep)
{
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if ((code & 0xF0000000) != 0xC0000000) return EXCEPTION_CONTINUE_SEARCH;   // not an error (C++ throws, debug prints, thread names...)
    if (InterlockedCompareExchange(&s_busy, 1, 0) != 0) { InterlockedIncrement(&s_missed); return EXCEPTION_CONTINUE_SEARCH; }
    LONG k = InterlockedIncrement(&s_count);
    if (k <= s_max)
    {
        SYSTEMTIME st; GetLocalTime(&st);
        char w[300];
        Where(w, sizeof(w), (ULONG64)ep->ExceptionRecord->ExceptionAddress);
        int p = Add(0, "EXCEPTION %ld at %02d:%02d:%02d.%03d: code 0x%08lX at %s | thread %lu",
                    k, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, code, w, GetCurrentThreadId());
        if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) && ep->ExceptionRecord->NumberParameters >= 2)
        {
            ULONG_PTR kind = ep->ExceptionRecord->ExceptionInformation[0];
            p = Add(p, " | %s 0x%llX", kind == 0 ? "reading" : kind == 1 ? "writing" : kind == 8 ? "executing" : "touching",
                    (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
        }
        if (s_missed) p = Add(p, " | %ld more arrived while one was being written", (long)s_missed);
        p = Add(p, "\r\n  stack: ");
        if (ep->ContextRecord && code != EXCEPTION_STACK_OVERFLOW)
        {
            s_ctx = *ep->ContextRecord;
            p = Walk(p);
        }
        else p = Add(p, "(not walked: stack overflow)");
        p = Add(p, "\r\n");
        DWORD wr; WriteFile(s_file, s_buf, (DWORD)p, &wr, NULL);
    }
    InterlockedExchange(&s_busy, 0);
    return EXCEPTION_CONTINUE_SEARCH;
}

void ExcLogInit(const char* ini, const char* dir, void (*log)(const char*, ...))
{
    s_max = GetPrivateProfileIntA("Diagnostics", "ExceptionLog", 0, ini);
    if (s_max <= 0 && DiagnoseOn(ini)) s_max = 50;   // GLIDEPATH 0.7.7: [Diagnostics] Diagnose
    if (s_max <= 0) return;
    if (s_max > 200) s_max = 200;
    char path[MAX_PATH];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%sglidepath_exceptions.txt", dir);
    {   // appended every launch: past 1 MB the file starts again (the previous one stays as .old)
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (GetFileAttributesExA(path, GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow > (1u << 20)))
        {
            char old[MAX_PATH]; _snprintf_s(old, sizeof(old), _TRUNCATE, "%s.old", path);
            MoveFileExA(path, old, MOVEFILE_REPLACE_EXISTING);
        }
    }
    s_file = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (s_file == INVALID_HANDLE_VALUE) { if (log) log("EXCEPTIONS: couldn't open %s - not logged", path); return; }
    SYSTEMTIME st; GetLocalTime(&st);
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH);
    const char* b = strrchr(exe, '\\');
    int p = Add(0, "=== launch %04d-%02d-%02d %02d:%02d:%02d | %s | pid %lu\r\n", st.wYear, st.wMonth, st.wDay,
                st.wHour, st.wMinute, st.wSecond, b ? b + 1 : exe, GetCurrentProcessId());
    DWORD wr; WriteFile(s_file, s_buf, (DWORD)p, &wr, NULL);
    if (!AddVectoredExceptionHandler(1, OnException)) { if (log) log("EXCEPTIONS: couldn't add the handler - not logged"); return; }
    if (log) log("EXCEPTIONS: the first %d serious exceptions (code 0xC0000000 and up) go to glidepath_exceptions.txt, passed on unchanged ([Diagnostics] ExceptionLog)", s_max);
}
