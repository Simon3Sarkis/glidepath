using System.Diagnostics;
using System.IO;
using System.Text;
using System.Text.Json;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

/// <summary>One shader cache file or folder that belongs to a single game.</summary>
public sealed class GameCache
{
    public string Kind { get; set; } = "";
    public string Path { get; set; } = "";
    public bool IsDir { get; set; }
    public long Bytes { get; set; }
}

/// <summary>A stutter test of one game: when it started, what it cleared, and the ini values it changed.</summary>
public sealed class StutterTest
{
    public string GameId { get; set; } = "";
    public string GameName { get; set; } = "";
    public DateTime StartedUtc { get; set; }
    public int Cleared { get; set; }
    public long ClearedBytes { get; set; }
    /// <summary>"Section:Key" → the value before the test (null = the key wasn't in the file).</summary>
    public Dictionary<string, string?> IniBefore { get; set; } = new();
}

/// <summary>
/// GLIDEPATH 0.7.2: a first-play ("cold") stutter test for one game. Deletes only THAT game's shader caches
/// (the game and the driver rebuild them as it's played) and turns on the hitch recorder; ending the test turns
/// the recorder settings back to what they were. Caches: Glidepath's recording, Unreal's .upipelinecache,
/// NVIDIA's DXCache files (by the exe name in their header, or the program id the probe finds), AMD's cache files and the Windows D3DSCache folder that names the exe.
/// </summary>
public static class StutterTestService
{
    static string Root => System.IO.Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GlidepathManager", "stutter_tests");

    static readonly (string Section, string Key, string Value)[] Diagnostics =
    {
        ("Diagnostics", "HitchRecorder", "1"),
        ("Diagnostics", "SampleHz", "1000"),
        ("Diagnostics", "Threads", "GameThread,RenderThread,RHIThread,Foreground Worker,Background Worker"),
        ("Diagnostics", "WaitStacks", "10"),
        ("Diagnostics", "BusyStacks", "8"),
        ("Diagnostics", "TopSelf", "20"),
        ("Advanced", "Logging", "2"),
        ("Advanced", "FrameTimes", "1"),
    };
    static readonly Dictionary<string, string> DiagnosticsDefault = new(StringComparer.OrdinalIgnoreCase)
    {
        ["Diagnostics:HitchRecorder"] = "0", ["Diagnostics:SampleHz"] = "1000", ["Diagnostics:Threads"] = "GameThread,RenderThread,RHIThread",
        ["Diagnostics:WaitStacks"] = "0", ["Diagnostics:BusyStacks"] = "0", ["Diagnostics:TopSelf"] = "8",
        ["Advanced:Logging"] = "2", ["Advanced:FrameTimes"] = "1",
    };

    static string StatePath(GameEntry g)
    {
        var bad = System.IO.Path.GetInvalidFileNameChars();
        return System.IO.Path.Combine(Root, new string(g.Id.Select(c => bad.Contains(c) ? '_' : c).ToArray()) + ".json");
    }

    /// <summary>The unfinished test of this game, if there is one.</summary>
    public static StutterTest? Active(GameEntry g)
    {
        try { return File.Exists(StatePath(g)) ? JsonSerializer.Deserialize<StutterTest>(File.ReadAllText(StatePath(g))) : null; }
        catch { return null; }
    }

    public static bool IsRunning(GameEntry g)
    {
        try { return Process.GetProcessesByName(System.IO.Path.GetFileNameWithoutExtension(g.ExeName)).Length > 0; }
        catch { return false; }
    }

    /// <summary>
    /// NVIDIA drivers since ~2024 name each program's cache pair "&lt;kind 8 hex&gt;&lt;program id 8 hex&gt;.nvph" and no longer
    /// write the exe name into the file. glidepath-precompile.exe --cache-probe runs a moment under the game's exe name,
    /// compiles one new shader and prints the id whose pair changed ("NVCACHE id file file").
    /// </summary>
    static List<string> NvidiaIds(GameEntry g, string? precompileExe)
    {
        var ids = new List<string>();
        if (string.IsNullOrEmpty(precompileExe) || !File.Exists(precompileExe)) return ids;
        try
        {
            var psi = new ProcessStartInfo(precompileExe, $"--cache-probe --stage-exe \"{System.IO.Path.GetFileName(g.ExeName)}\"")
            { RedirectStandardOutput = true, RedirectStandardError = true, UseShellExecute = false, CreateNoWindow = true };
            using var p = Process.Start(psi);
            if (p == null) return ids;
            var err = p.StandardError.ReadToEndAsync();
            string output = p.StandardOutput.ReadToEnd();
            if (!p.WaitForExit(60000)) { try { p.Kill(true); } catch { } return ids; }
            foreach (var line in output.Split('\n'))
            {
                var parts = line.Trim().Split(' ', StringSplitOptions.RemoveEmptyEntries);
                if (parts.Length >= 2 && parts[0] == "NVCACHE" && parts[1].Length == 8 && parts[1].All(Uri.IsHexDigit)) ids.Add(parts[1].ToLowerInvariant());
            }
        }
        catch { }
        return ids;
    }

    /// <summary>Every shader cache that belongs to this game (and only to it).</summary>
    public static List<GameCache> FindCaches(GameEntry g, string? precompileExe = null)
    {
        var list = new List<GameCache>();
        void AddFile(string kind, string path)
        {
            try { if (File.Exists(path)) list.Add(new GameCache { Kind = kind, Path = path, Bytes = new FileInfo(path).Length }); } catch { }
        }

        AddFile("Glidepath's shader recording", System.IO.Path.Combine(g.BinDir, "glidepath_pipelines.bin"));

        if (g.Engine.StartsWith("UE", StringComparison.OrdinalIgnoreCase))
        {
            var (_, configDir, found) = EngineTweaksService.FindConfigFolder(g);
            string? saved = found ? System.IO.Path.GetDirectoryName(configDir) : null;
            if (saved != null && Directory.Exists(saved))
                foreach (var f in Directory.EnumerateFiles(saved, "*.upipelinecache", SearchOption.TopDirectoryOnly))
                    AddFile("The game's own shader cache", f);
        }

        string local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        string localLow = System.IO.Path.Combine(System.IO.Path.GetDirectoryName(local)!, "LocalLow");
        byte[] exe = Encoding.ASCII.GetBytes(System.IO.Path.GetFileName(g.ExeName).ToLowerInvariant());
        byte[] exeAnyCase = Encoding.ASCII.GetBytes(System.IO.Path.GetFileName(g.ExeName));

        // NVIDIA: older drivers write the lower-case exe name near the start of each .nvph file; newer ones name the
        // file pair after a program id (found by the probe)
        var nvDirs = new[] { System.IO.Path.Combine(local, "NVIDIA", "DXCache"), System.IO.Path.Combine(localLow, "NVIDIA", "PerDriverVersion", "DXCache"),
                             System.IO.Path.Combine(localLow, "NVIDIA", "DXCache") };
        var nvIds = Directory.Exists(nvDirs[0]) ? NvidiaIds(g, precompileExe) : new List<string>();
        foreach (var dir in nvDirs)
        {
            if (!Directory.Exists(dir)) continue;
            foreach (var f in SafeFiles(dir, "*.nvph"))
            {
                string name = System.IO.Path.GetFileNameWithoutExtension(f).ToLowerInvariant();
                bool byId = name.Length == 16 && nvIds.Contains(name.Substring(8));
                if (byId || HeadContains(f, 512, exe)) AddFile("Graphics driver cache (NVIDIA)", f);
            }
        }
        // AMD: same idea, the exe name is near the start of each file
        foreach (var dir in new[] { System.IO.Path.Combine(local, "AMD", "DxcCache"), System.IO.Path.Combine(local, "AMD", "DxCache"), System.IO.Path.Combine(local, "AMD", "VkCache") })
        {
            if (!Directory.Exists(dir)) continue;
            foreach (var f in SafeFiles(dir, "*"))
                if (HeadContains(f, 4096, exe) || HeadContains(f, 4096, exeAnyCase)) AddFile("Graphics driver cache (AMD)", f);
        }
        // Windows' own D3D shader cache: one folder per program; its database names the exe
        string d3ds = System.IO.Path.Combine(local, "D3DSCache");
        if (Directory.Exists(d3ds))
            foreach (var dir in Directory.EnumerateDirectories(d3ds))
            {
                bool mine = SafeFiles(dir, "*.dxcache").Any(f => FileContains(f, exeAnyCase) || FileContains(f, exe));
                if (!mine) continue;
                long bytes = SafeFiles(dir, "*").Sum(f => { try { return new FileInfo(f).Length; } catch { return 0L; } });
                list.Add(new GameCache { Kind = "Windows shader cache", Path = dir, IsDir = true, Bytes = bytes });
            }
        return list;
    }

    static IEnumerable<string> SafeFiles(string dir, string pattern)
    {
        try { return Directory.GetFiles(dir, pattern); } catch { return Array.Empty<string>(); }
    }

    static bool HeadContains(string path, int count, byte[] needle)
    {
        try
        {
            using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            var buf = new byte[Math.Min(count, (int)Math.Min(fs.Length, count))];
            int n = fs.Read(buf, 0, buf.Length);
            return HasName(buf.AsSpan(0, n), needle);
        }
        catch { return false; }
    }

    /// <summary>The exe name as a whole name: "game.exe" must not match inside "mygame.exe".</summary>
    static bool HasName(ReadOnlySpan<byte> hay, byte[] needle)
    {
        int from = 0;
        while (from <= hay.Length - needle.Length)
        {
            int i = hay.Slice(from).IndexOf(needle);
            if (i < 0) return false;
            i += from;
            if (i == 0 || !IsNameByte(hay[i - 1])) return true;
            from = i + 1;
        }
        return false;
    }
    static bool IsNameByte(byte b) => (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') || b == '_' || b == '-' || b == '.' || b == ' ';

    static bool FileContains(string path, byte[] needle)
    {
        try
        {
            using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            var buf = new byte[1 << 20];
            int carry = 0; long read = 0;
            while (read < 32L << 20)   // the program name is in the first part of the database
            {
                int n = fs.Read(buf, carry, buf.Length - carry);
                if (n <= 0) break;
                read += n;
                int len = carry + n;
                if (HasName(buf.AsSpan(0, len), needle)) return true;
                // carry the last bytes over, so a name split between two reads is still found
                carry = Math.Min(needle.Length, len);   // one byte more than the name: the byte before it decides a whole-name match
                Buffer.BlockCopy(buf, len - carry, buf, 0, carry);
            }
        }
        catch { }
        return false;
    }

    /// <summary>Deletes this game's shader caches and turns on stutter recording. Files in use are left and listed in <paramref name="skipped"/>.</summary>
    public static StutterTest Start(GameEntry g, IniService ini, List<GameCache> caches, out List<string> skipped)
    {
        skipped = new List<string>();
        if (IsRunning(g)) throw new InvalidOperationException("running");
        var t = Active(g) ?? new StutterTest { GameId = g.Id, GameName = g.Name };
        t.StartedUtc = DateTime.UtcNow;

        // the values from before the first start of this test, so ending it puts back the player's own
        if (t.IniBefore.Count == 0)
        {
            string iniPath = IniService.IniPath(g);
            var before = File.Exists(iniPath) ? IniService.Read(iniPath) : new Dictionary<string, string>();
            foreach (var (s, k, _) in Diagnostics)
                t.IniBefore[$"{s}:{k}"] = before.TryGetValue($"{s}:{k}", out var v) ? v : null;
        }
        // first what can fail, then the caches: a game folder Windows doesn't let us write to costs nobody their shader caches
        Directory.CreateDirectory(Root);
        File.WriteAllText(StatePath(g), JsonSerializer.Serialize(t));
        try { ini.Write(g, Diagnostics); }
        catch { if (t.Cleared == 0) File.Delete(StatePath(g)); throw; }

        foreach (var c in caches)   // the list the player was shown and agreed to
        {
            try
            {
                if (c.IsDir) Directory.Delete(c.Path, true); else File.Delete(c.Path);
                t.Cleared++; t.ClearedBytes += c.Bytes;
            }
            catch { skipped.Add(c.Path); }
        }

        File.WriteAllText(StatePath(g), JsonSerializer.Serialize(t, new JsonSerializerOptions { WriteIndented = true }));
        return t;
    }

    /// <summary>Ends the test: the stutter recording settings go back to what they were. The caches the game built meanwhile stay.</summary>
    public static void End(GameEntry g, IniService ini, StutterTest t)
    {
        var back = t.IniBefore.Select(kv =>
        {
            var parts = kv.Key.Split(':', 2);
            string value = kv.Value ?? (DiagnosticsDefault.TryGetValue(kv.Key, out var d) ? d : "0");
            return (parts[0], parts[1], value);
        }).ToList();
        if (File.Exists(IniService.IniPath(g))) ini.Write(g, back);
        File.Delete(StatePath(g));
    }
}
