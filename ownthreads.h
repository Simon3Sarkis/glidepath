// ============================================================================
//  ownthreads.h - this process's own threads, without a system-wide snapshot
// ----------------------------------------------------------------------------
//  Toolhelp's thread list (CreateToolhelp32Snapshot + Thread32Next) covers every
//  thread on the PC and maps and unmaps a piece of memory for each one it hands
//  out. In a process the size of a game one pass took 180-275 ms
//  (tools/stalltest, 8 GB in use), all of it changing the game's address space.
//  Stellar Blade, 2026-12-12: with the hitch recorder doing that every 2 s, 94%
//  of the long frames in play (12-23 ms) fell on that beat. NtGetNextThread
//  walks this process's threads only and maps nothing.
// ============================================================================
#pragma once
#include <windows.h>

// f(HANDLE h, DWORD tid) for each running thread; it returns true to keep the handle, which must then stay open
// until this returns. access must include THREAD_QUERY_LIMITED_INFORMATION or THREAD_QUERY_INFORMATION.
template<class F> static void EachOwnThread(ACCESS_MASK access, F f)
{
    typedef LONG (NTAPI* PFN_Next)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, HANDLE*);
    static const PFN_Next next = (PFN_Next)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtGetNextThread");
    if (!next) return;
    HANDLE prev = NULL; bool kept = true;
    for (int i = 0; i < 20000; ++i)
    {
        HANDLE h = NULL;
        LONG st = next(GetCurrentProcess(), prev, access, 0, 0, &h);
        if (prev && !kept) CloseHandle(prev);
        prev = NULL;
        if (st < 0 || !h) break;
        DWORD code = 0, tid = GetThreadId(h);
        bool alive = tid && GetExitCodeThread(h, &code) && code == STILL_ACTIVE;
        kept = alive && f(h, tid);
        prev = h;
    }
    if (prev && !kept) CloseHandle(prev);
}
