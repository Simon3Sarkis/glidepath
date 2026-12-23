// ============================================================================
//  uecon.cpp - EXPERIMENTAL: Unreal console variables set after startup
// ----------------------------------------------------------------------------
//  Some console variables can't go in Engine.ini: the engine reads that file
//  before the module that owns the variable has registered it, keeps the
//  value as text, and when the module registers it as a number it stops the
//  game ("can't be replaced with the new one of different type"). Townfall
//  does exactly that with wp.Runtime.OverrideRuntimeSpatialHashLoadingRange.
//
//  This sets such variables the way the game's own console would, once they
//  exist: it finds the engine's console manager and its FindConsoleVariable
//  through addresses taken from the game's PDB (tools/find_console.py writes
//  them into glidepath.ini), checks a couple of times a second until the
//  variable is registered, then calls its Set once.
//
//  glidepath.ini:
//    [UE.Symbols]                    ; for one exact build of the game's exe
//    ExeSize = 173128704
//    ConsoleManager = 0x9CFC910      ; IConsoleManager::Singleton (a pointer)
//    FindConsoleVariable = 0x191016C ; FConsoleManager::FindConsoleVariable
//    SetFunctions = 0x1F11324,0x190DC94  ; FConsoleVariable(Ref)<T>::Set
//    [UE.Console]
//    wp.Runtime.OverrideRuntimeSpatialHashLoadingRange = 1000000
//
//  A different exe (a game update) and anything that doesn't match switches
//  this off with a log line; every call into the game is guarded.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "third_party/minhook/include/MinHook.h"

// ----------------------------------------------------------------------------
// Console COMMANDS ([UE.Commands]) need the game thread and a world: some
// "variables" are really commands with arguments (Townfall:
// wp.Runtime.OverrideRuntimeSpatialHashLoadingRange -grid=N -range=R). They run
// from inside UWorld::Tick (hooked at its PDB address), once per new game world
// that uses World Partition, DelayTicks frames after it first ticks.
//   [UE.Symbols] WorldTick, ProcessConsoleInput, GWarn, IsGameWorld,
//                GetWorldPartition (RVAs)
//   [UE.Commands] Run = <command line>      (one per line, several allowed)
//                 DelayTicks = 60
// ----------------------------------------------------------------------------
typedef void (__fastcall* PFN_WorldTick)(void* world, int tickType, float dt);
typedef bool (__fastcall* PFN_ProcessInput)(void* mgr, const wchar_t* input, void* ar, void* world);
typedef bool (__fastcall* PFN_WorldBool)(void* world);
typedef void* (__fastcall* PFN_WorldPtr)(void* world);

static wchar_t  s_cmds[8][256]; static int s_nCmds;
static int      s_delayTicks = 60;
static UINT_PTR s_worldTick, s_procInput, s_gwarn, s_isGame, s_getWP;
static PFN_WorldTick o_WorldTick;
struct WorldSeen { void* w; int ticks; bool done; };
static WorldSeen s_worlds[8];

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log;
#define CLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

typedef void* (__fastcall* PFN_FindCVar)(void* self, const wchar_t* name, bool track);
typedef void (__fastcall* PFN_Set)(void* self, const wchar_t* value, unsigned flags, unsigned long long tag);

static const unsigned ECVF_SetBySystemSettingsIni = 0x04000000;   // the same priority Engine.ini would have had

struct Entry { char name[160]; char value[64]; bool done; };
static Entry s_entries[16];
static int   s_n;
static UINT_PTR s_base;
static UINT_PTR s_mgr, s_find;
static UINT_PTR s_set[8]; static int s_nSet;

static UINT_PTR Hex(const char* s) { return (UINT_PTR)_strtoui64(s, NULL, 0); }

// Guarded calls into the game (no C++ objects in these: __try).
static void* SafeFind(const wchar_t* name)
{
    __try
    {
        void* mgr = *(void**)(s_base + s_mgr);
        if (!mgr) return NULL;
        return ((PFN_FindCVar)(s_base + s_find))(mgr, name, false);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return (void*)-1; }
}

static int SafeSet(void* cvar, const wchar_t* value)
{
    __try
    {
        void** vt = *(void***)cvar;
        for (int i = 0; i < 64; ++i)
            for (int k = 0; k < s_nSet; ++k)
                if ((UINT_PTR)vt[i] == s_base + s_set[k])
                {
                    ((PFN_Set)vt[i])(cvar, value, ECVF_SetBySystemSettingsIni, 0);   // tag: NAME_None
                    return i;
                }
        return -1;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -2; }
}

static void* SafeManager()
{
    __try { return *(void**)(s_base + s_mgr); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return (void*)-1; }
}

static DWORD WINAPI ConsoleThread(LPVOID)
{
    int left = s_n;
    bool controlDone = false;
    for (int tries = 0; left > 0 && tries < 1200; ++tries)   // up to 10 minutes
    {
        Sleep(500);
        // a control: r.VSync is registered in every UE game from the start; if it
        // isn't found either, the lookup itself is wrong, not the variable's timing
        if (!controlDone)
        {
            void* mgr = SafeManager();
            if (mgr && mgr != (void*)-1)
            {
                void* vs = SafeFind(L"r.VSync");
                CLOG("UE CONSOLE: console manager at %p; control lookup r.VSync -> %p%s", mgr, vs,
                     vs == (void*)-1 ? " (crashed)" : vs ? "" : " (NOT FOUND - the lookup isn't working)");
                controlDone = true;
            }
            else if (tries % 10 == 0) CLOG("UE CONSOLE: console manager not created yet (%p)", mgr);
        }
        if (tries && tries % 30 == 0)
            for (int i = 0; i < s_n; ++i)
                if (!s_entries[i].done) CLOG("UE CONSOLE: %s still not registered after %.0f s", s_entries[i].name, tries * 0.5);
        for (int i = 0; i < s_n; ++i)
        {
            Entry& e = s_entries[i];
            if (e.done) continue;
            wchar_t wname[160], wval[64];
            MultiByteToWideChar(CP_UTF8, 0, e.name, -1, wname, 160);
            MultiByteToWideChar(CP_UTF8, 0, e.value, -1, wval, 64);
            void* cv = SafeFind(wname);
            if (cv == (void*)-1) { CLOG("UE CONSOLE: looking up %s crashed - stopped", e.name); return 0; }
            if (!cv) continue;   // not registered yet
            int slot = SafeSet(cv, wval);
            e.done = true; --left;
            if (slot >= 0) CLOG("UE CONSOLE: %s = %s set (%.1f s after start, Set at vtable slot %d)", e.name, e.value, tries * 0.5 + 0.5, slot);
            else CLOG("UE CONSOLE: %s found but its Set isn't one of SetFunctions (%d) - not set", e.name, slot);
        }
    }
    if (left) CLOG("UE CONSOLE: %d variable(s) never appeared in 10 minutes", left);
    return 0;
}

// Guarded: is this a game world with World Partition? 1 yes, 0 no, -1 crashed.
static int SafeWorldCheck(void* w, bool* isGame, bool* hasWP)
{
    __try
    {
        *isGame = ((PFN_WorldBool)(s_base + s_isGame))(w);
        *hasWP = ((PFN_WorldPtr)(s_base + s_getWP))(w) != NULL;
        return *isGame && *hasWP;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// Guarded: one console command in world `w`. 1 handled, 0 not, -1 crashed.
static int SafeRun(void* w, const wchar_t* cmd)
{
    __try
    {
        void* mgr = *(void**)(s_base + s_mgr);
        void* ar = *(void**)(s_base + s_gwarn);
        if (!mgr || !ar) return 0;
        return ((PFN_ProcessInput)(s_base + s_procInput))(mgr, cmd, ar, w) ? 1 : 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static void __fastcall h_WorldTick(void* w, int tickType, float dt)
{
    o_WorldTick(w, tickType, dt);
    // per world: count its ticks, run the commands once after DelayTicks
    WorldSeen* ws = NULL;
    for (auto& s : s_worlds) if (s.w == w) { ws = &s; break; }
    if (!ws)
    {
        for (auto& s : s_worlds) if (!s.w || s.done) { s = { w, 0, false }; ws = &s; break; }
        if (!ws) return;
    }
    if (ws->done || ++ws->ticks < s_delayTicks) return;
    ws->done = true;
    bool isGame = false, hasWP = false;
    int ok = SafeWorldCheck(w, &isGame, &hasWP);
    if (ok <= 0)
    {
        CLOG("UE COMMANDS: world %p skipped (%s)", w, ok < 0 ? "check crashed" : !isGame ? "not a game world" : "no World Partition");
        return;
    }
    for (int i = 0; i < s_nCmds; ++i)
    {
        int r = SafeRun(w, s_cmds[i]);
        char c[256]; WideCharToMultiByte(CP_UTF8, 0, s_cmds[i], -1, c, sizeof(c), NULL, NULL);
        CLOG("UE COMMANDS: world %p, %d ticks in: \"%s\" -> %s", w, ws->ticks, c,
             r > 0 ? "handled" : r == 0 ? "NOT handled (unknown command?)" : "CRASHED (caught)");
    }
}

static DWORD WINAPI CommandHookThread(LPVOID)
{
    void* target = (void*)(s_base + s_worldTick);
    MH_STATUS st = MH_ERROR_NOT_INITIALIZED;
    for (int i = 0; i < 100 && st == MH_ERROR_NOT_INITIALIZED; ++i)   // Glidepath initializes MinHook on its own thread
    {
        st = MH_CreateHook(target, (void*)h_WorldTick, (void**)&o_WorldTick);
        if (st == MH_ERROR_NOT_INITIALIZED) Sleep(100);
    }
    if (st == MH_OK) st = MH_EnableHook(target);
    CLOG("UE COMMANDS: UWorld::Tick (+0x%llX) %s - %d command(s), %d ticks into each new game world",
         (unsigned long long)s_worldTick, st == MH_OK ? "hooked" : MH_StatusToString(st), s_nCmds, s_delayTicks);
    return 0;
}

// ============================================================================
//  LIVE (signature, no PDB): the game's real console variables, read while it
//  runs ([UE.Live]). Finds IConsoleManager::Singleton through the code that
//  creates it (the byte pattern and the layout below were worked out by Lyall's
//  WukongTweak, MIT: github.com/Lyall/WukongTweak), checks the object layout on
//  r.VSync before trusting it, then:
//   - writes every variable, its value and who set it (Scalability, Engine.ini,
//     code, console...) to glidepath_cvars.txt, DumpAfter seconds in, then
//     every DumpEvery seconds; each later pass logs what changed ("UE LIVE: ...")
//   - [UE.Live.Set] name = value: set with the console's priority once the
//     variable exists, checked again at every pass (the game re-setting it is
//     logged and undone)
//  Every read of game memory is guarded; a layout that doesn't check out turns
//  the whole thing off with a log line.
// ============================================================================
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>

enum { VT_GetFlags = 3, VT_AsVariable = 5, VT_IsBool = 6, VT_IsInt = 7, VT_IsFloat = 8, VT_IsString = 9,
       VT_AsInt = 11, VT_AsFloat = 12, VT_AsString = 13, VT_AsCommand = 14, VT_Set = 16, VT_GetBool = 17, VT_GetInt = 18, VT_GetFloat = 19 };
static const unsigned ECVF_SetByConsole = 0x09000000;
static const unsigned ECVF_RenderThreadSafe = 0x20;
// GLIDEPATH 0.6.9: a plain variable (TAutoConsoleVariable) keeps two copies of its value - [0] for the game thread,
// [1] for every other thread. Set() writes [0] and only refreshes [1] when it runs on the game thread, and GetInt /
// GetFloat on any other thread read [1]. This thread is neither, so reads go through AsInt / AsFloat (the copies;
// NULL for reference variables, whose value is the engine's own global) and a set copies [0] to [1] itself, as the
// engine does on the game thread for a variable that isn't render-thread-safe. (Wukong run 45: three gswc.* sets read
// back 0 and were logged as "changed back by the game" while the game thread had the new values all along.)

static UINT_PTR s_liveSingleton;            // address of IConsoleManager::Singleton (a pointer)
static int      s_liveAfter = 0, s_liveEvery = 0;
static bool     s_liveWrite = false;   // a list is wanted (DumpAfter / DumpEvery above 0)
static char     s_liveOut[MAX_PATH];
struct LiveSet { char name[160]; char value[96]; wchar_t wname[160]; wchar_t wvalue[96]; int state; int sets; };   // 0 waiting, 1 set
static LiveSet  s_liveSet[32]; static int s_nLiveSet;

static const char* SetByName(unsigned f)
{
    switch (f >> 24)
    {
    case 0: return "default"; case 1: return "scalability"; case 2: return "game setting"; case 3: return "project setting";
    case 4: return "Engine.ini"; case 5: return "device profile"; case 6: return "ConsoleVariables.ini";
    case 7: return "command line"; case 8: return "code"; case 9: return "console";
    default: return "?";
    }
}

typedef void* (__fastcall* PFN_Obj)(void*);
typedef bool  (__fastcall* PFN_Bool)(void*);
typedef int   (__fastcall* PFN_Int)(void*);
typedef unsigned (__fastcall* PFN_Flags)(void*);
typedef float (__fastcall* PFN_Float)(void*);
typedef void  (__fastcall* PFN_Set2)(void*, const wchar_t*, unsigned, unsigned long long);

static inline void** VT(void* o) { return *(void***)o; }

// Pattern scan of the exe's mapped image (first match).
static UINT_PTR ScanImage(const char* sig)
{
    int pat[128]; int n = 0;
    for (const char* c = sig; *c && n < 128; )
    {
        while (*c == ' ') ++c;
        if (!*c) break;
        if (*c == '?') { pat[n++] = -1; while (*c == '?') ++c; }
        else { pat[n++] = (int)strtoul(c, (char**)&c, 16); }
    }
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    {
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        BYTE* p = base + sec[i].VirtualAddress;
        SIZE_T len = sec[i].Misc.VirtualSize;
        if (len < (SIZE_T)n) continue;
        // only committed, readable pages
        MEMORY_BASIC_INFORMATION mbi;
        BYTE* q = p; BYTE* end = p + len;
        while (q < end && VirtualQuery(q, &mbi, sizeof(mbi)))
        {
            BYTE* rs = (BYTE*)mbi.BaseAddress; BYTE* re = rs + mbi.RegionSize; if (re > end) re = end;
            bool ok = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && mbi.Protect != 0;
            if (ok)
                for (BYTE* x = (q > rs ? q : rs); x + n <= re; ++x)
                {
                    if (*x != (BYTE)pat[0]) continue;
                    int j = 1;
                    while (j < n && (pat[j] < 0 || x[j] == (BYTE)pat[j])) ++j;
                    if (j == n) return (UINT_PTR)x;
                }
            q = re;
        }
    }
    return 0;
}

// The console manager's TMap<FString, IConsoleObject*> sits 8 bytes in.
// TSparseArray: TArray {Data, Num, Max} @0, TBitArray {4 inline dwords, Secondary, NumBits, MaxBits} @16.
// Element (TSetElement): FString {Data, Num, Max} @0, value @16, hash links @24: 32 bytes.
struct RawEntry { const wchar_t* name; int nameLen; void* obj; };

// 0.7.7: the list is read without the console manager's lock, so the game thread may be growing it meanwhile:
// an entry is used only if its object's vtable (and the slots called) lie in the game's exe, never garbage
static bool InImage(const void* p)
{
    static BYTE* lo = NULL; static BYTE* hi = NULL;
    if (!lo)
    {
        BYTE* b = (BYTE*)GetModuleHandleA(NULL);
        IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(b + ((IMAGE_DOS_HEADER*)b)->e_lfanew);
        hi = b + nt->OptionalHeader.SizeOfImage; lo = b;
    }
    return (const BYTE*)p >= lo && (const BYTE*)p < hi;
}
static bool PlausibleObj(void* o)
{
    __try
    {
        void** vt = *(void***)o;
        if (!InImage(vt)) return false;
        for (int k = 0; k <= VT_GetFloat; ++k) if (!InImage(vt[k])) return false;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static int SafeEntries(RawEntry* out, int cap)
{
    __try
    {
        BYTE* mgr = *(BYTE**)s_liveSingleton;
        if (!mgr) return 0;
        BYTE* map = mgr + 8;
        BYTE* data = *(BYTE**)map; int num = *(int*)(map + 8);
        unsigned* bits = *(unsigned**)(map + 32); if (!bits) bits = (unsigned*)(map + 16);
        int numBits = *(int*)(map + 40);
        if (!data || num <= 0 || num > 200000 || numBits < num) return -1;
        int k = 0;
        for (int i = 0; i < num && k < cap; ++i)
        {
            if (!(bits[i >> 5] & (1u << (i & 31)))) continue;
            BYTE* e = data + (SIZE_T)i * 32;
            const wchar_t* nm = *(const wchar_t**)e; int nl = *(int*)(e + 8); void* obj = *(void**)(e + 16);
            if (!nm || nl <= 1 || nl > 512 || !obj || !PlausibleObj(obj)) continue;
            out[k].name = nm; out[k].nameLen = nl - 1; out[k].obj = obj; ++k;
        }
        return k;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -2; }
}

// One variable's value as text; 0 = not a variable (a command), -1 = crashed.
static int SafeValue(void* o, char* out, size_t n, unsigned* flags)
{
    __try
    {
        void** vt = VT(o);
        if (((PFN_Obj)vt[VT_AsCommand])(o)) return 0;
        if (!((PFN_Obj)vt[VT_AsVariable])(o)) return 0;
        *flags = ((PFN_Flags)vt[VT_GetFlags])(o);
        if (((PFN_Bool)vt[VT_IsBool])(o)) _snprintf_s(out, n, _TRUNCATE, "%d", ((PFN_Bool)vt[VT_GetBool])(o) ? 1 : 0);
        else if (((PFN_Bool)vt[VT_IsInt])(o))
        {
            int* d = (int*)((PFN_Obj)vt[VT_AsInt])(o);   // the game thread's copy; NULL for a reference variable
            _snprintf_s(out, n, _TRUNCATE, "%d", d ? d[0] : ((PFN_Int)vt[VT_GetInt])(o));
        }
        else if (((PFN_Bool)vt[VT_IsFloat])(o))
        {
            float* d = (float*)((PFN_Obj)vt[VT_AsFloat])(o);
            _snprintf_s(out, n, _TRUNCATE, "%g", d ? d[0] : ((PFN_Float)vt[VT_GetFloat])(o));
        }
        else if (((PFN_Bool)vt[VT_IsString])(o))
        {
            BYTE* d = (BYTE*)((PFN_Obj)vt[VT_AsString])(o);   // TConsoleVariableData<FString>: ShadowedValue[0] = FString
            const wchar_t* w = d ? *(const wchar_t**)d : NULL;
            int wl = d ? *(int*)(d + 8) : 0;
            if (w && wl > 0 && wl < 2048) { out[0] = '"'; int m = WideCharToMultiByte(CP_UTF8, 0, w, wl - 1, out + 1, (int)n - 3, NULL, NULL); out[1 + m] = '"'; out[2 + m] = 0; }
            else _snprintf_s(out, n, _TRUNCATE, "(text)");
        }
        else _snprintf_s(out, n, _TRUNCATE, "?");
        return 1;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// The layout check on r.VSync (an int every UE game registers early): 1 ok, 0 wrong, -1 crashed.
static int SafeSelfTest(void* o, char* why, size_t n)
{
    __try
    {
        void** vt = VT(o);
        if (((PFN_Obj)vt[VT_AsVariable])(o) != o) { _snprintf_s(why, n, _TRUNCATE, "AsVariable isn't itself"); return 0; }
        if (!((PFN_Bool)vt[VT_IsInt])(o) || ((PFN_Bool)vt[VT_IsFloat])(o)) { _snprintf_s(why, n, _TRUNCATE, "not an int"); return 0; }
        int v = ((PFN_Int)vt[VT_GetInt])(o);
        int* d = (int*)((PFN_Obj)vt[VT_AsInt])(o);
        if (v < 0 || v > 1 || (d && *d != v)) { _snprintf_s(why, n, _TRUNCATE, "value %d / data %d", v, d ? *d : -99); return 0; }
        unsigned f = ((PFN_Flags)vt[VT_GetFlags])(o);
        _snprintf_s(why, n, _TRUNCATE, "r.VSync = %d (set by %s)", v, SetByName(f));
        return 1;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { _snprintf_s(why, n, _TRUNCATE, "crashed"); return -1; }
}

static int SafeLiveSet(void* o, const wchar_t* v)
{
    __try { ((PFN_Set2)VT(o)[VT_Set])(o, v, ECVF_SetByConsole, 0); return 1; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// After a set from this thread: copy the game thread's value to the other threads' copy. 1 copied, 0 nothing to copy
// (a reference variable, text, or already equal), 2 render-thread-safe (the render thread's copy is the engine's to
// update - not touched; such a variable belongs in [UE.SystemSettings]), -1 crashed.
//
// GLIDEPATH 0.6.9: a REFERENCE variable (FAutoConsoleVariableRef - all the s.* streaming slices) has the same trap the
// other way round. Its object keeps the pointer to the engine's own global at +0x60 and its console value at +0x68;
// Set() writes +0x68, then copies it to the global only if IsInGameThread() (UE5.0 OnCVarChange; Wukong exe+0xCA3D100
// calls IsInGameThread at exe+0xCA70190 and skips the copy otherwise). Run 57 proved it: the console said
// s.LevelStreamingComponentsRegistrationGranularity 1 and ActorsUpdateTimeLimit 1.5, while AddToWorld (which reads
// the globals exe+0x1D04D34C / +0x1D04D344) still registered 10 components a step and ran 5 ms a call - the defaults.
// So copy it ourselves, as the engine does on the game thread for a variable that isn't render-thread-safe. Only when
// the layout checks out: +0x60 points at writable memory inside the exe and +0x68 holds exactly the value Get returns.
// 3 = the game's global written (*was = its old bits).
static bool InExeWritable(void* p)
{
    static UINT_PTR lo, hi;
    if (!lo)
    {
        BYTE* b = (BYTE*)GetModuleHandleA(NULL);
        IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(b + ((IMAGE_DOS_HEADER*)b)->e_lfanew);
        lo = (UINT_PTR)b; hi = lo + nt->OptionalHeader.SizeOfImage;
    }
    if ((UINT_PTR)p < lo || (UINT_PTR)p + 4 > hi || ((UINT_PTR)p & 3)) return false;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(p, &mi, sizeof(mi)) || mi.State != MEM_COMMIT) return false;
    return (mi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) && !(mi.Protect & PAGE_GUARD);
}

static int SafeLiveMirror(void* o, LONG* was = NULL)
{
    __try
    {
        void** vt = VT(o);
        bool isInt = ((PFN_Bool)vt[VT_IsInt])(o), isFloat = !isInt && ((PFN_Bool)vt[VT_IsFloat])(o);
        void* d = isInt ? ((PFN_Obj)vt[VT_AsInt])(o) : isFloat ? ((PFN_Obj)vt[VT_AsFloat])(o) : NULL;
        if (!d && (isInt || isFloat))   // a reference variable
        {
            volatile LONG* ref = *(volatile LONG**)((BYTE*)o + 0x60);
            LONG main = *(LONG*)((BYTE*)o + 0x68);
            LONG got;
            if (isInt) got = ((PFN_Int)vt[VT_GetInt])(o);
            else { float fv = ((PFN_Float)vt[VT_GetFloat])(o); memcpy(&got, &fv, 4); }
            if (got != main || !InExeWritable((void*)ref)) return 0;
            if (((PFN_Flags)vt[VT_GetFlags])(o) & ECVF_RenderThreadSafe) return 2;
            if (was) *was = *ref;
            if (*ref == main) return 0;
            InterlockedExchange(ref, main);
            return 3;
        }
        if (!d) return 0;
        if (((PFN_Flags)vt[VT_GetFlags])(o) & ECVF_RenderThreadSafe) return 2;
        volatile LONG* c = (volatile LONG*)d;   // int and float are both 4 bytes: copy the bits
        if (c[1] == c[0]) return 0;
        InterlockedExchange(&c[1], c[0]);
        return 1;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// 0.7.7: a Set runs the variable's change callbacks on the calling thread, and those expect the game thread. When the
// game thread's per-frame call is hooked (preload.cpp - [Preload] or [Diagnostics] Diagnose on), the set is made
// there; otherwise from this thread as before.
static volatile LONG s_gtSeen;
static void* volatile s_gtObj;
static const wchar_t* volatile s_gtVal;
static volatile LONG s_gtResult;
static HANDLE s_gtDone;
void UeConGameFrame()   // preload.cpp, game thread, once a frame
{
    if (!s_gtSeen) InterlockedExchange(&s_gtSeen, 1);
    void* o = InterlockedExchangePointer((void* volatile*)&s_gtObj, NULL);
    if (!o) return;
    s_gtResult = SafeLiveSet(o, s_gtVal);
    SetEvent(s_gtDone);
}
enum { SET_LATER = -3 };
static int LiveSetGame(void* o, const wchar_t* v, bool* onGame)
{
    *onGame = false;
    if (!s_gtSeen || !s_gtDone) return SafeLiveSet(o, v);
    s_gtVal = v;
    ResetEvent(s_gtDone);
    InterlockedExchangePointer((void* volatile*)&s_gtObj, o);
    if (WaitForSingleObject(s_gtDone, 3000) != WAIT_OBJECT_0)
    {
        // the game thread hasn't come by (a long load): taken back and tried again on the next pass
        if (InterlockedCompareExchangePointer((void* volatile*)&s_gtObj, NULL, o) == o) return SET_LATER;
        WaitForSingleObject(s_gtDone, INFINITE);   // it took it just now
    }
    *onGame = true;
    return s_gtResult;
}

static bool SameValue(const char* have, const char* want)
{
    if (!_stricmp(have, want)) return true;
    char* e1; char* e2;
    double a = strtod(have, &e1), b = strtod(want, &e2);
    if (*e1 || *e2) return false;
    return fabs(a - b) <= 1e-4 * (fabs(b) > 1 ? fabs(b) : 1);
}

static DWORD WINAPI LiveThread(LPVOID)
{
    // the singleton: the cmp [rip+disp32], 0 of the code that creates it (disp at +7, ends 12 bytes in)
    UINT_PTR hit = ScanImage("48 83 ?? ?? 48 83 3D ?? ?? ?? ?? 00 0F 85 ?? ?? ?? ?? B9 ?? ?? ?? ?? 48 89 ?? ?? ?? E8 ?? ?? ?? ?? 48 ?? ?? 48 ?? ??");
    if (!hit) { CLOG("UE LIVE: off - the console manager's code wasn't found (a different game or engine build)"); return 0; }
    s_liveSingleton = hit + 12 + *(int*)(hit + 7);
    UINT_PTR base = (UINT_PTR)GetModuleHandleA(NULL);
    CLOG("UE LIVE: console manager pointer at exe+0x%llX (code at exe+0x%llX)",
         (unsigned long long)(s_liveSingleton - base), (unsigned long long)(hit - base));

    static RawEntry ents[60000];
    int n = 0;
    for (int t = 0; t < 600; ++t)   // up to 5 minutes for the variables to register
    {
        Sleep(500);
        n = SafeEntries(ents, 60000);
        if (n < 0) { CLOG("UE LIVE: off - the variable list didn't read (%d)", n); return 0; }
        if (n > 1000) break;
    }
    if (n <= 1000) { CLOG("UE LIVE: off - only %d variables after 5 minutes", n); return 0; }
    void* vs = NULL;
    for (int i = 0; i < n && !vs; ++i)
        if (ents[i].nameLen == 7 && !_wcsnicmp(ents[i].name, L"r.VSync", 7)) vs = ents[i].obj;
    char why[128];
    int st = vs ? SafeSelfTest(vs, why, sizeof(why)) : 0;
    if (st <= 0) { CLOG("UE LIVE: off - the layout check failed (%s)", vs ? why : "r.VSync not in the list"); return 0; }
    CLOG("UE LIVE: %d console entries, layout checked (%s)", n, why);

    std::unordered_map<std::string, std::string> prev;
    bool first = true;
    DWORD start = GetTickCount();
    for (;;)
    {
        // [UE.Live.Set]: every 2 s until each is set, then at every pass
        for (int w = 0; w < 1000; ++w)
        {
            bool pending = false;
            for (int i = 0; i < s_nLiveSet; ++i) pending |= s_liveSet[i].state == 0;
            DWORD el = (GetTickCount() - start) / 1000;
            bool dumpDue = !s_liveWrite ? el >= 300 : first ? el >= (DWORD)s_liveAfter : (s_liveEvery > 0 && el >= (DWORD)s_liveAfter);
            if ((dumpDue || !s_liveWrite) && !pending) break;
            if (pending || dumpDue)
            {
                n = SafeEntries(ents, 60000);
                for (int i = 0; i < s_nLiveSet && n > 0; ++i)
                {
                    LiveSet& L = s_liveSet[i];
                    size_t ln = wcslen(L.wname);
                    for (int k = 0; k < n; ++k)
                    {
                        if ((size_t)ents[k].nameLen != ln || _wcsnicmp(ents[k].name, L.wname, ln)) continue;
                        char have[256]; unsigned f = 0;
                        if (SafeValue(ents[k].obj, have, sizeof(have), &f) <= 0) { if (!L.state) CLOG("UE LIVE: %s is not a variable - not set", L.name); L.state = 1; break; }
                        if (SameValue(have, L.value))
                        {
                            LONG was = 0;   // the console says so - make sure the game's own variable does too
                            int mi = SafeLiveMirror(ents[k].obj, &was);
                            if (!L.state || mi == 3)
                                CLOG("UE LIVE: %s already %s (set by %s)%s", L.name, have, SetByName(f),
                                     mi == 3 ? " - but the game's own variable wasn't: written now" : "");
                            L.state = 1; break;
                        }
                        bool onGame = false;
                        int r = LiveSetGame(ents[k].obj, L.wvalue, &onGame);
                        if (r == SET_LATER) break;   // state stays 0: next pass
                        LONG was = 0;
                        int mi = r > 0 ? SafeLiveMirror(ents[k].obj, &was) : 0;
                        char now[256]; unsigned f2 = 0; SafeValue(ents[k].obj, now, sizeof(now), &f2);
                        char refTxt[96] = "";
                        if (mi == 3)
                        {
                            float wf; memcpy(&wf, &was, 4);
                            _snprintf_s(refTxt, sizeof(refTxt), _TRUNCATE, " - the game's own variable written (it held %d / %g)", (int)was, wf);
                        }
                        CLOG("UE LIVE: %s %s -> %s (was %s, set by %s; now set by %s)%s%s%s%s", L.name, L.sets ? "changed back by the game:" : "set:",
                             now, have, SetByName(f), SetByName(f2), onGame ? "" : " [not on the game thread]", r < 0 ? " - Set CRASHED (caught)" : "",
                             mi == 2 ? " - render-thread-safe: the render thread keeps its old copy until the game sets it; put this one in [UE.SystemSettings]"
                             : mi < 0 ? " - copy to other threads CRASHED (caught)" : "", refTxt);
                        L.state = 1; ++L.sets;
                        break;
                    }
                }
            }
            if (dumpDue) break;
            Sleep(2000);
        }

        if (!s_liveWrite) return 0;   // no list wanted (DumpAfter = 0): done once ours are set

        // a pass: every variable, sorted, to the file; changes since the last pass to the log
        n = SafeEntries(ents, 60000);
        if (n > 0)
        {
            std::vector<std::pair<std::string, std::string>> rows;
            rows.reserve(n);
            int changes = 0;
            std::unordered_map<std::string, std::string> cur;
            for (int k = 0; k < n; ++k)
            {
                char nm[520]; int m = WideCharToMultiByte(CP_UTF8, 0, ents[k].name, ents[k].nameLen, nm, sizeof(nm) - 1, NULL, NULL); nm[m] = 0;
                char v[300]; unsigned f = 0;
                int r = SafeValue(ents[k].obj, v, sizeof(v), &f);
                if (r == 0) { rows.emplace_back(nm, "(command)"); continue; }   // commands too: what the build can run
                if (r < 0) continue;
                char line[400]; _snprintf_s(line, sizeof(line), _TRUNCATE, "%s ; %s", v, SetByName(f));
                cur[nm] = v;
                rows.emplace_back(nm, line);
                if (!first)
                {
                    auto it = prev.find(nm);
                    if (it != prev.end() && it->second != v && changes++ < 150)
                        CLOG("UE LIVE: changed: %s %s -> %s (set by %s)", nm, it->second.c_str(), v, SetByName(f));
                }
            }
            std::sort(rows.begin(), rows.end());
            FILE* fp = NULL;
            if (!fopen_s(&fp, s_liveOut, "wb") && fp)
            {
                fprintf(fp, "; Glidepath: the game's console variables %lu s after Glidepath started, %d of them. value ; who set it last\r\n",
                        (GetTickCount() - start) / 1000 + 0, (int)rows.size());
                for (auto& r : rows) fprintf(fp, "%s = %s\r\n", r.first.c_str(), r.second.c_str());
                fclose(fp);
            }
            CLOG("UE LIVE: %d variables written to glidepath_cvars.txt%s", (int)rows.size(),
                 first ? "" : changes ? "" : " (none changed since the last pass)");
            if (changes > 150) CLOG("UE LIVE: ... and %d more changes", changes - 150);
            prev.swap(cur);
            for (int i = 0; i < s_nLiveSet; ++i)   // check ours again at the next pass
            {
                auto it = prev.find(s_liveSet[i].name);
                if (it != prev.end() && !SameValue(it->second.c_str(), s_liveSet[i].value)) s_liveSet[i].state = 0;
            }
        }
        first = false;
        if (s_liveEvery <= 0) break;
        Sleep((DWORD)s_liveEvery * 1000);
    }
    return 0;
}

static void LiveInit(const char* ini)
{
    if (!GetPrivateProfileIntA("UE.Live", "Enabled", 0, ini)) return;
    s_liveAfter = GetPrivateProfileIntA("UE.Live", "DumpAfter", 0, ini);   // GLIDEPATH 0.8.1: 0 = no list (until 0.8.0 it was still written, 5 s in)
    s_liveEvery = GetPrivateProfileIntA("UE.Live", "DumpEvery", 0, ini);
    s_liveWrite = s_liveAfter > 0 || s_liveEvery > 0;
    if (s_liveAfter < 5) s_liveAfter = 5;
    if (s_liveEvery > 0 && s_liveEvery < 10) s_liveEvery = 10;
    strncpy_s(s_liveOut, ini, _TRUNCATE);
    char* slash = strrchr(s_liveOut, '\\'); if (!slash) slash = strrchr(s_liveOut, '/');
    if (slash) slash[1] = 0; else s_liveOut[0] = 0;
    strncat_s(s_liveOut, "glidepath_cvars.txt", _TRUNCATE);
    static char sec[8192];
    DWORD len = GetPrivateProfileSectionA("UE.Live.Set", sec, sizeof(sec), ini);
    for (char* p = sec; len && *p && s_nLiveSet < 32; p += strlen(p) + 1)
    {
        if (*p == ';' || *p == '#') continue;
        const char* eq = strchr(p, '=');
        if (!eq) continue;
        LiveSet& e = s_liveSet[s_nLiveSet];
        size_t kn = (size_t)(eq - p);
        while (kn && (p[kn - 1] == ' ' || p[kn - 1] == '\t')) --kn;
        if (!kn || kn >= sizeof(e.name)) continue;
        memcpy(e.name, p, kn); e.name[kn] = 0;
        const char* v = eq + 1; while (*v == ' ' || *v == '\t') ++v;
        strncpy_s(e.value, sizeof(e.value), v, _TRUNCATE);
        char* sc = strchr(e.value, ';'); if (sc) *sc = 0;
        for (size_t z = strlen(e.value); z && (e.value[z - 1] == ' ' || e.value[z - 1] == '\t'); --z) e.value[z - 1] = 0;
        MultiByteToWideChar(CP_UTF8, 0, e.name, -1, e.wname, 160);
        MultiByteToWideChar(CP_UTF8, 0, e.value, -1, e.wvalue, 96);
        e.state = 0; e.sets = 0;
        ++s_nLiveSet;
    }
    if (!s_nLiveSet && !s_liveWrite) { CLOG("UE LIVE: nothing to set and no list wanted - off"); return; }
    if (s_liveWrite) CLOG("UE LIVE: on - list written %d s in%s, %d variable(s) to set", s_liveAfter,
                          s_liveEvery > 0 ? " and again every DumpEvery seconds" : "", s_nLiveSet);
    else CLOG("UE LIVE: on - %d variable(s) to set", s_nLiveSet);
    s_gtDone = CreateEventA(NULL, FALSE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, LiveThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

void UeConSetLog(PFN_Log fn) { s_log = fn; }

void UeConInit(const char* ini)
{
    static char sec[8192];
    DWORD len = GetPrivateProfileSectionA("UE.Console", sec, sizeof(sec), ini);
    for (char* p = sec; len && *p && s_n < 16; p += strlen(p) + 1)
    {
        if (*p == ';' || *p == '#') continue;
        const char* eq = strchr(p, '=');
        if (!eq) continue;
        Entry& e = s_entries[s_n];
        size_t kn = (size_t)(eq - p);
        while (kn && (p[kn - 1] == ' ' || p[kn - 1] == '\t')) --kn;
        if (!kn || kn >= sizeof(e.name)) continue;
        memcpy(e.name, p, kn); e.name[kn] = 0;
        const char* v = eq + 1; while (*v == ' ' || *v == '\t') ++v;
        strncpy_s(e.value, sizeof(e.value), v, _TRUNCATE);
        e.done = false;
        ++s_n;
    }
    // [UE.Commands]: every "Run = ..." line, and DelayTicks
    len = GetPrivateProfileSectionA("UE.Commands", sec, sizeof(sec), ini);
    for (char* p = sec; len && *p && s_nCmds < 8; p += strlen(p) + 1)
    {
        if (*p == ';' || *p == '#' || _strnicmp(p, "Run", 3) != 0) continue;
        const char* eq = strchr(p, '=');
        if (!eq) continue;
        const char* v = eq + 1; while (*v == ' ' || *v == '\t') ++v;
        if (*v) MultiByteToWideChar(CP_UTF8, 0, v, -1, s_cmds[s_nCmds++], 256);
    }
    LiveInit(ini);   // [UE.Live]: signature-based, needs no [UE.Symbols]
    s_delayTicks = GetPrivateProfileIntA("UE.Commands", "DelayTicks", 60, ini);
    if (s_delayTicks < 1) s_delayTicks = 1;
    if (!s_n && !s_nCmds) return;

    char buf[256];
    GetPrivateProfileStringA("UE.Symbols", "ExeSize", "0", buf, sizeof(buf), ini);
    unsigned long long want = _strtoui64(buf, NULL, 0);
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    GetFileAttributesExA(exe, GetFileExInfoStandard, &fa);
    unsigned long long have = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    if (!want || want != have)
    {
        CLOG("UE CONSOLE: off - [UE.Symbols] is for an exe of %llu bytes, this one is %llu (a game update?)", want, have);
        return;
    }
    GetPrivateProfileStringA("UE.Symbols", "ConsoleManager", "", buf, sizeof(buf), ini); s_mgr = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "FindConsoleVariable", "", buf, sizeof(buf), ini); s_find = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "WorldTick", "", buf, sizeof(buf), ini); s_worldTick = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "ProcessConsoleInput", "", buf, sizeof(buf), ini); s_procInput = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "GWarn", "", buf, sizeof(buf), ini); s_gwarn = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "IsGameWorld", "", buf, sizeof(buf), ini); s_isGame = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "GetWorldPartition", "", buf, sizeof(buf), ini); s_getWP = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "SetFunctions", "", buf, sizeof(buf), ini);
    char* ctx = NULL;
    for (char* t = strtok_s(buf, ", ", &ctx); t && s_nSet < 8; t = strtok_s(NULL, ", ", &ctx)) s_set[s_nSet++] = Hex(t);
    s_base = (UINT_PTR)GetModuleHandleA(NULL);
    if (s_n)
    {
        if (!s_mgr || !s_find || !s_nSet) CLOG("UE CONSOLE: off - [UE.Symbols] incomplete for variables");
        else
        {
            CLOG("UE CONSOLE: EXPERIMENTAL - %d variable(s) to set once registered (console manager +0x%llX, find +0x%llX, %d Set functions)",
                 s_n, (unsigned long long)s_mgr, (unsigned long long)s_find, s_nSet);
            HANDLE t = CreateThread(NULL, 0, ConsoleThread, NULL, 0, NULL);
            if (t) CloseHandle(t);
        }
    }
    if (s_nCmds)
    {
        if (!s_mgr || !s_worldTick || !s_procInput || !s_gwarn || !s_isGame || !s_getWP)
            CLOG("UE COMMANDS: off - [UE.Symbols] needs ConsoleManager, WorldTick, ProcessConsoleInput, GWarn, IsGameWorld, GetWorldPartition");
        else
        {
            HANDLE t = CreateThread(NULL, 0, CommandHookThread, NULL, 0, NULL);
            if (t) CloseHandle(t);
        }
    }
}
