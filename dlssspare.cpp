// GLIDEPATH 0.7.10: [Fix] DlssSpares - DLSS instances for small extra views are made ahead, not when the view first appears.
//
// Resident Evil 4 with the RE4RS upscaler mod (2026-12-14): the picture in a sniper scope is a 1024x1024 view of its own.
// The mod makes a DLSS instance for it the first time the player looks through the scope and one more on leaving it:
// NVSDK_NGX_D3D12_CreateFeature on the drawing thread, ~25 ms of a 44 ms frame, twice, in a game that runs at 7 ms a
// frame. After that the mod keeps both. (tools/dlsssparetest: 30-33 ms per instance with NVIDIA's library alone.)
//
// Here NVIDIA's library (_nvngx.dll, not the mod and not the game) is hooked at four of its public functions. While the
// game or mod makes its instance for the screen - at launch, where a long call is not seen - the same call is made again
// for each small size on the list: same thread, same command list, and the caller's own parameter object with only the two
// sizes and the quality mode changed and put back, so every other setting is the caller's by construction. When the caller
// later asks for such an instance with the same settings, it gets the spare at once. A spare is a real instance and is
// released like any other; the ones never asked for are released before the library shuts down.
//
// The list: [Fix] DlssSpareList, and glidepath_dlss.txt beside the ini, where every small instance that had to be made
// more than 5 s after the first one is noted - so a size nobody listed is made ahead from the next launch on.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void* target, void* detour, void** orig);
long long GpQpc0();                       // glidepath.cpp: when Glidepath started

struct ID3D11Resource; struct ID3D12Resource;
struct NVSDK_NGX_Parameter                // NVIDIA's public interface (nvsdk_ngx_params.h), in its declared order
{
    virtual void Set(const char* name, unsigned long long v) = 0;
    virtual void Set(const char* name, float v) = 0;
    virtual void Set(const char* name, double v) = 0;
    virtual void Set(const char* name, unsigned int v) = 0;
    virtual void Set(const char* name, int v) = 0;
    virtual void Set(const char* name, ID3D11Resource* v) = 0;
    virtual void Set(const char* name, ID3D12Resource* v) = 0;
    virtual void Set(const char* name, void* v) = 0;
    virtual int Get(const char* name, unsigned long long* v) const = 0;
    virtual int Get(const char* name, float* v) const = 0;
    virtual int Get(const char* name, double* v) const = 0;
    virtual int Get(const char* name, unsigned int* v) const = 0;
    virtual int Get(const char* name, int* v) const = 0;
    virtual int Get(const char* name, ID3D11Resource** v) const = 0;
    virtual int Get(const char* name, ID3D12Resource** v) const = 0;
    virtual int Get(const char* name, void** v) const = 0;
    virtual void Reset() = 0;
};
static const int NGX_OK = 1, FEATURE_DLSS = 1;
// The library's own entry points are not the documented ones argument for argument: its Shutdown1 takes a second,
// undocumented pointer it writes through (found 2026-12-14: a test that left it out crashed in _nvngx.dll+0x43714).
// So every hook here passes on six arguments, whatever the function really takes: nothing a caller gave is lost.
typedef int (*PFN_Any)(void* a, void* b, void* c, void* d, void* e, void* f);
static PFN_Any o_CreateAny, o_ReleaseAny, o_Shutdown, o_Shutdown1;
static int o_Create(void* list, int feature, NVSDK_NGX_Parameter* p, void** handle) { return o_CreateAny(list, (void*)(INT_PTR)feature, p, handle, NULL, NULL); }
static int o_Release(void* handle) { return o_ReleaseAny(handle, NULL, NULL, NULL, NULL, NULL); }

static PFN_Log s_log; static PFN_Hook s_hook;
static char s_file[MAX_PATH];
static double s_msPerTick;
static double NowMs() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return (q.QuadPart - GpQpc0()) * s_msPerTick; }

// What decides which instance comes out. Sizes and quality are what a spare changes; the rest must be the caller's.
static const char* const PRESETS[6] = { "DLSS.Hint.Render.Preset.DLAA", "DLSS.Hint.Render.Preset.Quality", "DLSS.Hint.Render.Preset.Balanced",
    "DLSS.Hint.Render.Preset.Performance", "DLSS.Hint.Render.Preset.UltraPerformance", "DLSS.Hint.Render.Preset.UltraQuality" };
struct Key { unsigned w, h, ow, oh; int quality; int flags, subrects; unsigned preset[6], nodes[2]; };
static bool ReadKey(const NVSDK_NGX_Parameter* p, Key& k)
{
    memset(&k, 0, sizeof(k));
    if (p->Get("Width", &k.w) != NGX_OK || p->Get("Height", &k.h) != NGX_OK || p->Get("OutWidth", &k.ow) != NGX_OK || p->Get("OutHeight", &k.oh) != NGX_OK) return false;
    if (p->Get("PerfQualityValue", &k.quality) != NGX_OK) return false;
    if (p->Get("DLSS.Feature.Create.Flags", &k.flags) != NGX_OK) k.flags = -1;          // not set: its own value, so it only matches "not set"
    if (p->Get("DLSS.Enable.Output.Subrects", &k.subrects) != NGX_OK) k.subrects = -1;
    for (int i = 0; i < 6; ++i) if (p->Get(PRESETS[i], &k.preset[i]) != NGX_OK) k.preset[i] = 0xFFFFFFFF;
    if (p->Get("CreationNodeMask", &k.nodes[0]) != NGX_OK) k.nodes[0] = 0xFFFFFFFF;
    if (p->Get("VisibilityNodeMask", &k.nodes[1]) != NGX_OK) k.nodes[1] = 0xFFFFFFFF;
    return k.w && k.h && k.ow && k.oh;
}
static bool SameSize(const Key& a, const Key& b) { return a.w == b.w && a.h == b.h && a.ow == b.ow && a.oh == b.oh && a.quality == b.quality; }
static bool SameRest(const Key& a, const Key& b) { return a.flags == b.flags && a.subrects == b.subrects && !memcmp(a.preset, b.preset, sizeof(a.preset)) && !memcmp(a.nodes, b.nodes, sizeof(a.nodes)); }

struct Want { unsigned w, h, ow, oh; int quality, count; Key rest; int made, restChanges, seen; bool learned; };
struct Inst { Key k; void* handle; };
static const int MAX_WANT = 8, MAX_INST = 24, MAX_PER_SIZE = 4;
static SRWLOCK s_lock = SRWLOCK_INIT;
static Want s_want[MAX_WANT]; static int s_nWant;
static Inst s_spare[MAX_INST]; static int s_nSpare;       // made ahead, not asked for yet
static Inst s_given[MAX_INST]; static int s_nGiven;       // handed over: the caller's now, counted until it releases them
static bool s_off; static volatile LONG s_told, s_hooked, s_hookFailed;
static double s_first; static UINT64 s_largest;           // the session's first instance; its largest output so far
static int s_hits, s_madeAll;

static Want* FindWant(const Key& k)
{
    for (int i = 0; i < s_nWant; ++i) { Want& w = s_want[i]; if (w.w == k.w && w.h == k.h && w.ow == k.ow && w.oh == k.oh && w.quality == k.quality) return &w; }
    return NULL;
}
static Want* AddWant(unsigned w, unsigned h, unsigned ow, unsigned oh, int quality, int count, bool learned)
{
    if (!w || !h || !ow || !oh || w > 16384 || h > 16384 || ow > 16384 || oh > 16384 || quality < 0 || quality > 16 || count < 1) return NULL;
    if (count > MAX_PER_SIZE) count = MAX_PER_SIZE;
    Key k = {}; k.w = w; k.h = h; k.ow = ow; k.oh = oh; k.quality = quality;
    Want* have = FindWant(k);
    if (have) { if (count > have->count) have->count = count; return have; }
    if (s_nWant >= MAX_WANT) return NULL;
    Want& n = s_want[s_nWant++]; n = {}; n.w = w; n.h = h; n.ow = ow; n.oh = oh; n.quality = quality; n.count = count; n.learned = learned;
    return &n;
}
// "1024 1024 1024 1024 5 2": render width and height, output width and height, quality mode, how many. ';' or a new line between.
static void ParseList(const char* text, bool learned)
{
    for (const char* s = text; s && *s; )
    {
        unsigned v[6] = {}; int n = sscanf_s(s, "%u %u %u %u %u %u", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
        if (n == 6) AddWant(v[0], v[1], v[2], v[3], (int)v[4], (int)v[5], learned);
        const char* e = strpbrk(s, ";\n"); s = e ? e + 1 : NULL;
    }
}
static void SaveLearned()   // under the lock
{
    FILE* f = NULL;
    if (fopen_s(&f, s_file, "w") || !f) return;
    for (int i = 0; i < s_nWant; ++i) if (s_want[i].learned) fprintf(f, "%u %u %u %u %d %d\n", s_want[i].w, s_want[i].h, s_want[i].ow, s_want[i].oh, s_want[i].quality, s_want[i].count);
    fclose(f);
}

// The caller just made an instance of a size not on the list (its screen): make what is missing of the list, the same way.
static void MakeSpares(void* list, NVSDK_NGX_Parameter* p, const Key& k)
{
    int made = 0; double t0 = NowMs(); char what[200]; int at = 0; what[0] = 0;
    for (int i = 0; i < s_nWant && !s_off; ++i)
    {
        Want& w = s_want[i];
        if (w.restChanges == 0 || !SameRest(w.rest, k))
        {   // other settings than the spares so far were made with (a new preset, HDR switched): a new set, a few times at most
            if (w.restChanges >= 4) continue;
            w.rest = k; w.made = 0; ++w.restChanges;
        }
        while (w.made < w.count && s_nSpare < MAX_INST && !s_off)
        {
            p->Set("Width", w.w); p->Set("Height", w.h); p->Set("OutWidth", w.ow); p->Set("OutHeight", w.oh); p->Set("PerfQualityValue", w.quality);
            Key nk; void* h = NULL; int r = 0;
            bool understood = ReadKey(p, nk) && nk.w == w.w && nk.h == w.h && nk.ow == w.ow && nk.oh == w.oh && nk.quality == w.quality && SameRest(nk, k);
            if (understood) r = o_Create(list, FEATURE_DLSS, p, &h);
            p->Set("Width", k.w); p->Set("Height", k.h); p->Set("OutWidth", k.ow); p->Set("OutHeight", k.oh); p->Set("PerfQualityValue", k.quality);
            if (!understood || r != NGX_OK || !h)
            {
                s_off = true;
                s_log("DLSS SPARES: off for this session - %s (0x%X)", understood ? "a spare instance couldn't be made" : "the parameter object didn't take the sizes", (unsigned)r);
                break;
            }
            s_spare[s_nSpare].k = nk; s_spare[s_nSpare].handle = h; ++s_nSpare; ++w.made; ++made; ++s_madeAll;
        }
        if (w.made) at += _snprintf_s(what + at, sizeof(what) - at, _TRUNCATE, "%s%ux%u -> %ux%u x%d", at ? ", " : "", w.w, w.h, w.ow, w.oh, w.made);
    }
    if (made) s_log("DLSS SPARES: %d spare instance%s made in %.1f ms, during the call that made the %ux%u one | ready: %s", made, made == 1 ? "" : "s", NowMs() - t0, k.ow, k.oh, what);
}

static int h_Create(void* list, void* a2, void* a3, void* a4, void* a5, void* a6)
{
    const int feature = (int)(INT_PTR)a2; NVSDK_NGX_Parameter* p = (NVSDK_NGX_Parameter*)a3; void** handle = (void**)a4;
    Key k;
    if (feature != FEATURE_DLSS || !p || !handle || s_off || !ReadKey(p, k)) return o_CreateAny(list, a2, a3, a4, a5, a6);
    if (!InterlockedExchange(&s_told, 1))
        s_log("DLSS SPARES: on - the first DLSS instance is being made (%ux%u -> %ux%u, quality mode %d, flags 0x%X); %d size%s on the list",
              k.w, k.h, k.ow, k.oh, k.quality, (unsigned)k.flags, s_nWant, s_nWant == 1 ? "" : "s");
    AcquireSRWLockExclusive(&s_lock);
    for (int i = 0; i < s_nSpare; ++i)
        if (SameSize(s_spare[i].k, k) && SameRest(s_spare[i].k, k))
        {
            void* h = s_spare[i].handle;
            if (s_nGiven < MAX_INST) s_given[s_nGiven++] = s_spare[i];
            s_spare[i] = s_spare[--s_nSpare]; ++s_hits;
            int left = s_nSpare;
            ReleaseSRWLockExclusive(&s_lock);
            *handle = h;
            s_log("DLSS SPARES: a %ux%u -> %ux%u instance was asked for at %.1f s and handed over at once (%d so far, %d spare left)", k.w, k.h, k.ow, k.oh, NowMs() / 1000, s_hits, left);
            return NGX_OK;
        }
    ReleaseSRWLockExclusive(&s_lock);

    double t0 = NowMs();
    int r = o_CreateAny(list, a2, a3, a4, a5, a6);
    double ms = NowMs() - t0;
    if (r != NGX_OK) return r;
    AcquireSRWLockExclusive(&s_lock);
    if (!s_first) s_first = t0;
    UINT64 area = (UINT64)k.ow * k.oh;
    Want* w = FindWant(k);
    bool late = t0 - s_first > 5000, minor = area < s_largest;
    if (area > s_largest) s_largest = area;
    if (w)
    {   // a listed size that had to be made after all: none was ready (first session, or other settings than the spares')
        if (late && w->learned && ++w->seen > w->count && w->count < MAX_PER_SIZE) { w->count = w->seen; SaveLearned(); }
        s_log("DLSS SPARES: a %ux%u -> %ux%u instance had to be made at %.1f s, %.1f ms - no spare with these settings was ready", k.w, k.h, k.ow, k.oh, t0 / 1000, ms);
    }
    else if (late && minor)
    {   // a small view nobody listed, first needed in the middle of play: on the list from the next launch on
        Want* n = AddWant(k.w, k.h, k.ow, k.oh, k.quality, 1, true);
        if (n) { n->seen = 1; n->restChanges = 4; SaveLearned(); }   // restChanges: not made in this session any more
        s_log("DLSS SPARES: a %ux%u -> %ux%u instance (quality mode %d) was first made at %.1f s, %.1f ms on the calling thread - %s", k.w, k.h, k.ow, k.oh, k.quality,
              t0 / 1000, ms, n ? "noted in glidepath_dlss.txt, made ahead from the next launch on" : "the list is full");
    }
    else
    {
        s_log("DLSS: instance %ux%u -> %ux%u (quality mode %d, flags 0x%X) made in %.1f ms at %.1f s", k.w, k.h, k.ow, k.oh, k.quality, (unsigned)k.flags, ms, t0 / 1000);
        MakeSpares(list, p, k);
    }
    ReleaseSRWLockExclusive(&s_lock);
    return r;
}

static int h_Release(void* handle, void* a2, void* a3, void* a4, void* a5, void* a6)
{
    AcquireSRWLockExclusive(&s_lock);
    for (int i = 0; i < s_nGiven; ++i)
        if (s_given[i].handle == handle)
        {   // the caller lets one go (a settings change): it may ask again later, so that one can be made again
            Want* w = FindWant(s_given[i].k);
            if (w && w->made > 0 && SameRest(w->rest, s_given[i].k)) --w->made;
            s_given[i] = s_given[--s_nGiven];
            break;
        }
    ReleaseSRWLockExclusive(&s_lock);
    return o_ReleaseAny(handle, a2, a3, a4, a5, a6);
}
static void ReleaseSpares()
{
    AcquireSRWLockExclusive(&s_lock);
    int n = s_nSpare; void* h[MAX_INST];
    for (int i = 0; i < n; ++i) h[i] = s_spare[i].handle;
    s_nSpare = 0; s_nGiven = 0;
    for (int i = 0; i < s_nWant; ++i) { s_want[i].made = 0; s_want[i].restChanges = 0; s_want[i].seen = 0; }
    s_first = 0; s_largest = 0;
    ReleaseSRWLockExclusive(&s_lock);
    for (int i = 0; i < n; ++i) o_Release(h[i]);
    if (s_told) s_log("DLSS SPARES: the library is shutting down - %d made, %d handed over, %d never asked for and released", s_madeAll, s_hits, n);
}
static int h_Shutdown(void* a, void* b, void* c, void* d, void* e, void* f) { ReleaseSpares(); return o_Shutdown(a, b, c, d, e, f); }
static int h_Shutdown1(void* a, void* b, void* c, void* d, void* e, void* f) { ReleaseSpares(); return o_Shutdown1(a, b, c, d, e, f); }

// The export table read by hand: this runs while the library is being loaded.
static void* ExportOf(BYTE* base, const char* name)
{
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base; if (dos->e_magic != IMAGE_DOS_SIGNATURE) return NULL;
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew); if (nt->Signature != IMAGE_NT_SIGNATURE) return NULL;
    IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT]; if (!dir.VirtualAddress || !dir.Size) return NULL;
    IMAGE_EXPORT_DIRECTORY* ex = (IMAGE_EXPORT_DIRECTORY*)(base + dir.VirtualAddress);
    DWORD* names = (DWORD*)(base + ex->AddressOfNames); WORD* ords = (WORD*)(base + ex->AddressOfNameOrdinals); DWORD* funcs = (DWORD*)(base + ex->AddressOfFunctions);
    for (DWORD i = 0; i < ex->NumberOfNames; ++i)
        if (!strcmp((const char*)(base + names[i]), name))
        {
            DWORD rva = ords[i] < ex->NumberOfFunctions ? funcs[ords[i]] : 0;
            if (!rva || (rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size)) return NULL;   // none, or forwarded to another library
            return base + rva;
        }
    return NULL;
}
static void HookLibrary(BYTE* base)
{
    if (InterlockedExchange(&s_hooked, 1)) return;
    void* create = ExportOf(base, "NVSDK_NGX_D3D12_CreateFeature"); void* release = ExportOf(base, "NVSDK_NGX_D3D12_ReleaseFeature");
    void* down = ExportOf(base, "NVSDK_NGX_D3D12_Shutdown"); void* down1 = ExportOf(base, "NVSDK_NGX_D3D12_Shutdown1");
    // the two that end it first: without them a spare could outlive the library, so without them nothing is hooked
    bool ok = create && release && (down || down1);
    if (ok && down) ok = s_hook(down, (void*)h_Shutdown, (void**)&o_Shutdown);
    if (ok && down1) ok = s_hook(down1, (void*)h_Shutdown1, (void**)&o_Shutdown1);
    if (ok) ok = s_hook(release, (void*)h_Release, (void**)&o_ReleaseAny);
    if (ok) ok = s_hook(create, (void*)h_Create, (void**)&o_CreateAny);
    if (!ok) { s_off = true; InterlockedExchange(&s_hookFailed, 1); }
}
static bool IsNgx(const wchar_t* path, size_t n)
{
    static const wchar_t* const names[2] = { L"\\_nvngx.dll", L"\\nvngx.dll" };
    for (const wchar_t* nm : names) { size_t l = wcslen(nm); if (n > l && !_wcsnicmp(path + n - l, nm, l)) return true; }
    return false;
}
struct UStr { USHORT Length, MaximumLength; PWSTR Buffer; };
struct NotifyData { ULONG Flags; const UStr* FullDllName; const UStr* BaseDllName; PVOID DllBase; ULONG SizeOfImage; };
typedef VOID (CALLBACK* PFN_Notify)(ULONG reason, const NotifyData* data, PVOID ctx);
typedef LONG (NTAPI* PFN_Register)(ULONG, PFN_Notify, PVOID, PVOID*);
static VOID CALLBACK OnLoad(ULONG reason, const NotifyData* d, PVOID)
{
    if (reason != 1 || !d || !d->FullDllName || !d->FullDllName->Buffer || s_hooked) return;   // 1: loaded
    if (IsNgx(d->FullDllName->Buffer, d->FullDllName->Length / sizeof(wchar_t))) HookLibrary((BYTE*)d->DllBase);
}

// Is the fix doing anything? For the log's summary lines (0 = off or the library never loaded).
int DlssSparesState(int* made, int* handedOver)
{
    if (made) *made = s_madeAll; if (handedOver) *handedOver = s_hits;
    return s_hookFailed ? -1 : s_hooked ? 1 : 0;
}

void DlssSpareInit(const char* ini, PFN_Log log, PFN_Hook hook)
{
    if (GetPrivateProfileIntA("Fix", "DlssSpares", 0, ini) != 1) return;
    s_log = log; s_hook = hook;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_msPerTick = 1000.0 / (double)f.QuadPart;
    char list[512] = ""; GetPrivateProfileStringA("Fix", "DlssSpareList", "", list, sizeof(list), ini);
    ParseList(list, false);
    strcpy_s(s_file, ini); char* slash = strrchr(s_file, '\\'); if (!slash) slash = strrchr(s_file, '/');
    if (slash) slash[1] = 0; else s_file[0] = 0;
    strcat_s(s_file, "glidepath_dlss.txt");
    int listed = s_nWant;
    FILE* fl = NULL;
    if (!fopen_s(&fl, s_file, "r") && fl)
    {
        char text[2048]; size_t n = fread(text, 1, sizeof(text) - 1, fl); text[n] = 0; fclose(fl);
        ParseList(text, true);
    }
    PVOID cookie = NULL;
    PFN_Register reg = (PFN_Register)GetProcAddress(GetModuleHandleA("ntdll.dll"), "LdrRegisterDllNotification");
    LONG st = reg ? reg(0, OnLoad, NULL, &cookie) : -1;
    HMODULE have = GetModuleHandleW(L"_nvngx.dll"); if (!have) have = GetModuleHandleW(L"nvngx.dll");
    if (have) HookLibrary((BYTE*)have);
    char sizes[300]; int at = 0; sizes[0] = 0;
    for (int i = 0; i < s_nWant; ++i) at += _snprintf_s(sizes + at, sizeof(sizes) - at, _TRUNCATE, "%s%ux%u -> %ux%u x%d", at ? ", " : "", s_want[i].w, s_want[i].h, s_want[i].ow, s_want[i].oh, s_want[i].count);
    log("DLSS SPARES: [Fix] DlssSpares = 1 - %d size%s from the ini, %d learned in earlier sessions%s%s | NVIDIA's DLSS library %s", listed, listed == 1 ? "" : "s", s_nWant - listed,
        at ? ": " : "", sizes, s_hookFailed ? "couldn't be hooked - off" : have ? "is loaded and hooked" : st == 0 ? "is hooked when the game or a mod loads it" : "can't be watched for - off");
}
