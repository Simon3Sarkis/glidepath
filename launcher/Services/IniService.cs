using System.IO;
using System.Text;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

public class IniService
{
    private readonly AppPaths _paths;
    private readonly GameMemory _memory;

    public IniService(AppPaths paths) { _paths = paths; _memory = new GameMemory(paths); }

    public static string IniPath(GameEntry g) => Path.Combine(g.BinDir, "glidepath.ini");

    /// <summary>
    /// Every "key = value" in the file, keyed "Section:Key" (case-insensitive). Comments are dropped. A section or key
    /// that is in the file twice counts the first time only, the way Windows (and so the DLL) reads it.
    /// </summary>
    public static Dictionary<string, string> Read(string iniPath)
    {
        var dict = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        if (!File.Exists(iniPath)) return dict;
        string sec = "";
        bool again = false;
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (string raw in ReadLines(iniPath))
        {
            string l = raw.Trim();
            if (l.Length == 0 || l[0] == ';' || l[0] == '#') continue;
            if (l[0] == '[' && l.EndsWith(']')) { sec = l[1..^1].Trim(); again = !seen.Add(sec); continue; }
            if (again) continue;
            int eq = l.IndexOf('=');
            if (eq <= 0) continue;
            dict.TryAdd($"{sec}:{l[..eq].Trim()}", l[(eq + 1)..].Trim());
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
    /// A game without a glidepath.ini gets one from the chosen setup (setupFile; null = the game's default one) first.
    /// </summary>
    public void Write(GameEntry game, IEnumerable<(string Section, string Key, string Value)> changes, string? setupFile = null)
    {
        string iniPath = IniPath(game);
        changes = WithRecorderOff(iniPath, game, changes);
        if (!File.Exists(iniPath)) CreateIni(game, iniPath, setupFile);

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
                if (sectionEnd >= 0) break;   // only the first section of that name is ever read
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

        WriteText(iniPath, string.Join(nl, lines) + nl);
    }

    /// <summary>
    /// Replaces everything in one section with the given lines (the section is created at the
    /// end when missing). Comment lines inside the section are dropped with the old values.
    /// </summary>
    public void ReplaceSection(GameEntry game, string section, IEnumerable<string> newLines, string? setupFile = null)
    {
        string iniPath = IniPath(game);
        if (!File.Exists(iniPath)) CreateIni(game, iniPath, setupFile);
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
        WriteText(iniPath, string.Join(nl, lines) + nl);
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
        if (n > 0) WriteText(iniPath, string.Join(nl, lines));
        return n;
    }

    /// <summary>
    /// Writes a settings file whole: to a file beside it first, then swapped in, so a full disk or a crash halfway never
    /// leaves half a glidepath.ini.
    /// </summary>
    public static void WriteText(string path, string text)
    {
        string tmp = path + ".new";
        try
        {
            File.WriteAllText(tmp, text, new UTF8Encoding(false));
            for (int i = 0; ; i++)
            {
                try { File.Move(tmp, path, true); return; }
                catch (IOException) when (i < 5) { Thread.Sleep(30); }   // the running game is reading it just now
            }
        }
        finally { try { File.Delete(tmp); } catch { } }
    }

    [System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
    static extern int WideCharToMultiByte(uint codePage, uint flags, string text, int length, IntPtr to, int size, IntPtr defaultChar, out int usedDefault);

    /// <summary>Whether the DLL can open files in this folder: it uses Windows' ANSI functions, which only know the letters of the PC's own code page.</summary>
    public static bool PathWorks(string dir)
    {
        const uint ANSI = 0, NoBestFit = 0x400;
        if (dir.All(c => c < 128)) return true;
        int n = WideCharToMultiByte(ANSI, NoBestFit, dir, dir.Length, IntPtr.Zero, 0, IntPtr.Zero, out int lost);
        return n == 0 || lost == 0;   // 0 = the PC uses UTF-8, where every letter works
    }

    void CreateIni(GameEntry game, string iniPath, string? setupFile)
    {
        string template = TemplateFor(game, setupFile);
        if (!File.Exists(template)) { File.WriteAllText(iniPath, ""); return; }
        // a setup from outside the profiles folder came from another player
        if (template.StartsWith(Path.GetFullPath(_paths.ProfilesDir), StringComparison.OrdinalIgnoreCase)) File.Copy(template, iniPath, true);
        else WriteText(iniPath, PackService.SanitizeIni(File.ReadAllText(template)));
    }

    // ---- the settings from before a setup change: the newest is glidepath.ini.before-pack, older ones carry their date

    const string BeforePack = ".before-pack";
    const int KeepBefore = 10;

    static List<string> OlderBefore(string iniPath)
    {
        string dir = Path.GetDirectoryName(iniPath) ?? "";
        return Directory.Exists(dir)
            ? Directory.GetFiles(dir, Path.GetFileName(iniPath) + BeforePack + "-*").OrderByDescending(f => f, StringComparer.OrdinalIgnoreCase).ToList()
            : new();
    }

    /// <summary>Keeps today's settings before another setup replaces them. Earlier kept ones stay too (the last ten).</summary>
    public static void KeepBeforeSetup(string iniPath)
    {
        if (!File.Exists(iniPath)) return;
        string now = iniPath + BeforePack;
        if (File.Exists(now))
        {
            if (File.ReadAllBytes(now).AsSpan().SequenceEqual(File.ReadAllBytes(iniPath))) return;
            File.Move(now, $"{now}-{DateTime.Now:yyyyMMdd-HHmmss-fff}", true);
        }
        File.Copy(iniPath, now, true);
        foreach (string old in OlderBefore(iniPath).Skip(KeepBefore)) try { File.Delete(old); } catch { }
    }

    /// <summary>Puts back the settings from before the last setup change; the ones before that are next in line.</summary>
    public static void UndoSetup(string iniPath)
    {
        string old = iniPath + BeforePack;
        File.Copy(old, iniPath, true);
        File.Delete(old);
        if (OlderBefore(iniPath).FirstOrDefault() is string next) File.Move(next, old, true);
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
            throw new FileNotFoundException($"Glidepath's own file ({Path.GetFileName(_paths.CoreDll)}) is missing from the app's folder. An antivirus may have removed it by mistake. Unpack the download again, or restore the file in your antivirus.");

        string targetDll = Path.Combine(game.BinDir, game.ProxyDll);
        // An older version an antivirus has blocked (Windows Defender does that to 0.8.0's since 2026-12-23) can't be read or
        // copied, only replaced. That is what an update is for, so it isn't a reason to stop.
        bool blockedOwn = AntivirusService.IsBlocked(targetDll) && _memory.WasHere(game.BinDir);
        if (!blockedOwn && File.Exists(targetDll) && !IsGlidepathDll(targetDll))
            throw new IOException($"{game.ProxyDll} in this game's folder belongs to another mod. Remove or rename it first, " +
                                  "or install Glidepath under a different name.");
        bool replacing = WouldReplace(game), locked = VersionKeepService.IsLocked(game);
        if (replacing && locked && !evenIfLocked)
            throw new InvalidOperationException("This game is locked to its Glidepath version. Unlock it first.");
        if (replacing) VersionKeepService.Stage(game, VersionKeepService.CurrentDll(game)!);
        try { VersionKeepService.PutDll(_paths.CoreDll, targetDll); }
        catch
        {
            // the game is running, or an antivirus objects: its DLL is still there, and what "Go back" has stays the last good version.
            // Gone after all: what was saved of it just now is the last good one.
            try { if (VersionKeepService.CurrentDll(game) != null) VersionKeepService.Drop(game); else VersionKeepService.Commit(game); } catch { }
            throw;
        }
        if (replacing) VersionKeepService.Commit(game);
        _memory.SetInstalled(game.BinDir, true);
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
            if (File.Exists(TemplateFor(game, profileFileName))) CreateIni(game, targetIni, profileFileName);
        }

        if (game.Spec != null && !string.IsNullOrEmpty(game.Spec.RecipesFile))
        {
            string srcRec = Path.Combine(_paths.ProfilesDir, game.Spec.RecipesFile);
            string dstRec = Path.Combine(game.BinDir, "glidepath_recipes.bin");
            if (File.Exists(srcRec) && WantsShippedRecipe(srcRec, dstRec, game.ExePath)) File.Copy(srcRec, dstRec, true);
        }
        if (locked) VersionKeepService.SetLocked(game, true);   // still locked, now to this version
    }

    /// <summary>An update leaves the recipe that is there (often the player's own, from their play) unless ours is the better one for this game version.</summary>
    static bool WantsShippedRecipe(string shipped, string present, string exePath)
    {
        if (!File.Exists(present) || RecipeService.Read(present) is not { } have) return true;
        if (RecipeService.Read(shipped) is not { } ours) return false;
        ulong exe = RecipeService.ExeSize(exePath);
        if (exe != 0 && ours.ExeSize != exe) return false;
        return (exe != 0 && have.ExeSize != exe) || ours.Pipelines > have.Pipelines;
    }

    // everything Glidepath writes into a game's folder, except the remembered shaders and the player's benchmark runs
    static readonly string[] OwnFiles =
    {
        "glidepath.ini", "glidepath.ini.new", "glidepath.ini.before-optimize", "glidepath.ini.before-pack*", "glidepath.ini.before-go-back*",
        "glidepath_recipes.bin", "glidepath_rtrecipe.bin", "glidepath.log", "glidepath.last-launch.log", "glidepath.previous.log",
        "glidepath_hitches.txt", "glidepath_marks.txt", "glidepath_crash_*.log", "glidepath_exceptions.txt", "glidepath_frames.csv", "glidepath_bench.txt",
        "glidepath_engineini.txt", "glidepath_safemode.txt", "glidepath_safe.ini", "glidepath_status.txt", "glidepath_cvars.txt*", "glidepath_scout.txt",
        "glidepath_badcopies.bin", "glidepath_preload.txt", "glidepath_prebuild.txt", "glidepath_dlss.txt", "glidepath_needed.bin", "glidepath_reads.bin",
        "glidepath_scache.txt", "glidepath_jit_record.txt", "glidepath_w3tl.go", "glidepath_w3timeline.txt", "glidepath_keyprobe*.bin",
        "glidepath_input.ctl", "glidepath_autotune.json", "glidepath_update.tmp",
    };

    public void Uninstall(GameEntry game, bool deletePipelinesCache)
    {
        foreach (string dll in new[] { game.ProxyDll, "winmm.dll", "version.dll", "dinput8.dll", "dxgi.dll" }.Distinct(StringComparer.OrdinalIgnoreCase))
        {
            string p = Path.Combine(game.BinDir, dll);
            if (File.Exists(p) && IsGlidepathDll(p)) File.Delete(p);   // never someone else's DLL
        }
        VersionKeepService.Forget(game);
        _memory.SetInstalled(game.BinDir, false);
        foreach (string f in OwnFiles.SelectMany(p => Directory.GetFiles(game.BinDir, p)).Distinct(StringComparer.OrdinalIgnoreCase))
        {
            if (File.GetAttributes(f).HasFlag(FileAttributes.ReadOnly)) File.SetAttributes(f, FileAttributes.Normal);
            File.Delete(f);
        }
        string sessions = Path.Combine(game.BinDir, "glidepath_sessions");
        if (Directory.Exists(sessions)) try { Directory.Delete(sessions, true); } catch (IOException) { }
        if (deletePipelinesCache)
        {
            foreach (string n in new[] { "glidepath_pipelines.bin", "glidepath_rtpipelines.bin" })
            {
                string pp = Path.Combine(game.BinDir, n);
                if (File.Exists(pp)) File.Delete(pp);
            }
        }
    }

    public static bool IsGlidepathDll(string path)
    {
        try
        {
            AntivirusService.Touch(path);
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
