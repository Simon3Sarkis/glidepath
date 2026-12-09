using System.Globalization;
using System.IO;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

/// <summary>
/// Benchmark runs (0.6.2): the benchmark key in the game (F7 by default) records a timed run to
/// glidepath_benchmarks\&lt;yyyyMMdd-HHmmss&gt;.frames, with the settings it ran with in the .ini
/// next to it. Same file format as the session recordings, so SessionService reads them.
/// </summary>
public static class BenchmarkService
{
    public static string Folder(GameEntry g) => Path.Combine(g.BinDir, "glidepath_benchmarks");

    /// <summary>The saved runs, oldest first (run 1 is the earliest).</summary>
    public static List<SessionFile> List(GameEntry g)
    {
        var list = new List<SessionFile>();
        string dir = Folder(g);
        if (!Directory.Exists(dir)) return list;
        foreach (string f in Directory.GetFiles(dir, "*.frames"))
        {
            if (!DateTime.TryParseExact(Path.GetFileNameWithoutExtension(f), "yyyyMMdd-HHmmss", CultureInfo.InvariantCulture,
                                        DateTimeStyles.None, out var start)) continue;
            long bytes;
            try { bytes = new FileInfo(f).Length; } catch { continue; }
            var sf = new SessionFile { FramesPath = f, Start = start, Bytes = bytes };
            if (sf.FrameCount < 60) continue;
            list.Add(sf);
        }
        list.Sort((a, b) => a.Start.CompareTo(b.Start));
        return list;
    }

    public static string Describe(SessionFile f, FrameStats? st)
    {
        string day = f.Start.Date == DateTime.Today ? Loc.T("Today") : f.Start.Date == DateTime.Today.AddDays(-1) ? Loc.T("Yesterday") : Loc.Date(f.Start, true, false);
        return st != null ? Loc.F("{0} {1} · {2} s", day, $"{f.Start:HH:mm}", $"{st.Seconds:F0}") : $"{day} {f.Start:HH:mm}";
    }

    /// <summary>The benchmark key and run length from the game's glidepath.ini.</summary>
    public static (string key, int seconds) Settings(GameEntry g)
    {
        var v = File.Exists(IniService.IniPath(g)) ? IniService.Read(IniService.IniPath(g)) : new();
        string key = v.TryGetValue("Benchmark:Key", out var k) && k.Trim().Length > 0 ? k.Trim() : "F7";
        int sec = v.TryGetValue("Benchmark:Seconds", out var s) && int.TryParse(s.Trim(), out int n) ? n : 60;
        return (key, sec);
    }

    public static void Delete(SessionFile f)
    {
        try { File.Delete(f.FramesPath); } catch { }
        try { if (File.Exists(f.IniPath)) File.Delete(f.IniPath); } catch { }
    }
}
