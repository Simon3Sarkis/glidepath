using System.IO;
using System.Text;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

public class IniService
{
    private readonly AppPaths _paths;

    public IniService(AppPaths paths) => _paths = paths;

    public static string IniPath(GameEntry g) => Path.Combine(g.BinDir, "glidepath.ini");

    /// <summary>Every "key = value" in the file, keyed "Section:Key" (case-insensitive). Comments are dropped.</summary>
    public static Dictionary<string, string> Read(string iniPath)
    {
        var dict = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        if (!File.Exists(iniPath)) return dict;
        string sec = "";
        foreach (string raw in ReadLines(iniPath))
        {
            string l = raw.Trim();
            if (l.Length == 0 || l[0] == ';' || l[0] == '#') continue;
            if (l[0] == '[' && l.EndsWith(']')) { sec = l[1..^1].Trim(); continue; }
            int eq = l.IndexOf('=');
            if (eq <= 0) continue;
            dict[$"{sec}:{l[..eq].Trim()}"] = l[(eq + 1)..].Trim();
        }
        return dict;
    }

    // 0.8.1 (user, 2026-12-15): the stutter recorder and its logs are heavy and only for finding the cause of a stutter.
    // Turning "Diagnose stutters" off turns all of them off, not just Diagnose: a HitchRecorder, GpuTimer or ExceptionLog
    // line left on from a test kept sampling every thread and timing the GPU in 43 installed games.
    static readonly string[] RecorderKeys = { "HitchRecorder", "WaitWho", "Timeline", "GpuTimer", "GpuListOps", "ExceptionLog" };

    static IEnumerable<(string Section, string Key, string Value)> WithRecorderOff(string iniPath, GameEntry game,
        IEnumerable<(string Section, string Key, string Value)> changes)
    {
        var list = changes.ToList();
        static bool Is(string a, string b) => string.Equals(a.Trim(), b, StringComparison.OrdinalIgnoreCase);
        if (!list.Any(c => Is(c.Section, "Diagnostics") && Is(c.Key, "Diagnose") && c.Value.Trim() == "0")) return list;
        var cur = Read(iniPath);
        bool testing = StutterTestService.Active(game) != null;   // a stutter test needs its recorder until it ends
        foreach (string key in RecorderKeys)
        {
            if (testing && key == "HitchRecorder") continue;
            if (list.Any(c => Is(c.Section, "Diagnostics") && Is(c.Key, key))) continue;
            if (cur.TryGetValue("Diagnostics:" + key, out var v) && v.Length > 0 && v != "0")
                list.Add(("Diagnostics", key, "0"));
        }
        return list;
    }

    /// <summary>
    /// Writes only the given values. An existing key keeps its place and the comments around it;
    /// a missing one is added at the end of its section (or a new section). Line endings are kept.
    /// </summary>
    public void Write(GameEntry game, IEnumerable<(string Section, string Key, string Value)> changes)
    {
        string iniPath = IniPath(game);
        changes = WithRecorderOff(iniPath, game, changes);
        if (!File.Exists(iniPath))
        {
            string template = TemplateFor(game, null);
            if (File.Exists(template)) File.Copy(template, iniPath, true);
            else File.WriteAllText(iniPath, "");
        }

        string text = File.ReadAllText(iniPath);
        string nl = text.Contains("\r\n") ? "\r\n" : "\n";
        var lines = text.Replace("\r\n", "\n").Split('\n').ToList();
        if (lines.Count > 0 && lines[^1].Length == 0) lines.RemoveAt(lines.Count - 1);

        foreach (var (section, key, value) in changes)
        {
            string cur = "";
            int found = -1, sectionStart = -1, sectionEnd = -1;
            for (int i = 0; i < lines.Count; i++)
            {
                string t = lines[i].Trim();
                if (t.StartsWith('[') && t.EndsWith(']'))
                {
                    if (cur.Equals(section, StringComparison.OrdinalIgnoreCase) && sectionEnd < 0) sectionEnd = i;
                    cur = t[1..^1].Trim();
                    if (cur.Equals(section, StringComparison.OrdinalIgnoreCase) && sectionStart < 0) sectionStart = i;
                    continue;
                }
                if (!cur.Equals(section, StringComparison.OrdinalIgnoreCase) || t.Length == 0 || t[0] == ';' || t[0] == '#') continue;
                int eq = t.IndexOf('=');
                if (eq > 0 && t[..eq].Trim().Equals(key, StringComparison.OrdinalIgnoreCase)) { found = i; break; }
            }

            string line = $"{key} = {value}";
            if (found >= 0) { lines[found] = line; continue; }
            if (sectionStart >= 0)
            {
                int at = sectionEnd < 0 ? lines.Count : sectionEnd;
                while (at > sectionStart + 1 && lines[at - 1].Trim().Length == 0) at--;
                lines.Insert(at, line);
            }
            else
            {
                if (lines.Count > 0 && lines[^1].Trim().Length > 0) lines.Add("");
                lines.Add($"[{section}]");
                lines.Add(line);
            }
        }

        File.WriteAllText(iniPath, string.Join(nl, lines) + nl, new UTF8Encoding(false));
    }

    /// <summary>
    /// Replaces everything in one section with the given lines (the section is created at the
    /// end when missing). Comment lines inside the section are dropped with the old values.
    /// </summary>
    public void ReplaceSection(GameEntry game, string section, IEnumerable<string> newLines)
    {
        string iniPath = IniPath(game);
        if (!File.Exists(iniPath))
        {
            string template = TemplateFor(game, null);
            if (File.Exists(template)) File.Copy(template, iniPath, true);
            else File.WriteAllText(iniPath, "");
        }
        string text = File.ReadAllText(iniPath);
        string nl = text.Contains("\r\n") ? "\r\n" : "\n";
        var lines = text.Replace("\r\n", "\n").Split('\n').ToList();
        if (lines.Count > 0 && lines[^1].Length == 0) lines.RemoveAt(lines.Count - 1);

        int start = lines.FindIndex(l => l.Trim().Equals($"[{section}]", StringComparison.OrdinalIgnoreCase));
        var body = newLines.ToList();
        if (start < 0)
        {
            if (lines.Count > 0 && lines[^1].Trim().Length > 0) lines.Add("");
            lines.Add($"[{section}]");
            lines.AddRange(body);
        }
        else
        {
            int end = start + 1;
            while (end < lines.Count && !(lines[end].Trim().StartsWith('[') && lines[end].Trim().EndsWith(']'))) end++;
            lines.RemoveRange(start + 1, end - start - 1);
            if (start + 1 < lines.Count) body.Add("");   // keep a blank line before the next section
            lines.InsertRange(start + 1, body);
        }
        File.WriteAllText(iniPath, string.Join(nl, lines) + nl, new UTF8Encoding(false));
    }

    /// <summary>Changes the settings of one section line by line; comments and blank lines stay. Returns how many lines changed.</summary>
    public int EditSection(GameEntry game, string section, Func<string, string> change)
    {
        string iniPath = IniPath(game);
        string text = File.ReadAllText(iniPath);
        string nl = text.Contains("\r\n") ? "\r\n" : "\n";
        var lines = text.Replace("\r\n", "\n").Split('\n');
        bool inSec = false;
        int n = 0;
        for (int i = 0; i < lines.Length; i++)
        {
            string t = lines[i].Trim();
            if (t.StartsWith('[') && t.EndsWith(']')) { inSec = t[1..^1].Trim().Equals(section, StringComparison.OrdinalIgnoreCase); continue; }
            if (!inSec || t.Length == 0 || t[0] == ';' || t[0] == '#' || !t.Contains('=')) continue;
            string now = change(t);
            if (now == t) continue;
            lines[i] = now;
            n++;
        }
        if (n > 0) File.WriteAllText(iniPath, string.Join(nl, lines), new UTF8Encoding(false));
        return n;
    }

    public string TemplateFor(GameEntry game, string? profileFileName)
    {
        if (!string.IsNullOrEmpty(profileFileName)) return Path.Combine(_paths.ProfilesDir, profileFileName);
        if (game.Spec != null && !string.IsNullOrEmpty(game.Spec.DefaultProfile))
            return Path.Combine(_paths.ProfilesDir, game.Spec.DefaultProfile);
        return Path.Combine(_paths.ProfilesDir, CleanupService.EssentialsFile);   // 0.7.6: shader caching only
    }

    /// <summary>Whether installing would put a different Glidepath DLL over the one the game has now.</summary>
    public bool WouldReplace(GameEntry game) =>
        VersionKeepService.CurrentDll(game) is string now && !VersionKeepService.SameFile(now, _paths.CoreDll);

    /// <summary>
    /// GLIDEPATH 0.7.9: a locked game keeps its DLL unless evenIfLocked (the player said yes to this game), and the
    /// version being replaced is saved first, for "Go back".
    /// </summary>
    public void InstallOrUpdate(GameEntry game, string? profileFileName, bool overwriteIni, bool evenIfLocked = false)
    {
        if (!File.Exists(_paths.CoreDll))
            throw new FileNotFoundException($"The Glidepath DLL wasn't found at {_paths.CoreDll}. Build it with build.bat first.");

        string targetDll = Path.Combine(game.BinDir, game.ProxyDll);
        if (File.Exists(targetDll) && !IsGlidepathDll(targetDll))
            throw new IOException($"{game.ProxyDll} in this game's folder belongs to another mod. Remove or rename it first, " +
                                  "or install Glidepath under a different name.");
        bool replacing = WouldReplace(game), locked = VersionKeepService.IsLocked(game);
        if (replacing && locked && !evenIfLocked)
            throw new InvalidOperationException("This game is locked to its Glidepath version. Unlock it first.");
        if (replacing) VersionKeepService.Stage(game, VersionKeepService.CurrentDll(game)!);
        try { VersionKeepService.PutDll(_paths.CoreDll, targetDll); }
        catch { try { VersionKeepService.Drop(game); } catch { } throw; }   // the game is running: the saved version stays the last good one
        if (replacing) VersionKeepService.Commit(game);
        // Clean up any leftover Glidepath-owned proxy DLLs under other names so only game.ProxyDll remains
        foreach (string other in new[] { "winmm.dll", "version.dll", "dinput8.dll", "dxgi.dll" })
        {
            if (other.Equals(game.ProxyDll, StringComparison.OrdinalIgnoreCase)) continue;
            string p = Path.Combine(game.BinDir, other);
            if (File.Exists(p) && IsGlidepathDll(p)) File.Delete(p);
        }

        string targetIni = IniPath(game);
        if (overwriteIni || !File.Exists(targetIni))
        {
            string src = TemplateFor(game, profileFileName);
            if (File.Exists(src)) File.Copy(src, targetIni, true);
        }

        if (game.Spec != null && !string.IsNullOrEmpty(game.Spec.RecipesFile))
        {
            string srcRec = Path.Combine(_paths.ProfilesDir, game.Spec.RecipesFile);
            if (File.Exists(srcRec)) File.Copy(srcRec, Path.Combine(game.BinDir, "glidepath_recipes.bin"), true);
        }
        if (replacing && locked) VersionKeepService.SetLocked(game, true);   // still locked, now to this version
    }

    public void Uninstall(GameEntry game, bool deletePipelinesCache)
    {
        foreach (string dll in new[] { game.ProxyDll, "winmm.dll", "version.dll", "dinput8.dll", "dxgi.dll" }.Distinct(StringComparer.OrdinalIgnoreCase))
        {
            string p = Path.Combine(game.BinDir, dll);
            if (File.Exists(p) && IsGlidepathDll(p)) File.Delete(p);   // never someone else's DLL
        }
        VersionKeepService.Forget(game);
        foreach (string f in new[] { "glidepath.ini", "glidepath_recipes.bin", "glidepath_rtrecipe.bin", "glidepath.log", "glidepath.last-launch.log",
                                     "glidepath_hitches.txt", "glidepath_marks.txt", "glidepath.ini.before-optimize",
                                     "glidepath.ini.before-pack" })
        {
            string p = Path.Combine(game.BinDir, f);
            if (File.Exists(p)) File.Delete(p);
        }
        string sessions = Path.Combine(game.BinDir, "glidepath_sessions");
        if (Directory.Exists(sessions)) try { Directory.Delete(sessions, true); } catch (IOException) { }
        if (deletePipelinesCache)
        {
            string pp = Path.Combine(game.BinDir, "glidepath_pipelines.bin");
            if (File.Exists(pp)) File.Delete(pp);
        }
    }

    public static bool IsGlidepathDll(string path)
    {
        try
        {
            var bytes = File.ReadAllBytes(path);
            return IndexOf(bytes, Encoding.ASCII.GetBytes("Glidepath")) >= 0;
        }
        catch { return false; }
    }

    static int IndexOf(byte[] hay, byte[] needle)
    {
        for (int i = 0; i <= hay.Length - needle.Length; i++)
        {
            if (hay[i] != needle[0]) continue;
            int j = 1;
            while (j < needle.Length && hay[i + j] == needle[j]) j++;
            if (j == needle.Length) return i;
        }
        return -1;
    }

    static IEnumerable<string> ReadLines(string path)
    {
        using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
        using var sr = new StreamReader(fs);
        string? l;
        while ((l = sr.ReadLine()) != null) yield return l;
    }
}
