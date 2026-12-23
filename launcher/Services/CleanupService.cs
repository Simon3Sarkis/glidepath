using System.IO;
using System.Text;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

/// <summary>
/// GLIDEPATH 0.7.6: "Everything off" and "Clear everything".
/// Glidepath writes into two places: the game's folder (glidepath.ini, recordings, logs, pack add-ons) and the
/// game's own Engine.ini under %LOCALAPPDATA% (or Saved\Config beside the game), between the marker lines ue5.cpp
/// writes. Uninstall used to leave the Engine.ini lines behind; these helpers take both out.
/// </summary>
public static class CleanupService
{
    public const string EverythingOffFile = "Everything-Off.ini";
    public const string EssentialsFile = "Essentials.ini";

    // the same lines as ue5.cpp's MARK / MARK_END
    const string Mark = "; --- written by Glidepath at each launch (glidepath.ini [UE.SystemSettings]) ---";
    const string MarkEnd = "; --- end of Glidepath's settings ---";

    /// <summary>Takes Glidepath's lines out of the game's Engine.ini. Returns how many lines were removed.</summary>
    public static int RemoveEngineLines(GameEntry g)
    {
        string ini = IniService.IniPath(g);
        var values = File.Exists(ini) ? IniService.Read(ini) : new Dictionary<string, string>();

        // the lines Glidepath wrote: the list ue5.cpp keeps of last launch's lines, and the ini's own [UE.SystemSettings]
        var ours = new List<(string key, string val)>();
        string list = Path.Combine(g.BinDir, "glidepath_engineini.txt");
        if (File.Exists(list)) ours.AddRange(KeyValues(File.ReadAllLines(list)));
        if (File.Exists(ini)) ours.AddRange(KeyValues(SectionLines(File.ReadAllLines(ini), "UE.SystemSettings")));

        int removed = 0;
        foreach (string engineIni in EngineIniPaths(g, values.TryGetValue("UE:ConfigFolder", out var f) ? f.Trim() : ""))
        {
            int n = RemoveFrom(engineIni, ours);
            removed += n;
            if (n > 0 && engineIni.Equals(GameFolderFile(g), StringComparison.OrdinalIgnoreCase)) DropIfEmpty(engineIni);
        }
        return removed;
    }

    static IEnumerable<string> EngineIniPaths(GameEntry g, string folder)
    {
        var roots = new List<string>();
        string local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        if (folder.Length > 0 && !folder.Equals("auto", StringComparison.OrdinalIgnoreCase))
            roots.Add(folder.StartsWith('.') ? Path.GetFullPath(Path.Combine(g.BinDir, folder, "Saved", "Config"))
                                             : Path.Combine(local, folder, "Saved", "Config"));
        var (_, shown, found) = EngineTweaksService.FindConfigFolder(g);
        if (found) roots.Add(shown);
        foreach (string root in roots.Distinct(StringComparer.OrdinalIgnoreCase))
            foreach (string kind in new[] { "Windows", "WindowsNoEditor", "WinGDK" })
            {
                string p = Path.Combine(root, kind, "Engine.ini");
                if (File.Exists(p)) yield return p;
            }
        // [UE] GameFolderFile = 1 (Lies of P): the same lines in the game's own folder
        string own = GameFolderFile(g);
        if (File.Exists(own)) yield return own;
    }

    static string GameFolderFile(GameEntry g) => Path.GetFullPath(Path.Combine(g.BinDir, "..", "..", "Config", "UserEngine.ini"));

    /// <summary>A UserEngine.ini that was only there for Glidepath goes, and its folder when nothing else is in it.</summary>
    static void DropIfEmpty(string path)
    {
        if (!File.Exists(path) || File.GetAttributes(path).HasFlag(FileAttributes.ReadOnly)) return;
        if (File.ReadAllLines(path).Any(l => l.Trim() is { Length: > 0 } t && t[0] != ';' && !t.Equals("[SystemSettings]", StringComparison.OrdinalIgnoreCase))) return;
        File.Delete(path);
        string dir = Path.GetDirectoryName(path)!;
        if (!Directory.EnumerateFileSystemEntries(dir).Any()) Directory.Delete(dir);
    }

    static int RemoveFrom(string path, List<(string key, string val)> ours)
    {
        byte[] bytes = File.ReadAllBytes(path);
        Encoding enc = bytes.Length >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE ? Encoding.Unicode
                     : bytes.Length >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF ? new UTF8Encoding(true)
                     : new UTF8Encoding(false);
        string text = enc.GetString(bytes);
        if (text.Length > 0 && text[0] == '﻿') text = text[1..];
        string nl = text.Contains("\r\n") ? "\r\n" : "\n";
        var lines = text.Replace("\r\n", "\n").Split('\n');

        var keep = new List<string>();
        bool inBlock = false, inSys = false;
        int removed = 0;
        foreach (string raw in lines)
        {
            string t = raw.Trim();
            if (inBlock)
            {
                if (t == MarkEnd) { inBlock = false; removed++; continue; }
                if (!t.StartsWith('[')) { removed++; continue; }
                inBlock = false;   // a cut-off block: the section goes on
            }
            if (t.StartsWith('[')) inSys = t.Equals("[SystemSettings]", StringComparison.OrdinalIgnoreCase);
            else if (t == Mark) { inBlock = true; removed++; continue; }
            else if (t == MarkEnd) { removed++; continue; }
            else if (inSys && KeyValue(t) is (string k, string v) &&
                     ours.Any(o => o.key.Equals(k, StringComparison.OrdinalIgnoreCase) && o.val.Equals(v, StringComparison.OrdinalIgnoreCase)))
            { removed++; continue; }   // a line of Glidepath's that lost its marker lines (Wukong rewrites Engine.ini)
            keep.Add(raw);
        }
        // drop a [SystemSettings] header that is now empty and was only there for Glidepath's lines
        for (int i = keep.Count - 1; i >= 0; i--)
        {
            if (!keep[i].Trim().Equals("[SystemSettings]", StringComparison.OrdinalIgnoreCase)) continue;
            int j = i + 1;
            while (j < keep.Count && keep[j].Trim().Length == 0) j++;
            if (removed > 0 && (j == keep.Count || keep[j].Trim().StartsWith('['))) keep.RemoveRange(i, j - i);
        }
        if (removed == 0) return 0;

        var attrs = File.GetAttributes(path);
        bool readOnly = attrs.HasFlag(FileAttributes.ReadOnly);
        if (readOnly) File.SetAttributes(path, attrs & ~FileAttributes.ReadOnly);
        try { File.WriteAllText(path, string.Join(nl, keep), enc); }
        finally { if (readOnly) File.SetAttributes(path, attrs); }
        return removed;
    }

    /// <summary>
    /// The settings file "Everything off" and "Clear everything" write, known by its first lines. The Essentials setup holds
    /// nothing but [Glidepath] Enabled either, so its settings alone don't tell the two apart.
    /// </summary>
    public static bool IsEverythingOff(string iniPath)
    {
        try
        {
            return File.ReadLines(iniPath).Take(6).Any(l => l.Contains("Glidepath - everything off", StringComparison.OrdinalIgnoreCase)) &&
                   IniService.Read(iniPath).Keys.All(k => k.Equals("Glidepath:Enabled", StringComparison.OrdinalIgnoreCase));
        }
        catch { return false; }
    }

    /// <summary>
    /// Clear everything, Glidepath stays installed: Glidepath's Engine.ini lines and pack add-ons come out, every file
    /// Glidepath made in the game's folder is deleted (settings, recorded shaders, recipes, logs, sessions, safe-mode
    /// notes), and glidepath.ini is replaced with "everything off". Returns how many files and folders went.
    /// </summary>
    public static int ClearEverything(GameEntry g, PackService packs, string profilesDir)
    {
        RemoveEngineLines(g);
        int n = packs.RemoveExtras(g);
        // no DLL here any more: its lock and the version saved for "Go back" have nothing left to keep
        if (VersionKeepService.CurrentDll(g) == null) VersionKeepService.Forget(g);
        var dir = new DirectoryInfo(g.BinDir);
        foreach (var f in dir.EnumerateFiles("glidepath*"))
        {
            if (f.Name.Equals("glidepath.ini", StringComparison.OrdinalIgnoreCase)) continue;
            // only what Glidepath writes ("glidepath_..." and "glidepath.<log, ini ...>"): never programs, and never the app's own
            // files when someone unpacked it into the game's folder
            if (f.Name.Length < 10 || f.Name[9] is not ('_' or '.')) continue;
            if (f.Extension.ToLowerInvariant() is ".dll" or ".exe" or ".zip" or ".ico" or ".gppack") continue;
            if (f.Name.Equals("glidepath.default.ini", StringComparison.OrdinalIgnoreCase)) continue;
            if (f.Name.Equals(VersionKeepService.LockFile, StringComparison.OrdinalIgnoreCase)) continue;   // the DLL stays, so its lock does too
            if (f.IsReadOnly) f.IsReadOnly = false;
            f.Delete(); n++;
        }
        foreach (var d in dir.EnumerateDirectories("glidepath_*"))
        {
            if (d.Name.Equals(VersionKeepService.PreviousFolder, StringComparison.OrdinalIgnoreCase)) continue;
            try { d.Delete(true); n++; } catch (IOException) { }
        }
        // a game Glidepath isn't in gets no settings file: the next install would start switched off
        if (VersionKeepService.CurrentDll(g) != null) File.Copy(Path.Combine(profilesDir, EverythingOffFile), IniService.IniPath(g), true);
        else if (File.Exists(IniService.IniPath(g))) { File.Delete(IniService.IniPath(g)); n++; }
        return n;
    }

    static IEnumerable<string> SectionLines(IEnumerable<string> lines, string section)
    {
        bool inSec = false;
        foreach (string l in lines)
        {
            string t = l.Trim();
            if (t.StartsWith('[')) { inSec = t.Equals($"[{section}]", StringComparison.OrdinalIgnoreCase); continue; }
            if (inSec) yield return t;
        }
    }

    static IEnumerable<(string, string)> KeyValues(IEnumerable<string> lines)
    {
        foreach (string l in lines)
            if (KeyValue(l.Trim()) is (string k, string v)) yield return (k, v);
    }

    static (string, string)? KeyValue(string t)
    {
        if (t.Length == 0 || t[0] == ';' || t[0] == '#' || t[0] == '[') return null;
        int eq = t.IndexOf('=');
        if (eq <= 0) return null;
        return (t[..eq].Trim(), t[(eq + 1)..].Trim());
    }
}
