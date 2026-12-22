// ============================================================================
//  ue5.cpp - Glidepath's Unreal Engine module: the game's Engine.ini
// ----------------------------------------------------------------------------
//  Unreal reads console variables from the player's Engine.ini
//  (%LOCALAPPDATA%\<Project>\Saved\Config\Windows\Engine.ini, [SystemSettings])
//  early in startup. Some games delete or rewrite that file when they exit
//  (STAR WARS Galactic Racer does), so a hand-edited Engine.ini lasts one
//  launch. Glidepath writes it at every launch instead, from DllMain - before
//  the engine has read any config - so it also works on a first boot.
//
//  glidepath.ini:
//    [UE]
//    Enabled = 1
//    ConfigFolder = StarWarsGalacticRacer   ; the folder under %LOCALAPPDATA%
//    [UE.SystemSettings]
//    r.Some.CVar = 1                         ; one per line, as in Engine.ini
//
//  Some Unreal 4 games are built to ignore that Engine.ini (Lies of P: every
//  player file but GameUserSettings.ini is skipped), but still read
//  <Project>\Config\UserEngine.ini in the game's own folder, the engine's last
//  settings layer. [UE] GameFolderFile = 1 writes the same lines there.
//
//  Only those keys are touched: every other line of the game's Engine.ini is
//  kept as it was, and a read-only file stays read-only. Runs under the
//  loader lock, so it sticks to kernel32 and the CRT (no LoadLibrary, no
//  shell32).
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static const char* MARK = "; --- written by Glidepath at each launch (glidepath.ini [UE.SystemSettings]) ---";
// Since 0.2.1 the block also has an end, so the whole block is replaced at each
// launch: a setting taken out of glidepath.ini leaves Engine.ini too. (Before,
// only keys still in glidepath.ini were replaced, and a removed one stayed -
// which kept a crashing setting in Townfall's Engine.ini after its removal.)
static const char* MARK_END = "; --- end of Glidepath's settings ---";

static void Trim(char* s)
{
    char* b = s;
    while (*b == ' ' || *b == '\t') ++b;
    if (b != s) memmove(s, b, strlen(b) + 1);
    for (char* e = s + strlen(s); e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'); ) *--e = 0;
}

// The key of an "a.b = c" line (trimmed, in `out`); false for comments, sections, blanks.
static bool KeyOf(const char* line, char* out, size_t n)
{
    while (*line == ' ' || *line == '\t') ++line;
    if (!*line || *line == ';' || *line == '#' || *line == '[') return false;
    const char* eq = strchr(line, '=');
    if (!eq) return false;
    size_t len = (size_t)(eq - line);
    if (len >= n) len = n - 1;
    memcpy(out, line, len); out[len] = 0;
    Trim(out);
    return out[0] != 0;
}

static bool MakeDirs(const char* path)   // every folder of `path` (a folder), like mkdir -p
{
    char p[MAX_PATH];
    strncpy_s(p, sizeof(p), path, _TRUNCATE);
    for (char* c = p + 3; *c; ++c)
        if (*c == '\\') { *c = 0; CreateDirectoryA(p, NULL); *c = '\\'; }
    return CreateDirectoryA(p, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
}

struct Setting { char key[160]; char val[160]; };

bool g_ueForceRemove = false;   // GLIDEPATH 0.7.6: [Glidepath] Enabled = 0 - take Glidepath's lines out, write nothing

// <Project>\Config, from the exe in <Project>\Binaries\Win64. False when the game isn't laid out like that.
static bool GameConfigDir(char* dir, size_t n)
{
    char exe[MAX_PATH], probe[MAX_PATH];
    DWORD len = GetModuleFileNameA(NULL, exe, MAX_PATH);
    if (!len || len >= MAX_PATH) return false;
    for (int up = 0; up < 3; ++up) { char* sl = strrchr(exe, '\\'); if (!sl) return false; *sl = 0; }
    if (_snprintf_s(probe, sizeof(probe), _TRUNCATE, "%s\\Content\\Paks", exe) < 0 || GetFileAttributesA(probe) == INVALID_FILE_ATTRIBUTES) return false;
    return _snprintf_s(dir, n, _TRUNCATE, "%s\\Config", exe) >= 0;
}

// gameFile: <Project>\Config\UserEngine.ini instead of the player's Engine.ini. cleanOnly: the other file is the one in
// use now; only take Glidepath's lines out of this one.
static void ApplyTo(const char* glideIni, char* summary, size_t summaryN, bool gameFile, bool cleanOnly)
{
    summary[0] = 0;
    // GLIDEPATH 0.6.2: safe mode (safemode.cpp) takes Glidepath's block back out of Engine.ini.
    // GLIDEPATH 0.7.6: so does [UE] Enabled = 0 itself (RemoveBlock now defaults to 1): turned off, the lines
    // written before used to stay in the game's Engine.ini for good. Off is also the default now.
    bool enabled = GetPrivateProfileIntA("UE", "Enabled", 0, glideIni) && !g_ueForceRemove;
    bool removeOnly = !enabled && (g_ueForceRemove || GetPrivateProfileIntA("UE", "RemoveBlock", 1, glideIni));
    if (cleanOnly) { enabled = false; removeOnly = true; }
    if (!enabled && !removeOnly)
    { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: off ([UE] Enabled = 0)"); return; }

    char folder[128] = "";
    GetPrivateProfileStringA("UE", "ConfigFolder", "", folder, sizeof(folder), glideIni);
    Trim(folder);
    // GLIDEPATH 0.7.1: ConfigFolder = auto (the general Unreal profile). The exe is in <Project>\Binaries\Win64,
    // and in every game tested so far but one (Galactic Racer) the config folder is named after <Project>:
    // %LOCALAPPDATA%\<Project>\Saved\Config, or Saved\Config beside the game (Lies of P). Only a folder that is
    // already there is used - a guessed name would leave a stray folder in LOCALAPPDATA - so a game started for
    // the first time gets its Engine.ini settings from the second launch on.
    if (!_stricmp(folder, "auto") && !gameFile)
    {
        char exe[MAX_PATH], la[MAX_PATH], probe[MAX_PATH];
        DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
        char* parts[4] = { 0 };
        int np = 0;
        for (char* c = n && n < MAX_PATH ? exe + n : exe; c > exe && np < 4; --c)
            if (*c == '\\') parts[np++] = c;
        folder[0] = 0;
        if (np >= 4)
        {
            char project[128];
            size_t pl = (size_t)(parts[2] - parts[3] - 1);   // ...\<Project>\Binaries\Win64\game.exe
            if (pl > 0 && pl < sizeof(project))
            {
                memcpy(project, parts[3] + 1, pl); project[pl] = 0;
                const char* kinds[2] = { "Windows", "WindowsNoEditor" };
                if (GetEnvironmentVariableA("LOCALAPPDATA", la, MAX_PATH))
                    for (int k = 0; k < 2 && !folder[0]; ++k)
                    {
                        _snprintf_s(probe, sizeof(probe), _TRUNCATE, "%s\\%s\\Saved\\Config\\%s", la, project, kinds[k]);
                        if (GetFileAttributesA(probe) != INVALID_FILE_ATTRIBUTES) strcpy_s(folder, sizeof(folder), project);
                    }
                for (int k = 0; k < 2 && !folder[0]; ++k)
                {
                    *parts[2] = 0;   // exe now ends at ...\<Project>
                    _snprintf_s(probe, sizeof(probe), _TRUNCATE, "%s\\Saved\\Config\\%s", exe, kinds[k]);
                    *parts[2] = '\\';
                    if (GetFileAttributesA(probe) != INVALID_FILE_ATTRIBUTES) strcpy_s(folder, sizeof(folder), "..\\..");
                }
                if (!folder[0])
                { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: ConfigFolder = auto: no Saved\\Config for %s yet (start the game once) - Engine.ini not written", project); return; }
            }
        }
        if (!folder[0])
        { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: ConfigFolder = auto: the exe isn't in <Project>\\Binaries\\<platform> - Engine.ini not written"); return; }
    }
    if (!folder[0] && !gameFile)
    { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: no [UE] ConfigFolder in glidepath.ini - Engine.ini not written"); return; }

    // [UE.SystemSettings]: the settings to write
    static char sec[32768];
    static Setting set[256];
    int nSet = 0;
    DWORD len = GetPrivateProfileSectionA("UE.SystemSettings", sec, sizeof(sec), glideIni);
    for (char* p = sec; len && *p && nSet < 256; p += strlen(p) + 1)
    {
        char key[160];
        if (!KeyOf(p, key, sizeof(key))) continue;
        const char* eq = strchr(p, '=');
        Setting& s = set[nSet];
        strncpy_s(s.key, sizeof(s.key), key, _TRUNCATE);
        strncpy_s(s.val, sizeof(s.val), eq + 1, _TRUNCATE);
        Trim(s.val);
        // a later line for the same key replaces an earlier one
        int i = 0;
        while (i < nSet && _stricmp(set[i].key, s.key)) ++i;
        if (i < nSet) set[i] = s; else ++nSet;
    }
    // removeOnly keeps the list: the game may have rewritten Engine.ini without Glidepath's marker lines (Wukong
    // drops comments when it saves it), and then Glidepath's lines are found by key and value instead
    if (!removeOnly && !nSet)
    { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: [UE.SystemSettings] is empty - Engine.ini not written"); return; }

    // GLIDEPATH 0.6.9: the keys written last launch, kept in glidepath_engineini.txt beside glidepath.ini. Wukong
    // rewrites Engine.ini when it saves its settings and drops the marker lines, so a key taken out of
    // [UE.SystemSettings] stayed in Engine.ini as "another tool's line" (2026-12-07: r.RDG.TransientAllocator=0
    // lived on for a whole run after it was removed). A key from that list, still holding Glidepath's value, goes.
    static Setting prev[256];
    int nPrev = 0;
    char side[MAX_PATH] = "";
    {
        strncpy_s(side, sizeof(side), glideIni, _TRUNCATE);
        char* sl = strrchr(side, '\\');
        if (sl) sl[1] = 0; else side[0] = 0;
        strcat_s(side, sizeof(side), "glidepath_engineini.txt");
        FILE* pf = NULL;
        if (fopen_s(&pf, side, "rb") == 0 && pf)
        {
            char line[400];
            while (nPrev < 256 && fgets(line, sizeof(line), pf))
            {
                char key[160];
                if (!KeyOf(line, key, sizeof(key))) continue;
                const char* eq = strchr(line, '=');
                strncpy_s(prev[nPrev].key, sizeof(prev[nPrev].key), key, _TRUNCATE);
                strncpy_s(prev[nPrev].val, sizeof(prev[nPrev].val), eq + 1, _TRUNCATE);
                Trim(prev[nPrev].val);
                ++nPrev;
            }
            fclose(pf);
        }
    }

    // GLIDEPATH: a ConfigFolder starting with "." is relative to the exe's folder, for
    // games that keep Saved beside the game (Lies of P: ConfigFolder = ..\..)
    char local[MAX_PATH] = "";
    if (gameFile) {}                             // its folder comes from the exe's own path, below
    else if (folder[0] == '.')
    {
        DWORD n = GetModuleFileNameA(NULL, local, MAX_PATH);
        char* slash = n && n < MAX_PATH ? strrchr(local, '\\') : NULL;
        if (!slash) { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: can't find the game's folder - Engine.ini not written"); return; }
        *slash = 0;
    }
    else if (!GetEnvironmentVariableA("LOCALAPPDATA", local, MAX_PATH))
    { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: LOCALAPPDATA not set - Engine.ini not written"); return; }

    // UE5 uses Saved\Config\Windows, UE4 Saved\Config\WindowsNoEditor
    char dir[MAX_PATH], raw[MAX_PATH];
    _snprintf_s(raw, sizeof(raw), _TRUNCATE, "%s\\%s\\Saved\\Config\\WindowsNoEditor", local, folder);
    if (!GetFullPathNameA(raw, MAX_PATH, dir, NULL)) strcpy_s(dir, sizeof(dir), raw);   // folds the ..\ parts
    // Neither folder there yet (a game never started): UE4 if its paks are WindowsNoEditor
    // ones (Stellar Blade has no Saved\Config before its first launch).
    bool ue4Paks = false;
    {
        char exe[MAX_PATH], pat[MAX_PATH];
        DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
        char* sl = n && n < MAX_PATH ? strrchr(exe, '\\') : NULL;
        if (sl)
        {
            *sl = 0;
            _snprintf_s(pat, sizeof(pat), _TRUNCATE, "%s\\..\\..\\Content\\Paks\\*-WindowsNoEditor.*", exe);
            WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
            if (h != INVALID_HANDLE_VALUE) { ue4Paks = true; FindClose(h); }
        }
    }
    if (GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES && !ue4Paks)
    {
        _snprintf_s(raw, sizeof(raw), _TRUNCATE, "%s\\%s\\Saved\\Config\\Windows", local, folder);
        if (!GetFullPathNameA(raw, MAX_PATH, dir, NULL)) strcpy_s(dir, sizeof(dir), raw);
    }
    if (gameFile && !GameConfigDir(dir, sizeof(dir)))
    { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: GameFolderFile = 1: the exe isn't in <Project>\\Binaries\\<platform> of a game with pak files - nothing written"); return; }
    if (removeOnly && GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES)
    { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: safe mode - no Glidepath lines to take out (no %s)", dir); return; }
    if (!MakeDirs(dir))
    { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: can't create %s (error %lu)", dir, GetLastError()); return; }

    char path[MAX_PATH], tmp[MAX_PATH];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", dir, gameFile ? "UserEngine.ini" : "Engine.ini");
    _snprintf_s(tmp, sizeof(tmp), _TRUNCATE, "%s.glidepath.tmp", path);

    // the existing file, if any
    char* old = NULL; long oldN = 0;
    FILE* f = NULL;
    if (fopen_s(&f, path, "rb") == 0 && f)
    {
        fseek(f, 0, SEEK_END); oldN = ftell(f); fseek(f, 0, SEEK_SET);
        if (oldN > 0 && oldN < 16 * 1024 * 1024 && (old = (char*)malloc(oldN + 1)))
        { oldN = (long)fread(old, 1, oldN, f); old[oldN] = 0; }
        else oldN = 0;
        fclose(f);
    }
    // 0.7.7: Unreal saves an ini as UTF-16 (with a byte order mark) once it holds text outside ASCII. Edited as bytes,
    // such a file came out half UTF-16, half ASCII - unreadable for the game. It is edited as UTF-8 and saved back
    // as UTF-16.
    bool utf16 = false;
    if (old && oldN >= 2 && (BYTE)old[0] == 0xFF && (BYTE)old[1] == 0xFE)
    {
        int wn = (int)((oldN - 2) / 2);
        int un = WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)(old + 2), wn, NULL, 0, NULL, NULL);
        char* u = un >= 0 ? (char*)malloc((size_t)un + 1) : NULL;
        if (u)
        {
            WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)(old + 2), wn, u, un, NULL, NULL);
            u[un] = 0;
            free(old); old = u; oldN = un; utf16 = true;
        }
        else { free(old); old = NULL; oldN = 0; _snprintf_s(summary, summaryN, _TRUNCATE, "UE: %s is UTF-16 and couldn't be read - not changed", path); return; }
    }
    if (removeOnly && !old)
    {
        free(old);
        _snprintf_s(summary, summaryN, _TRUNCATE, "UE: safe mode - no Glidepath lines in %s to take out", path);
        return;
    }

    FILE* o = NULL;
    if (fopen_s(&o, tmp, "wb") || !o)
    { free(old); _snprintf_s(summary, summaryN, _TRUNCATE, "UE: can't write %s", tmp); return; }

    auto writeBlock = [&]() {
        if (removeOnly || !nSet) return;   // safe mode: the old block goes, nothing comes in its place
        fprintf(o, "%s\r\n", MARK);
        for (int i = 0; i < nSet; ++i) fprintf(o, "%s=%s\r\n", set[i].key, set[i].val);
        fprintf(o, "%s\r\n", MARK_END);
    };

    // a line that stays goes back whole: t below is a copy cut at 1023 characters, for comparing only
    auto putLine = [&](char* line) { Trim(line); fprintf(o, "%s\r\n", line); };

    bool inSys = false, wrote = false, inOurBlock = false;
    bool hasEnd = old && strstr(old, MARK_END) != NULL;   // a block written by 0.2.1 or later
    int kept = 0, replaced = 0, dropped = 0, others = 0;   // others: lines left that say something (not a comment, not [SystemSettings])
    char keptList[700] = "";   // 0.6.9: name them - a cvar left by another tool hung Wukong's GPU (2026-12-06)
    if (old)
    {
        char* save = NULL;
        for (char* line = strtok_s(old, "\n", &save); line; line = strtok_s(NULL, "\n", &save))
        {
            char t[1024];
            strncpy_s(t, sizeof(t), line, _TRUNCATE);
            Trim(t);
            if (inOurBlock)
            {
                // last launch's block, start to end, is replaced as a whole
                if (strcmp(t, MARK_END) == 0) inOurBlock = false;
                else if (t[0] != '[') { char k[160]; if (KeyOf(t, k, sizeof(k))) ++dropped; continue; }
                else inOurBlock = false;   // a cut-off block: carry on with the section
                if (!inOurBlock && t[0] != '[') continue;
            }
            if (t[0] == '[')
            {
                inSys = _stricmp(t, "[SystemSettings]") == 0;
                putLine(line);
                if (!inSys) ++others;
                if (inSys && !wrote) { writeBlock(); wrote = true; }
                continue;
            }
            if (inSys)
            {
                if (strcmp(t, MARK) == 0) { if (hasEnd) inOurBlock = true; continue; }   // our previous block
                if (strcmp(t, MARK_END) == 0) continue;
                char key[160];
                if (KeyOf(t, key, sizeof(key)))
                {
                    bool ours = false;
                    for (int i = 0; i < nSet && !ours; ++i) ours = _stricmp(set[i].key, key) == 0;
                    if (ours && removeOnly)
                    {
                        // a line of Glidepath's that lost its marker: taken out when it still has Glidepath's value
                        const char* eq = strchr(t, '=');
                        char v[160]; strncpy_s(v, sizeof(v), eq ? eq + 1 : "", _TRUNCATE); Trim(v);
                        bool same = false;
                        for (int i = 0; i < nSet && !same; ++i) same = !_stricmp(set[i].key, key) && !_stricmp(set[i].val, v);
                        if (same) { ++dropped; continue; }
                        ours = false;
                    }
                    if (ours) { ++replaced; continue; }   // written above with Glidepath's value
                    {
                        // written by Glidepath last launch, no longer set, value untouched since: out
                        const char* eq = strchr(t, '=');
                        char v[160]; strncpy_s(v, sizeof(v), eq ? eq + 1 : "", _TRUNCATE); Trim(v);
                        bool stale = false;
                        for (int i = 0; i < nPrev && !stale; ++i) stale = !_stricmp(prev[i].key, key) && !_stricmp(prev[i].val, v);
                        if (stale) { ++dropped; continue; }
                    }
                    ++kept;
                    size_t kl = strlen(keptList);
                    _snprintf_s(keptList + kl, sizeof(keptList) - kl, _TRUNCATE, "%s%s", kl ? ", " : "", t);
                }
            }
            if (t[0] && t[0] != ';') ++others;
            putLine(line);
        }
    }
    if (!wrote && nSet && !removeOnly)
    {
        fprintf(o, "%s[SystemSettings]\r\n", oldN ? "\r\n" : "");
        writeBlock();
    }
    bool whole = fflush(o) == 0 && !ferror(o);
    if (fclose(o) != 0) whole = false;
    free(old);
    if (!whole)
    {   // a full disk: the game's own file stays as it is, instead of being swapped for half of one
        DeleteFileA(tmp);
        _snprintf_s(summary, summaryN, _TRUNCATE, "UE: can't write %s (disk full?) - %s not changed", tmp, path);
        return;
    }
    if (utf16)   // back to UTF-16, as the game wrote it
    {
        FILE* r = NULL; char* u = NULL; long un = 0; bool ok = false;
        if (fopen_s(&r, tmp, "rb") == 0 && r)
        {
            fseek(r, 0, SEEK_END); un = ftell(r); fseek(r, 0, SEEK_SET);
            if (un >= 0 && (u = (char*)malloc((size_t)un + 1)) != NULL) un = (long)fread(u, 1, un, r);
            fclose(r);
        }
        if (u)
        {
            int wn = MultiByteToWideChar(CP_UTF8, 0, u, (int)un, NULL, 0);
            wchar_t* w = (wchar_t*)malloc(((size_t)wn + 1) * sizeof(wchar_t));
            FILE* wf = NULL;
            if (w && (wn == 0 || MultiByteToWideChar(CP_UTF8, 0, u, (int)un, w, wn) == wn) && fopen_s(&wf, tmp, "wb") == 0 && wf)
            {
                static const BYTE bom[2] = { 0xFF, 0xFE };
                ok = fwrite(bom, 1, 2, wf) == 2 && fwrite(w, sizeof(wchar_t), wn, wf) == (size_t)wn;
                ok = fclose(wf) == 0 && ok;
            }
            free(w); free(u);
        }
        if (!ok)
        {
            DeleteFileA(tmp);
            _snprintf_s(summary, summaryN, _TRUNCATE, "UE: %s is UTF-16 and couldn't be written back - not changed", path);
            return;
        }
    }
    if (removeOnly && !dropped)
    {
        DeleteFileA(tmp);
        _snprintf_s(summary, summaryN, _TRUNCATE, "UE: safe mode - no Glidepath lines in %s to take out", path);
        return;
    }

    // replace, keeping a read-only file read-only
    DWORD attr = GetFileAttributesA(path);
    bool ro = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY);
    if (ro) SetFileAttributesA(path, attr & ~FILE_ATTRIBUTE_READONLY);
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        DWORD e = GetLastError();
        if (ro) SetFileAttributesA(path, attr);
        DeleteFileA(tmp);
        _snprintf_s(summary, summaryN, _TRUNCATE, "UE: can't replace %s (error %lu)", path, e);
        return;
    }
    if (ro) SetFileAttributesA(path, GetFileAttributesA(path) | FILE_ATTRIBUTE_READONLY);

    // the record of what was written, for the next launch (see prev[] above)
    if (side[0])
    {
        if (cleanOnly) {}                        // it belongs to the file in use
        else if (removeOnly) DeleteFileA(side);
        else
        {
            FILE* pf = NULL;
            if (fopen_s(&pf, side, "wb") == 0 && pf)
            {
                fprintf(pf, "; Glidepath: the [SystemSettings] lines written to Engine.ini at the last launch. Not a settings file.\r\n");
                for (int i = 0; i < nSet; ++i) fprintf(pf, "%s=%s\r\n", set[i].key, set[i].val);
                fclose(pf);
            }
        }
    }

    if (removeOnly)
    {
        // a UserEngine.ini that was only there for Glidepath goes, and its folder when nothing else is in it
        if (gameFile && !others && !ro && DeleteFileA(path)) RemoveDirectoryA(dir);
        _snprintf_s(summary, summaryN, _TRUNCATE, "UE: safe mode - Glidepath's %d line%s taken out of %s", dropped, dropped == 1 ? "" : "s", path);
        return;
    }
    _snprintf_s(summary, summaryN, _TRUNCATE,
                "UE: %d setting%s written to %s [SystemSettings]%s (%d other lines kept, %d replaced, %d old Glidepath lines removed)%s%s%s",
                nSet, nSet == 1 ? "" : "s", path, oldN ? "" : " (new file)", kept, replaced, dropped, ro ? ", still read-only" : "",
                kept ? " | kept, not from Glidepath: " : "", keptList);
}

void UeApplyEngineIni(const char* glideIni, char* summary, size_t summaryN)
{
    const bool gameFile = GetPrivateProfileIntA("UE", "GameFolderFile", 0, glideIni) != 0;
    char other[1400] = "", dir[MAX_PATH], file[MAX_PATH];
    // the file that isn't used (any more): Glidepath's lines from before come out of it
    if (gameFile)
    {
        char folder[128] = "";
        GetPrivateProfileStringA("UE", "ConfigFolder", "", folder, sizeof(folder), glideIni);
        Trim(folder);
        if (folder[0]) ApplyTo(glideIni, other, sizeof(other), false, true);
    }
    else if (GetPrivateProfileIntA("UE", "RemoveBlock", 1, glideIni) && GameConfigDir(dir, sizeof(dir)) &&
             _snprintf_s(file, sizeof(file), _TRUNCATE, "%s\\UserEngine.ini", dir) >= 0 && GetFileAttributesA(file) != INVALID_FILE_ATTRIBUTES)
        ApplyTo(glideIni, other, sizeof(other), true, true);
    ApplyTo(glideIni, summary, summaryN, gameFile, false);
}
