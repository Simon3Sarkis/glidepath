using System.IO;
using System.Text;
using System.Text.Json;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

// GLIDEPATH 0.7.9: a game that runs well keeps its Glidepath. Two things in the game's folder:
//   glidepath_locked.txt    the player locked this game's version: "Update games" leaves it alone, and replacing its
//                           DLL takes an explicit yes. It sits next to the DLL (not in the app's settings), so every
//                           copy of the Manager, and anyone who works in the folder by hand, sees it.
//   glidepath_previous\     the DLL, settings and recipes from before the last update, for "Go back"
public static class VersionKeepService
{
    public const string LockFile = "glidepath_locked.txt";
    public const string PreviousFolder = "glidepath_previous";
    const string StagedFolder = "glidepath_previous.new";
    const string InfoFile = "info.json";
    static readonly string[] ProxyNames = { "winmm.dll", "version.dll", "dinput8.dll", "dxgi.dll" };
    static readonly string[] KeptFiles = { "glidepath.ini", "glidepath_recipes.bin", "glidepath_rtrecipe.bin" };

    public class PreviousInfo
    {
        public string Version { get; set; } = "";
        public string Dll { get; set; } = "";
        public DateTime Saved { get; set; }
    }

    static string LockPath(GameEntry g) => Path.Combine(g.BinDir, LockFile);
    static string PreviousDir(GameEntry g) => Path.Combine(g.BinDir, PreviousFolder);

    // ---------------------------------------------------------------- the lock

    public static bool IsLocked(GameEntry g) => g.BinDir.Length > 0 && File.Exists(LockPath(g));

    /// <summary>The Glidepath version glidepath_locked.txt names; "" = not locked or not said.</summary>
    public static string LockedVersion(GameEntry g)
    {
        try
        {
            string? line = IsLocked(g) ? File.ReadLines(LockPath(g)).FirstOrDefault(l => l.StartsWith("Version", StringComparison.OrdinalIgnoreCase) && l.Contains('=')) : null;
            return line == null ? "" : line[(line.IndexOf('=') + 1)..].Trim();
        }
        catch { return ""; }
    }

    public static void SetLocked(GameEntry g, bool locked)
    {
        if (!locked) { File.Delete(LockPath(g)); return; }
        string dll = CurrentDll(g) ?? "";
        string version = dll.Length > 0 ? GameDiscoveryService.DetectDllVersion(dll) : "";
        File.WriteAllText(LockPath(g),
            "Glidepath is locked to this version in this game: it runs well, so don't replace the DLL.\r\n" +
            "To unlock it: Glidepath Manager > this game > Locked (or delete this file).\r\n\r\n" +
            $"Version = {version}\r\n" +
            $"File = {Path.GetFileName(dll)}\r\n" +
            $"MD5 = {(dll.Length > 0 ? Md5(dll) : "")}\r\n" +
            $"Locked = {DateTime.Now:yyyy-MM-dd HH:mm}\r\n", new UTF8Encoding(false));
    }

    static string Md5(string path) => Convert.ToHexString(System.Security.Cryptography.MD5.HashData(File.ReadAllBytes(path))).ToLowerInvariant();

    // ---------------------------------------------------------------- the DLL in the game's folder

    /// <summary>The Glidepath DLL the game loads, or null. The game's usual name first, then the other names.</summary>
    public static string? CurrentDll(GameEntry g) =>
        new[] { g.ProxyDll }.Concat(ProxyNames).Distinct(StringComparer.OrdinalIgnoreCase)
            .Select(n => Path.Combine(g.BinDir, n)).FirstOrDefault(p => File.Exists(p) && IniService.IsGlidepathDll(p));

    public static bool SameFile(string a, string b)
    {
        try { return new FileInfo(a).Length == new FileInfo(b).Length && File.ReadAllBytes(a).AsSpan().SequenceEqual(File.ReadAllBytes(b)); }
        catch { return false; }
    }

    /// <summary>
    /// Copies a DLL into place and dates it now. A copied file keeps its old date, and the version shown for a game
    /// comes from its log when that is newer than the DLL - so a game played after the DLL was built showed the wrong one.
    /// An antivirus that objects to the new file mustn't cost the game the one it has: the new one is tried under another
    /// name first, and when it is taken away after all, the old one goes back in.
    /// </summary>
    public static void PutDll(string from, string to)
    {
        string trial = Path.Combine(Path.GetDirectoryName(to)!, "glidepath_update.tmp");
        byte[]? old = null;
        if (File.Exists(to))
            try { AntivirusService.Touch(to); old = File.ReadAllBytes(to); }
            catch (Exception ex) when (AntivirusService.Blocked(ex)) { }   // the old one is blocked: nothing to keep, writing over it works
        try
        {
            if (old != null)
            {
                try { File.Copy(from, trial, true); AntivirusService.Touch(trial); }
                finally { try { File.Delete(trial); } catch { } }
            }
            File.Copy(from, to, true);
            AntivirusService.Touch(to);
        }
        catch (Exception ex) when (AntivirusService.Blocked(ex) || (ex is FileNotFoundException && File.Exists(from)))   // taken away at once: not found
        {
            throw AntivirusService.Error(Path.GetFileName(to), keepsOld: old != null && PutBack(to, old));
        }
        try { File.SetLastWriteTimeUtc(to, DateTime.UtcNow); } catch { }
    }

    /// <summary>The old DLL is in place (again). An antivirus can hold on to the path for a moment.</summary>
    static bool PutBack(string path, byte[] old)
    {
        for (int i = 0; i < 5; i++)
        {
            try
            {
                if (File.Exists(path) && File.ReadAllBytes(path).AsSpan().SequenceEqual(old)) return true;
                File.WriteAllBytes(path, old);
                AntivirusService.Touch(path);
                return true;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { Thread.Sleep(300); }
        }
        return false;
    }

    // ---------------------------------------------------------------- the version before the last update

    /// <summary>Copies the game's current DLL, settings and recipes aside. Commit keeps them, Drop forgets them.</summary>
    public static void Stage(GameEntry g, string dll)
    {
        string dir = Path.Combine(g.BinDir, StagedFolder);
        Drop(g);
        Directory.CreateDirectory(dir);
        File.Copy(dll, Path.Combine(dir, Path.GetFileName(dll)), true);
        foreach (string f in KeptFiles)
        {
            string p = Path.Combine(g.BinDir, f);
            if (File.Exists(p)) File.Copy(p, Path.Combine(dir, f), true);
        }
        var info = new PreviousInfo { Version = GameDiscoveryService.DetectDllVersion(dll), Dll = Path.GetFileName(dll), Saved = DateTime.Now };
        File.WriteAllText(Path.Combine(dir, InfoFile), JsonSerializer.Serialize(info));
    }

    public static void Commit(GameEntry g)
    {
        string staged = Path.Combine(g.BinDir, StagedFolder), dir = PreviousDir(g);
        if (!Directory.Exists(staged)) return;
        if (Directory.Exists(dir)) Directory.Delete(dir, true);
        Directory.Move(staged, dir);
    }

    public static void Drop(GameEntry g)
    {
        string staged = Path.Combine(g.BinDir, StagedFolder);
        if (Directory.Exists(staged)) Directory.Delete(staged, true);
    }

    /// <summary>What "Go back" would bring back, or null: nothing saved, or the game already runs it.</summary>
    public static PreviousInfo? Previous(GameEntry g)
    {
        try
        {
            string dir = PreviousDir(g), info = Path.Combine(dir, InfoFile);
            if (!File.Exists(info)) return null;
            var p = JsonSerializer.Deserialize<PreviousInfo>(File.ReadAllText(info));
            if (p == null || !ProxyNames.Contains(p.Dll, StringComparer.OrdinalIgnoreCase)) return null;   // never a path from a file
            string saved = Path.Combine(dir, p.Dll);
            if (!File.Exists(saved) || !IniService.IsGlidepathDll(saved)) return null;
            string? now = CurrentDll(g);
            return now != null && SameFile(now, saved) ? null : p;
        }
        catch { return null; }
    }

    /// <summary>
    /// Puts the version before the last update back, with the settings and recipes it had, and locks it: the player
    /// went back on purpose, so the next "Update games" must not undo it. Today's settings stay as glidepath.ini.before-go-back.
    /// </summary>
    public static PreviousInfo GoBack(GameEntry g)
    {
        var p = Previous(g) ?? throw new InvalidOperationException("There's no earlier version to go back to.");
        string dir = PreviousDir(g), target = Path.Combine(g.BinDir, p.Dll);
        if (File.Exists(target) && !IniService.IsGlidepathDll(target))
            throw new IOException($"{p.Dll} in this game's folder belongs to another mod. Remove or rename it first, or install Glidepath under a different name.");
        PutDll(Path.Combine(dir, p.Dll), target);   // first: it fails when the game is running, before anything else changed
        foreach (string n in ProxyNames)
        {
            string other = Path.Combine(g.BinDir, n);
            if (!n.Equals(p.Dll, StringComparison.OrdinalIgnoreCase) && File.Exists(other) && IniService.IsGlidepathDll(other)) File.Delete(other);
        }
        foreach (string f in KeptFiles)
        {
            string from = Path.Combine(dir, f), to = Path.Combine(g.BinDir, f);
            if (!File.Exists(from)) continue;
            if (f == "glidepath.ini" && File.Exists(to) && !SameFile(from, to)) File.Copy(to, to + ".before-go-back", true);
            File.Copy(from, to, true);
        }
        SetLocked(g, true);
        return p;
    }

    /// <summary>Uninstalling takes both away.</summary>
    public static void Forget(GameEntry g)
    {
        File.Delete(LockPath(g));
        Drop(g);
        if (Directory.Exists(PreviousDir(g))) Directory.Delete(PreviousDir(g), true);
        File.Delete(Path.Combine(g.BinDir, "glidepath.ini.before-go-back"));
    }
}
