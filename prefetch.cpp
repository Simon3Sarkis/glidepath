// ============================================================================
//  prefetch.cpp - GLIDEPATH 0.6.2: game files read ahead into Windows' cache
// ----------------------------------------------------------------------------
//  [Prefetch] Prefetch = 1. While the game runs, the parts of its data files it
//  reads (in 1 MB pieces, in the order it first needs them) are noted from
//  NtReadFile and saved to glidepath_reads.bin next to the DLL every minute.
//  At the next launch a background thread reads those pieces again at low
//  I/O priority before the game gets to them, so Windows already holds them
//  in its file cache (the standby list) when the game asks: a streaming read
//  then comes from RAM instead of the drive.
//
//  Nothing is locked in memory and nothing the game receives changes: these
//  are ordinary cached reads that Windows drops first when memory is needed
//  (the RAM preload of 0.6.0's previews held files in memory instead and was
//  removed). Only big files (4 MB or more) outside Windows' own and the user's
//  AppData folders count, files opened without Windows' cache are left out
//  (prefetching them would do nothing), and a file whose size changed (a game
//  update) is skipped and dropped from the list.
//
//  File format (little endian): "GPRD", uint32 version = 1, uint32 files,
//  uint32 pieces; per file uint64 size, uint16 length, wchar path[length];
//  per piece uint32 file, uint32 piece (1 MB units), first-needed first.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <stdint.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log = NULL;
#define FLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)
void PrefetchSetLog(PFN_Log fn) { s_log = fn; }

static const uint64_t PIECE = 1u << 20;
static const size_t MAX_PIECES = 32768;          // 32 GB of data at most in the list
static const uint64_t MIN_FILE = 4ull << 20;

struct FileRec { std::wstring path; uint64_t size; };

static bool s_on = false;
static char s_listPath[MAX_PATH] = "";
static int s_budgetMB = 0;
static SRWLOCK s_lock = SRWLOCK_INIT;
// Made once and never freed: the hooks can run on other threads while the process
// exits, after static objects would have been destroyed.
static std::vector<FileRec>& s_files = *new std::vector<FileRec>;                       // this session's files
static std::unordered_map<std::wstring, int>& s_byPath = *new std::unordered_map<std::wstring, int>;   // lower-case path -> index
static std::unordered_map<HANDLE, int>& s_handles = *new std::unordered_map<HANDLE, int>;  // -1 = doesn't count
static volatile LONG s_handleCount = 0;
static std::unordered_set<uint64_t>& s_seen = *new std::unordered_set<uint64_t>;
static std::vector<uint64_t>& s_order = *new std::vector<uint64_t>;                     // (file << 32) | piece, first-needed first
static volatile LONG s_dirty = 0;
static volatile LONG s_unbuffered = 0;
static std::vector<FileRec>& s_prevFiles = *new std::vector<FileRec>;                   // the list from earlier sessions
static std::vector<uint64_t>& s_prevOrder = *new std::vector<uint64_t>;
static std::vector<std::wstring>& s_skipDirs = *new std::vector<std::wstring>;

// The prefetch thread's own reads, and re-entry, are left out. A TlsAlloc slot, not
// thread_local: threads made without DLL attach (some drivers' threads) have no
// thread_local storage, and the hooks run on every thread.
static DWORD s_tls = TLS_OUT_OF_INDEXES;
static inline int  Skip()        { return s_tls != TLS_OUT_OF_INDEXES ? (int)(INT_PTR)TlsGetValue(s_tls) : 1; }
static inline void SetSkip(int v) { TlsSetValue(s_tls, (LPVOID)(INT_PTR)v); }

static std::wstring Lower(std::wstring s) { for (auto& c : s) c = (wchar_t)towlower(c); return s; }

static void AddSkipDir(const wchar_t* env)
{
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(env, buf, MAX_PATH);
    if (n && n < MAX_PATH) { std::wstring d = Lower(buf); if (d.back() != L'\\') d += L'\\'; s_skipDirs.push_back(d); }
}

typedef LONG (NTAPI* PFN_NtQIF)(HANDLE, IO_STATUS_BLOCK*, PVOID, ULONG, ULONG);
static PFN_NtQIF s_ntQif = NULL;

// -1 when the handle doesn't count, else the file's index (added if new). Called without the lock.
static int Classify(HANDLE h)
{
    if (GetFileType(h) != FILE_TYPE_DISK) return -1;
    wchar_t path[1024];
    DWORD n = GetFinalPathNameByHandleW(h, path, 1024, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n || n >= 1024) return -1;
    std::wstring p = path;
    if (p.rfind(L"\\\\?\\", 0) == 0) p = p.substr(4);
    if (p.rfind(L"UNC\\", 0) == 0) return -1;                  // network shares
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || (uint64_t)sz.QuadPart < MIN_FILE) return -1;
    std::wstring lp = Lower(p);
    for (auto& d : s_skipDirs) if (lp.rfind(d, 0) == 0) return -1;
    if (s_ntQif)
    {
        // FILE_NO_INTERMEDIATE_BUFFERING: the game skips Windows' cache for this file
        IO_STATUS_BLOCK io; ULONG mode = 0;
        if (s_ntQif(h, &io, &mode, sizeof(mode), 16 /* FileModeInformation */) >= 0 && (mode & 0x8))
        {
            InterlockedIncrement(&s_unbuffered);
            return -1;
        }
    }
    AcquireSRWLockExclusive(&s_lock);
    int idx;
    auto it = s_byPath.find(lp);
    if (it != s_byPath.end()) idx = it->second;
    else
    {
        idx = (int)s_files.size();
        s_files.push_back({ p, (uint64_t)sz.QuadPart });
        s_byPath[lp] = idx;
    }
    ReleaseSRWLockExclusive(&s_lock);
    return idx;
}

void PrefetchNoteRead(HANDLE h, ULONG length, LARGE_INTEGER* offset)
{
    if (!s_on || !length) return;
    DWORD err = GetLastError();
    if (Skip()) return;
    SetSkip(1);
    int idx;
    AcquireSRWLockShared(&s_lock);
    auto it = s_handles.find(h);
    bool known = it != s_handles.end();
    idx = known ? it->second : -1;
    ReleaseSRWLockShared(&s_lock);
    if (!known)
    {
        idx = Classify(h);
        AcquireSRWLockExclusive(&s_lock);
        s_handles[h] = idx;
        s_handleCount = (LONG)s_handles.size();
        ReleaseSRWLockExclusive(&s_lock);
    }
    LONGLONG at = offset && offset->QuadPart >= 0 ? offset->QuadPart : -1;
    if (idx >= 0 && at < 0 && s_ntQif)
    {
        // a read at "the current position" (ReadFile without OVERLAPPED): ask the file where that is
        IO_STATUS_BLOCK io; LARGE_INTEGER pos = {};
        if (s_ntQif(h, &io, &pos, sizeof(pos), 14 /* FilePositionInformation */) >= 0) at = pos.QuadPart;
    }
    if (idx >= 0 && at >= 0)
    {
        uint64_t a = (uint64_t)at / PIECE, b = ((uint64_t)at + length - 1) / PIECE;
        if (b - a > 64) b = a + 64;
        bool fresh = false;
        AcquireSRWLockShared(&s_lock);
        for (uint64_t c = a; c <= b && !fresh; ++c) fresh = !s_seen.count(((uint64_t)idx << 32) | (uint32_t)c);
        ReleaseSRWLockShared(&s_lock);
        if (fresh)
        {
            AcquireSRWLockExclusive(&s_lock);
            for (uint64_t c = a; c <= b && s_order.size() < MAX_PIECES; ++c)
            {
                uint64_t k = ((uint64_t)idx << 32) | (uint32_t)c;
                if (s_seen.insert(k).second) s_order.push_back(k);
            }
            ReleaseSRWLockExclusive(&s_lock);
            InterlockedExchange(&s_dirty, 1);
        }
    }
    SetSkip(0);
    SetLastError(err);
}

void PrefetchNoteClose(HANDLE h)
{
    if (!s_on || !s_handleCount) return;
    DWORD err = GetLastError();
    AcquireSRWLockShared(&s_lock);
    bool known = s_handles.count(h) != 0;
    ReleaseSRWLockShared(&s_lock);
    if (known)
    {
        AcquireSRWLockExclusive(&s_lock);
        s_handles.erase(h);
        s_handleCount = (LONG)s_handles.size();
        ReleaseSRWLockExclusive(&s_lock);
    }
    SetLastError(err);
}

// ---------------------------------------------------------------- the list on disk

static bool Load(std::vector<FileRec>& files, std::vector<uint64_t>& order)
{
    FILE* f = NULL;
    if (fopen_s(&f, s_listPath, "rb") || !f) return false;
    char magic[4]; uint32_t ver = 0, nf = 0, np = 0;
    bool ok = fread(magic, 4, 1, f) == 1 && !memcmp(magic, "GPRD", 4) && fread(&ver, 4, 1, f) == 1 && ver == 1 &&
              fread(&nf, 4, 1, f) == 1 && fread(&np, 4, 1, f) == 1 && nf < 100000 && np <= MAX_PIECES;
    for (uint32_t i = 0; ok && i < nf; ++i)
    {
        uint64_t size; uint16_t len;
        ok = fread(&size, 8, 1, f) == 1 && fread(&len, 2, 1, f) == 1;
        std::wstring p(len, L'\0');
        ok = ok && (len == 0 || fread(&p[0], 2, len, f) == len);
        if (ok) files.push_back({ p, size });
    }
    for (uint32_t i = 0; ok && i < np; ++i)
    {
        uint32_t fi, c;
        ok = fread(&fi, 4, 1, f) == 1 && fread(&c, 4, 1, f) == 1 && fi < nf;
        if (ok) order.push_back(((uint64_t)fi << 32) | c);
    }
    fclose(f);
    return ok;
}

// this session's pieces first, then the earlier sessions' that weren't read again, up to the cap
static void Save(bool atExit = false)
{
    std::vector<FileRec> files;
    std::unordered_map<std::wstring, uint32_t> idx;
    std::vector<uint64_t> order;
    std::unordered_set<uint64_t> have;
    auto fileOf = [&](const FileRec& r) -> uint32_t {
        std::wstring k = Lower(r.path);
        auto it = idx.find(k);
        if (it != idx.end()) return it->second;
        uint32_t i = (uint32_t)files.size();
        files.push_back(r); idx[k] = i;
        return i;
    };
    // 0.7.7: at exit the other threads are already gone - one that held the lock never lets it go, and waiting
    // for it would leave the game's process hanging after its window closed. Then nothing is saved this time.
    if (atExit)
    {
        int tries = 0;
        while (!TryAcquireSRWLockShared(&s_lock)) { if (++tries > 50) return; Sleep(2); }
    }
    else AcquireSRWLockShared(&s_lock);
    for (uint64_t k : s_order)
    {
        uint64_t nk = ((uint64_t)fileOf(s_files[k >> 32]) << 32) | (uint32_t)k;
        if (have.insert(nk).second) order.push_back(nk);
    }
    ReleaseSRWLockShared(&s_lock);
    for (uint64_t k : s_prevOrder)
    {
        if (order.size() >= MAX_PIECES) break;
        uint64_t nk = ((uint64_t)fileOf(s_prevFiles[k >> 32]) << 32) | (uint32_t)k;
        if (have.insert(nk).second) order.push_back(nk);
    }
    char tmp[MAX_PATH];
    _snprintf_s(tmp, sizeof(tmp), _TRUNCATE, "%s.tmp", s_listPath);
    FILE* f = NULL;
    if (fopen_s(&f, tmp, "wb") || !f) return;
    uint32_t ver = 1, nf = (uint32_t)files.size(), np = (uint32_t)order.size();
    fwrite("GPRD", 4, 1, f); fwrite(&ver, 4, 1, f); fwrite(&nf, 4, 1, f); fwrite(&np, 4, 1, f);
    for (auto& r : files)
    {
        uint16_t len = (uint16_t)std::min<size_t>(r.path.size(), 1023);
        fwrite(&r.size, 8, 1, f); fwrite(&len, 2, 1, f); fwrite(r.path.data(), 2, len, f);
    }
    for (uint64_t k : order) { uint32_t fi = (uint32_t)(k >> 32), c = (uint32_t)k; fwrite(&fi, 4, 1, f); fwrite(&c, 4, 1, f); }
    bool ok = fflush(f) == 0;
    fclose(f);
    if (ok) MoveFileExA(tmp, s_listPath, MOVEFILE_REPLACE_EXISTING);
}

// ---------------------------------------------------------------- reading ahead

static DWORD WINAPI PrefetchThread(LPVOID)
{
    SetSkip(1);   // these reads aren't the game's
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    if (s_prevOrder.empty()) return 0;
    MEMORYSTATUSEX ms = { sizeof(ms) }; GlobalMemoryStatusEx(&ms);
    uint64_t availMB = ms.ullAvailPhys >> 20;
    uint64_t budget = s_budgetMB > 0 ? (uint64_t)s_budgetMB : std::min<uint64_t>(16384, availMB * 2 / 5);
    if (availMB < 4096 || budget < 256)
    {
        FLOG("PREFETCH: skipped this launch - only %llu MB of memory free", availMB);
        return 0;
    }
    // files that changed since (a game update) are left out
    std::vector<int> ok(s_prevFiles.size(), -1);
    int changed = 0;
    for (size_t i = 0; i < s_prevFiles.size(); ++i)
    {
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (GetFileAttributesExW(s_prevFiles[i].path.c_str(), GetFileExInfoStandard, &fa) &&
            (((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) == s_prevFiles[i].size) ok[i] = 1;
        else { ok[i] = 0; ++changed; }
    }
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&fq);
    std::vector<BYTE> buf(PIECE * 4);
    std::unordered_map<uint32_t, HANDLE> open;
    uint64_t readMB = 0;
    std::unordered_set<uint32_t> used;
    size_t i = 0, n = s_prevOrder.size();
    while (i < n && readMB < budget)
    {
        uint32_t fi = (uint32_t)(s_prevOrder[i] >> 32), c = (uint32_t)s_prevOrder[i];
        size_t j = i + 1;   // a run of following pieces of the same file, read in one go (up to 4 MB)
        while (j < n && j - i < 4 && (uint32_t)(s_prevOrder[j] >> 32) == fi && (uint32_t)s_prevOrder[j] == c + (j - i)) ++j;
        DWORD bytes = (DWORD)((j - i) * PIECE);
        i = j;
        if (!ok[fi]) continue;
        HANDLE h;
        auto it = open.find(fi);
        if (it != open.end()) h = it->second;
        else
        {
            h = CreateFileW(s_prevFiles[fi].path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
            if (h != INVALID_HANDLE_VALUE)
            {
                FILE_IO_PRIORITY_HINT_INFO hint = { IoPriorityHintLow };   // the game's own reads go first
                SetFileInformationByHandle(h, FileIoPriorityHintInfo, &hint, sizeof(hint));
            }
            open[fi] = h;
        }
        if (h == INVALID_HANDLE_VALUE) continue;
        OVERLAPPED ov = {};
        uint64_t off = (uint64_t)c * PIECE;
        ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
        DWORD got = 0;
        if (ReadFile(h, buf.data(), bytes, &got, &ov) && got) { readMB += (got + PIECE - 1) / PIECE; used.insert(fi); }
    }
    for (auto& kv : open) if (kv.second != INVALID_HANDLE_VALUE) CloseHandle(kv.second);
    QueryPerformanceCounter(&t1);
    FLOG("PREFETCH: read %llu MB of %zu game files ahead in %.1f s (limit %llu MB, %llu MB free at launch)%s",
         readMB, used.size(), (double)(t1.QuadPart - t0.QuadPart) / fq.QuadPart, budget, availMB,
         changed ? " | files changed since the last session were skipped" : "");
    return 0;
}

static DWORD WINAPI SaveThread(LPVOID)
{
    for (int tick = 1;; ++tick)
    {
        Sleep(60000);
        if (InterlockedExchange(&s_dirty, 0)) Save();
        if (tick % 5 == 0)
        {
            AcquireSRWLockShared(&s_lock);
            size_t pieces = s_order.size(), files = s_files.size();
            ReleaseSRWLockShared(&s_lock);
            FLOG("PREFETCH: %zu MB of game data in %zu files noted this session%s", pieces, files,
                 s_unbuffered ? " (files the game reads without Windows' cache are left out)" : "");
        }
    }
}

static void AtExitSave() { if (s_on && s_dirty) { SetSkip(1); Save(true); } }

// At launch. Returns true when the read hooks are wanted.
bool PrefetchInit(const char* ini, const char* dir)
{
    s_on = GetPrivateProfileIntA("Prefetch", "Prefetch", 0, ini) != 0;
    if (!s_on) return false;
    s_tls = TlsAlloc();
    if (s_tls == TLS_OUT_OF_INDEXES) { s_on = false; FLOG("PREFETCH: off - no thread slot free"); return false; }
    s_budgetMB = GetPrivateProfileIntA("Prefetch", "MaxMB", 0, ini);
    _snprintf_s(s_listPath, sizeof(s_listPath), _TRUNCATE, "%sglidepath_reads.bin", dir);
    AddSkipDir(L"WINDIR"); AddSkipDir(L"PROGRAMDATA"); AddSkipDir(L"LOCALAPPDATA"); AddSkipDir(L"APPDATA"); AddSkipDir(L"TEMP");
    s_ntQif = (PFN_NtQIF)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationFile");
    bool had = Load(s_prevFiles, s_prevOrder);
    if (had) FLOG("PREFETCH: on - reading %zu MB of %zu game files ahead from the last sessions (low priority, cached by Windows, nothing held)",
                  s_prevOrder.size(), s_prevFiles.size());
    else FLOG("PREFETCH: on - no glidepath_reads.bin yet: this session notes what the game reads, the next one reads it ahead");
    atexit(AtExitSave);
    HANDLE t;
    if (had && (t = CreateThread(NULL, 0, PrefetchThread, NULL, 0, NULL))) CloseHandle(t);
    if ((t = CreateThread(NULL, 0, SaveThread, NULL, 0, NULL))) CloseHandle(t);
    return true;
}
