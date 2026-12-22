// Offline test of ue5.cpp's [UE] GameFolderFile: copies itself into a made-up <Project>\Binaries\Win64 under dist\obj
// and checks what ends up in Config\UserEngine.ini and Saved\Config\WindowsNoEditor\Engine.ini.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string>
#include <fstream>
#include <sstream>
void UeApplyEngineIni(const char* glideIni, char* summary, size_t summaryN);
extern bool g_ueForceRemove;
static int s_bad = 0;
static void Check(const char* what, bool ok) { printf("%s  %s\n", ok ? "ok  " : "FAIL", what); if (!ok) ++s_bad; }
static bool There(const std::string& p) { return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
static std::string Read(const std::string& p) { std::ifstream f(p, std::ios::binary); std::stringstream s; s << f.rdbuf(); return s.str(); }
static void Write(const std::string& p, const std::string& t) { std::ofstream f(p, std::ios::binary); f << t; }
static int Count(const std::string& t, const char* w) { int n = 0; for (size_t q = 0; (q = t.find(w, q)) != std::string::npos; ++q) ++n; return n; }

int main()
{
    char self[MAX_PATH]; GetModuleFileNameA(NULL, self, MAX_PATH);
    std::string me = self, bin = me.substr(0, me.rfind('\\'));
    const std::string tail = "\\FakeGame\\Binaries\\Win64";
    if (bin.size() < tail.size() || bin.compare(bin.size() - tail.size(), tail.size(), tail) != 0)
    {
        std::string root = bin + "\\obj\\uefiletest\\game";
        for (const char* d : { "", "\\FakeGame", "\\FakeGame\\Binaries", "\\FakeGame\\Binaries\\Win64", "\\FakeGame\\Content", "\\FakeGame\\Content\\Paks" }) CreateDirectoryA((root + d).c_str(), NULL);
        std::string to = root + tail + "\\uefiletest.exe";
        if (!CopyFileA(self, to.c_str(), FALSE)) { printf("can't copy to %s\n", to.c_str()); return 2; }
        return system(("\"" + to + "\"").c_str());
    }
    const std::string game = bin.substr(0, bin.size() - 15), ini = bin + "\\glidepath.ini";
    const std::string user = game + "\\Config\\UserEngine.ini", saved = game + "\\Saved\\Config\\WindowsNoEditor\\Engine.ini";
    Write(game + "\\Content\\Paks\\pakchunk0-WindowsNoEditor.pak", "x");
    DeleteFileA(user.c_str()); RemoveDirectoryA((game + "\\Config").c_str()); DeleteFileA(saved.c_str());
    char s[1400]; const char* KEY = "r.DistanceFields.ForceMaxAtlasSize=1";
    auto run = [&](const char* ue, const char* vars) { Write(ini, std::string("[UE]\r\nConfigFolder = ..\\..\r\n") + ue + "\r\n[UE.SystemSettings]\r\n" + vars + "\r\n"); UeApplyEngineIni(ini.c_str(), s, sizeof(s)); printf("      %s\n", s); };

    run("Enabled = 1", "a.old=3\r\nb.old=4");
    Check("off: Engine.ini as before", Count(Read(saved), "a.old=3") == 1 && !There(user));
    const std::string longest = "Paths=" + std::string(3000, 'x') + "END";   // UE's [Core.System] lists can be longer than any buffer
    run("Enabled = 1", "a.old=3");
    Write(saved, Read(saved) + "[Core.System]\r\n" + longest + "\r\n"); run("Enabled = 1", "a.old=3");
    Check("a very long line of the game's stays whole", Count(Read(saved), longest.c_str()) == 1 && Count(Read(saved), "a.old=3") == 1);
    run("Enabled = 1\r\nGameFolderFile = 1", KEY);
    Check("on: the line is in UserEngine.ini, once, in [SystemSettings]", Count(Read(user), KEY) == 1 && Count(Read(user), "[SystemSettings]") == 1);
    Check("on: the old lines left Engine.ini", !Count(Read(saved), ".old=") && !Count(Read(saved), KEY));
    run("Enabled = 1\r\nGameFolderFile = 1", KEY);
    Check("second launch: still once", Count(Read(user), KEY) == 1 && Count(Read(user), "[SystemSettings]") == 1);
    Write(user, std::string("; made by hand\r\n[SystemSettings]\r\n") + KEY + "\r\n");
    run("Enabled = 1\r\nGameFolderFile = 1", KEY);
    Check("a file made by hand: the line once", Count(Read(user), KEY) == 1);
    run("Enabled = 0\r\nGameFolderFile = 1", KEY);
    Check("turned off: file and folder gone", !There(user) && !There(game + "\\Config"));
    run("Enabled = 0\r\nGameFolderFile = 1", KEY);
    Check("turned off again: nothing made", !There(game + "\\Config"));
    run("Enabled = 1\r\nGameFolderFile = 1", KEY);
    run("Enabled = 1", "c.new=5");
    Check("back to Engine.ini: UserEngine.ini gone", !There(user) && Count(Read(saved), "c.new=5") == 1);
    CreateDirectoryA((game + "\\Config").c_str(), NULL); Write(user, "[SystemSettings]\r\nmine=1\r\n");
    run("Enabled = 1\r\nGameFolderFile = 1", KEY);
    Check("the player's own line kept", Count(Read(user), "mine=1") == 1 && Count(Read(user), KEY) == 1);
    g_ueForceRemove = true; run("Enabled = 1\r\nGameFolderFile = 1", KEY);
    Check("everything off: only Glidepath's line goes", Read(user).find("mine=1") != std::string::npos && !Count(Read(user), KEY));
    g_ueForceRemove = false;
    DeleteFileA((game + "\\Content\\Paks\\pakchunk0-WindowsNoEditor.pak").c_str()); RemoveDirectoryA((game + "\\Content\\Paks").c_str()); DeleteFileA(user.c_str());
    run("Enabled = 1\r\nGameFolderFile = 1", KEY);
    Check("no pak folder: nothing written", !There(user));
    printf(s_bad ? "%d FAILED\n" : "ALL PASSED\n", s_bad);
    return s_bad ? 1 : 0;
}
