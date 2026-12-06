// ============================================================================
//  env.cpp - GLIDEPATH 0.6.8: [Environment]
// ----------------------------------------------------------------------------
//  Sets environment variables for the game before any of its own code runs.
//  Some runtimes and libraries built into games take settings only this way.
//  (Not every one: Black Myth: Wukong's Mono runtime answers "get environment
//  variable" from the game's own table - its collector settings come from the
//  console variable USharp.Mono.GCParams instead, see [UE.SystemSettings].)
//
//    [Environment]
//    Enabled = 1
//    SOME_LIBRARY_LOG = {dir}library.log
//
//  Every line but Enabled is NAME = VALUE. {dir} in a value is the folder of
//  glidepath.ini (with the closing backslash). An empty value removes the
//  variable. Applied from DllMain (kernel32 only), like the Engine.ini step,
//  so it is in place before the game's main() starts. Safe mode turns it off.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

void EnvApply(const char* ini, const char* dir, char* summary, size_t summaryN)
{
    summary[0] = 0;
    if (!GetPrivateProfileIntA("Environment", "Enabled", 1, ini)) return;
    static char sec[16384];
    DWORD len = GetPrivateProfileSectionA("Environment", sec, sizeof(sec), ini);
    if (!len) return;
    int n = 0; size_t w = 0;
    char names[400] = "";
    for (char* p = sec; *p; p += strlen(p) + 1)
    {
        char line[2048];
        strncpy_s(line, sizeof(line), p, _TRUNCATE);
        char* eq = strchr(line, '=');
        if (!eq || line[0] == ';' || line[0] == '#') continue;
        *eq = 0;
        char* name = line; char* val = eq + 1;
        while (*name == ' ' || *name == '\t') ++name;
        for (char* e = name + strlen(name); e > name && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
        while (*val == ' ' || *val == '\t') ++val;
        for (char* e = val + strlen(val); e > val && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
        if (!name[0] || _stricmp(name, "Enabled") == 0) continue;
        // {dir} -> the folder of glidepath.ini
        char out[2048]; size_t o = 0;
        for (const char* s = val; *s && o + 1 < sizeof(out); )
        {
            if (_strnicmp(s, "{dir}", 5) == 0)
            {
                size_t dl = strlen(dir);
                if (o + dl + 1 >= sizeof(out)) break;
                memcpy(out + o, dir, dl); o += dl; s += 5;
            }
            else out[o++] = *s++;
        }
        out[o] = 0;
        if (SetEnvironmentVariableA(name, out[0] ? out : NULL) || !out[0])
        {
            ++n;
            int k = _snprintf_s(names + w, sizeof(names) - w, _TRUNCATE, "%s%s", w ? ", " : "", name);
            if (k > 0) w += k;
        }
    }
    if (n) _snprintf_s(summary, summaryN, _TRUNCATE, "ENV: %d environment variable%s set for the game ([Environment]): %s", n, n == 1 ? "" : "s", names);
}
