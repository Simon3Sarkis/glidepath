using System.Globalization;
using System.IO;
using System.IO.Compression;
using System.Text;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

/// <summary>One recorded play session: glidepath_sessions\&lt;yyyyMMdd-HHmmss&gt;.frames (+ .ini).</summary>
public class SessionFile
{
    public string FramesPath { get; init; } = "";
    public string IniPath => Path.ChangeExtension(FramesPath, ".ini");
    public DateTime Start { get; init; }
    public long Bytes { get; init; }
    public int FrameCount => (int)Math.Max(0, (Bytes - SessionService.HeaderBytes) / SessionService.RecordBytes);
    public string Label { get; set; } = "";
    public override string ToString() => Label;
}

/// <summary>Frame times of one session (or part of one) and what they add up to.</summary>
public class FrameStats
{
    public int Frames { get; set; }
    public double Seconds { get; set; }
    public double AvgFps { get; set; }
    public double Low1Fps { get; set; }      // frame rate at the 99th percentile frame time
    public double Low01Fps { get; set; }     // ... at the 99.9th
    public double WorstMs { get; set; }
    public int Stutters { get; set; }        // frames at or over the stutter limit
    public int LoadingPauses { get; set; }   // frames of 1 s or more (left out of everything above)
    public double StuttersPerMin => Seconds > 0 ? Stutters / (Seconds / 60.0) : 0;
}

public class SessionData
{
    public SessionFile File { get; init; } = new();
    public float[] Ms { get; init; } = Array.Empty<float>();
    public byte[] Flags { get; init; } = Array.Empty<byte>();
    public bool HasFixOff => Flags.Any(f => (f & 1) == 0);
}

public record CompareRow(string Metric, string A, string B, string Change, int Better);   // Better: 1 = B better, -1 = worse, 0 = same

public static class SessionService
{
    public const int HeaderBytes = 32, RecordBytes = 8;
    public const double PauseMs = 1000;

    public static string Folder(GameEntry g) => Path.Combine(g.BinDir, "glidepath_sessions");

    /// <summary>The recorded sessions, newest first.</summary>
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
            if (sf.FrameCount < 60) continue;   // started and closed right away
            list.Add(sf);
        }
        list.Sort((a, b) => b.Start.CompareTo(a.Start));
        return list;
    }

    public static SessionData Load(SessionFile f)
    {
        using var fs = new FileStream(f.FramesPath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        using var br = new BinaryReader(fs);
        if (fs.Length < HeaderBytes || new string(br.ReadChars(4)) != "GPFT") throw new InvalidDataException("Not a Glidepath frame-time file.");
        fs.Position = HeaderBytes;
        int n = (int)((fs.Length - HeaderBytes) / RecordBytes);
        var ms = new float[n];
        var flags = new byte[n];
        for (int i = 0; i < n; i++)
        {
            ms[i] = br.ReadSingle();
            flags[i] = br.ReadByte();
            br.ReadBytes(3);
        }
        return new SessionData { File = f, Ms = ms, Flags = flags };
    }

    /// <summary>Stats over the frames that pass `include` (all when null). Frames of 1 s or more are loading pauses and left out.</summary>
    public static FrameStats Compute(SessionData d, double stutterMs, Func<int, bool>? include = null)
    {
        var st = new FrameStats();
        var times = new List<float>(d.Ms.Length);
        double total = 0;
        for (int i = 1; i < d.Ms.Length; i++)   // the first frame includes the game's startup
        {
            if (include != null && !include(i)) continue;
            float m = d.Ms[i];
            if (m <= 0) continue;
            if (m >= PauseMs) { st.LoadingPauses++; continue; }
            times.Add(m);
            total += m;
            if (m >= stutterMs) st.Stutters++;
            if (m > st.WorstMs) st.WorstMs = m;
        }
        st.Frames = times.Count;
        st.Seconds = total / 1000.0;
        if (times.Count == 0) return st;
        st.AvgFps = st.Frames / st.Seconds;
        times.Sort();
        double P(double q) => times[Math.Min(times.Count - 1, (int)(times.Count * q))];
        st.Low1Fps = 1000.0 / P(0.99);
        st.Low01Fps = 1000.0 / P(0.999);
        return st;
    }

    public static List<CompareRow> Compare(FrameStats a, FrameStats b)
    {
        static int Dir(double a, double b, bool higherBetter, double tol)
        {
            if (Math.Abs(b - a) <= tol) return 0;
            return (b > a) == higherBetter ? 1 : -1;
        }
        static string Pct(double a, double b) => a > 0 ? $"{(b - a) / a * 100:+0;-0;0}%" : "";
        return new List<CompareRow>
        {
            new("Average frame rate", $"{a.AvgFps:F0} fps", $"{b.AvgFps:F0} fps", Pct(a.AvgFps, b.AvgFps), Dir(a.AvgFps, b.AvgFps, true, a.AvgFps * 0.02)),
            new("1% low", $"{a.Low1Fps:F0} fps", $"{b.Low1Fps:F0} fps", Pct(a.Low1Fps, b.Low1Fps), Dir(a.Low1Fps, b.Low1Fps, true, a.Low1Fps * 0.03)),
            new("0.1% low", $"{a.Low01Fps:F0} fps", $"{b.Low01Fps:F0} fps", Pct(a.Low01Fps, b.Low01Fps), Dir(a.Low01Fps, b.Low01Fps, true, a.Low01Fps * 0.05)),
            new("Stutters per minute", $"{a.StuttersPerMin:F1}", $"{b.StuttersPerMin:F1}", Pct(a.StuttersPerMin, b.StuttersPerMin),
                Dir(a.StuttersPerMin, b.StuttersPerMin, false, Math.Max(0.2, a.StuttersPerMin * 0.1))),
            new("Worst frame", $"{a.WorstMs:F0} ms", $"{b.WorstMs:F0} ms", Pct(a.WorstMs, b.WorstMs), Dir(a.WorstMs, b.WorstMs, false, Math.Max(3, a.WorstMs * 0.1))),
            new("Time measured", $"{a.Seconds / 60:F1} min", $"{b.Seconds / 60:F1} min", "", 0),
        };
    }

    /// <summary>Settings that differ between two glidepath.ini snapshots: "Section › Key: a → b".</summary>
    public static List<string> SettingsDiff(string iniA, string iniB)
    {
        var a = File.Exists(iniA) ? ReadAll(iniA) : new();
        var b = File.Exists(iniB) ? ReadAll(iniB) : new();
        var list = new List<string>();
        bool engine = new[] { a, b }.Any(x => (SetupService.Value(x, "UE:Enabled") ?? "0") != "0");
        foreach (string k in a.Keys.Union(b.Keys, StringComparer.OrdinalIgnoreCase).OrderBy(k => k, StringComparer.OrdinalIgnoreCase))
        {
            a.TryGetValue(k, out var va); b.TryGetValue(k, out var vb);
            if (string.Equals(va, vb, StringComparison.OrdinalIgnoreCase)) continue;
            if (SetupService.DefaultOf(k) is string dll && string.Equals(va ?? dll, vb ?? dll, StringComparison.OrdinalIgnoreCase)) continue;   // the DLL's own value, written out in one of them
            if (SetupService.WorkedOut(k) && (va == null || vb == null)) continue;
            if (!engine && k.StartsWith("UE.SystemSettings:", StringComparison.OrdinalIgnoreCase)) continue;   // never reached the game
            int sep = k.IndexOf(':');
            string name = sep > 0 ? $"{k[..sep]} › {k[(sep + 1)..]}" : k;
            var def = sep > 0 ? SettingCatalog.Find(k[..sep], k[(sep + 1)..]) : null;
            // written out in one file and left at its default in the other: the same setting
            if (def != null && string.Equals(va ?? def.Default, vb ?? def.Default, StringComparison.OrdinalIgnoreCase)) continue;
            if (def != null) name = Loc.T(def.Label);
            string Show(string? v)
            {
                if (v == null) return def != null ? Show(def.Default) + Loc.T(" (default)") : Loc.T("(not set)");
                if (def?.Kind == SettingKind.Toggle) return Loc.T(v == "0" ? "Off" : "On");
                var opt = def?.Options?.FirstOrDefault(o => o.Value.Equals(v, StringComparison.OrdinalIgnoreCase));
                return opt?.Label is string l ? Loc.T(l) : def?.Unit is { Length: > 0 } u ? $"{v} {Loc.T(u)}" : v;
            }
            list.Add($"{name}: {Show(va)} → {Show(vb)}");
        }
        return list;
    }

    // every key=value with its section, including [UE.SystemSettings]
    static Dictionary<string, string> ReadAll(string ini) => IniService.Read(ini);

    public static string Describe(SessionFile f)
    {
        string day = f.Start.Date == DateTime.Today ? Loc.T("Today") : f.Start.Date == DateTime.Today.AddDays(-1) ? Loc.T("Yesterday") : Loc.Date(f.Start, true, false);
        double minutes = (System.IO.File.GetLastWriteTime(f.FramesPath) - f.Start).TotalMinutes;   // last frame written ≈ end
        return minutes >= 1 ? Loc.F("{0} {1} · {2} min", day, $"{f.Start:HH:mm}", $"{minutes:F0}") : Loc.F("{0} {1} · under a minute", day, $"{f.Start:HH:mm}");
    }

    // ------------------------------------------------------------------ report

    /// <summary>
    /// A zip to attach to a bug report or GitHub issue: the log, settings, the newest session's
    /// frame times and a plain-text summary. Paths under the user's profile are replaced by
    /// %USERPROFILE% and the Windows user name by "user", so the files don't name the person.
    /// </summary>
    public static void ExportReport(GameEntry g, HardwareInfo hw, string zipPath, string summaryText)
    {
        string profile = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
        string user = Environment.UserName;
        string Scrub(string text)
        {
            // Glidepath 0.6.9 to 0.8.0 wrote the title of whatever window came in front of the game: a web page, a mail, a chat
            text = System.Text.RegularExpressions.Regex.Replace(text, @"(another window took the foreground): class '.*?' title '.*?' pid \d+[^\r\n]*", "$1",
                                                                System.Text.RegularExpressions.RegexOptions.Singleline);
            text = text.Replace(profile, "%USERPROFILE%", StringComparison.OrdinalIgnoreCase);
            if (user.Length >= 3) text = text.Replace(user, "user", StringComparison.OrdinalIgnoreCase);
            return text;
        }
        if (File.Exists(zipPath)) File.Delete(zipPath);
        using var zip = ZipFile.Open(zipPath, ZipArchiveMode.Create);
        void AddText(string name, string text)
        {
            var e = zip.CreateEntry(name, CompressionLevel.Optimal);
            using var w = new StreamWriter(e.Open(), new UTF8Encoding(false));
            w.Write(Scrub(text));
        }
        string ReadShared(string p)
        {
            using var fs = new FileStream(p, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            using var sr = new StreamReader(fs);
            return sr.ReadToEnd();
        }
        AddText("summary.txt", summaryText);
        foreach (string f in new[] { "glidepath.log", "glidepath.last-launch.log", "glidepath.ini", "glidepath_marks.txt", "glidepath_hitches.txt" })
        {
            string p = Path.Combine(g.BinDir, f);
            if (File.Exists(p)) AddText(f, ReadShared(p));
        }
        foreach (string crash in Directory.Exists(g.BinDir) ? Directory.GetFiles(g.BinDir, "glidepath_crash_*.log").OrderByDescending(File.GetLastWriteTimeUtc).Take(3) : Enumerable.Empty<string>())
            AddText(Path.GetFileName(crash), ReadShared(crash));
        var newest = List(g).FirstOrDefault();
        if (newest != null)
        {
            var e = zip.CreateEntry("session/" + Path.GetFileName(newest.FramesPath), CompressionLevel.Optimal);
            using (var src = new FileStream(newest.FramesPath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
            using (var dst = e.Open())
                src.CopyTo(dst);
            if (File.Exists(newest.IniPath)) AddText("session/" + Path.GetFileName(newest.IniPath), ReadShared(newest.IniPath));
        }
    }
}
