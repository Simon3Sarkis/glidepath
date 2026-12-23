using System.Globalization;
using System.IO;
using System.Text.RegularExpressions;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

public static class LogParserService
{
    private static readonly Regex RxStats = new(
        @"^STATS 30 s:\s*(\d+) frames,\s*avg ([0-9.]+) ms,\s*worst ([0-9.]+) ms,\s*hitches (\d+)\s*\|\s*creates (\d+).*?thread-ms in creates ([0-9.]+) \(residency wait ([0-9.]+)\)\s*\|\s*pipelines (\d+).*?VRAM (\d+) of (\d+) MB",
        RegexOptions.Compiled);

    private static readonly Regex RxHitch = new(
        @"^HITCH ([0-9.]+) ms \| creates (\d+) \(committed (\d+), sub (\d+).*?thread-ms in creates ([0-9.]+) \(residency wait ([0-9.]+)\).*?pipelines (\d+) ([0-9.]+) ms.*?top:\s*(.+?)\s*\|\s*ends at ([0-9.]+) ms",
        RegexOptions.Compiled);

    // GLIDEPATH 0.7.7: CAUSE <ms> ms at <t> ms | kind | confidence | subject | details[ | also: ...]
    private static readonly Regex RxCause = new(
        @"^CAUSE ([0-9.]+) ms at ([0-9.]+) ms \| ([a-z]+) \| ([a-z]+) \| ([^|]*)\| (.*)$", RegexOptions.Compiled);

    private static readonly Regex RxShaders = new(
        @"^SHADERS:\s*game asked (\d+)\s*\|\s*served at once (\d+)\s*\|\s*compiled by the driver (\d+)",
        RegexOptions.Compiled);

    private static readonly Regex RxHitchExtra = new(
        @"\) ([0-9.]+) MB \|.*?other KMT waits ([0-9.]+)", RegexOptions.Compiled);
    private static readonly Regex RxSpill = new(@"VRAM (\d+) of (\d+) MB budget, (\d+) MB in system RAM", RegexOptions.Compiled);
    private static readonly Regex RxNewToFile = new(@"new to the file (\d+)", RegexOptions.Compiled);
    private static readonly Regex RxLeftKind = new(@"\s*(.+?) (\d+)\s*$", RegexOptions.Compiled);
    private static readonly Regex RxFellBackCap = new(@"fell back \((\d+) at a pool cap\)", RegexOptions.Compiled);
    private static readonly Regex RxNotResFlag = new(@"heap flags 0x([0-9A-Fa-f]+)", RegexOptions.Compiled);
    private static readonly Regex RxPlaced = new(@"placed (\d+)", RegexOptions.Compiled);
    private static readonly Regex RxStandIns = new(@"ready after avg ([0-9.]+) ms.*?draws skipped (\d+)", RegexOptions.Compiled);

    /// <summary>A log line without the time "Log detail: Everything" puts in front of each ("    12.345| SHADERS: ...").</summary>
    public static string Bare(string line)
    {
        int bar = line.IndexOf("| ", StringComparison.Ordinal);
        if (bar is < 5 or > 24) return line;
        for (int i = 0; i < bar; i++) if (line[i] is not (' ' or '.' or (>= '0' and <= '9'))) return line;
        return line[(bar + 2)..];
    }

    public static LogSummary Parse(string binDir)
    {
        var sum = new LogSummary();
        string logPath = Path.Combine(binDir, "glidepath.log");
        sum.LogPath = logPath;

        if (Directory.Exists(binDir))
        {
            sum.CrashFiles = Directory.GetFiles(binDir, "glidepath_crash_*.log")
                .OrderByDescending(File.GetLastWriteTimeUtc)
                .ToList();
            sum.CrashCount = sum.CrashFiles.Count;
        }

        if (!File.Exists(logPath)) return sum;
        sum.HasLog = true;
        sum.LogTime = File.GetLastWriteTime(logPath);

        var hitches = new List<HitchEvent>();
        int winIdx = 0;

        using var fs = new FileStream(logPath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
        using var sr = new StreamReader(fs);
        string? line;
        while ((line = sr.ReadLine()) != null)
        {
            line = Bare(line);
            if (string.IsNullOrEmpty(sum.VersionLine) && line.StartsWith("--- Glidepath v"))
            {
                sum.VersionLine = line.Trim();
                var mv = Regex.Match(line, @"Glidepath v([0-9.]+)");
                if (mv.Success) sum.ParsedVersion = mv.Groups[1].Value;
            }
            else if (line.StartsWith("graphics memory:")) sum.GpuLine = line.Trim();
            else if (line.StartsWith("CPU:")) sum.CacheCoresLine = line.Trim();
            else if (line.StartsWith("SHADERS: game asked"))
            {
                sum.ShadersLine = line.Trim();
                var ms = RxShaders.Match(line);
                if (ms.Success)
                {
                    sum.ShadersAsked = int.Parse(ms.Groups[1].Value, CultureInfo.InvariantCulture);
                    sum.ShadersServed = int.Parse(ms.Groups[2].Value, CultureInfo.InvariantCulture);
                    sum.ShadersCompiled = int.Parse(ms.Groups[3].Value, CultureInfo.InvariantCulture);
                }
                var nf = RxNewToFile.Match(line);
                if (nf.Success) sum.ShadersNewToFile = int.Parse(nf.Groups[1].Value, CultureInfo.InvariantCulture);
            }
            else if (line.StartsWith("SHADERS: preload done")) sum.PreloadDone = true;
            else if (line.StartsWith("SHADERS: stand-ins "))
            {
                var mst = RxStandIns.Match(line);
                if (mst.Success)
                {
                    sum.StandInsAvgMs = (int)Math.Round(double.Parse(mst.Groups[1].Value, CultureInfo.InvariantCulture));
                    sum.StandInsDrawsSkipped = int.Parse(mst.Groups[2].Value, CultureInfo.InvariantCulture);
                }
            }
            else if (line.StartsWith("display:")) sum.DisplayLine = line.Trim();
            else if (line.StartsWith("SUB left with the game"))
            {
                int colon = line.IndexOf(':');
                foreach (string part in line[(colon + 1)..].Split('|'))
                {
                    var mk = RxLeftKind.Match(part);
                    if (mk.Success) sum.LeftWithGame[mk.Groups[1].Value.Trim()] = int.Parse(mk.Groups[2].Value, CultureInfo.InvariantCulture);
                }
            }
            else if (line.StartsWith("SUB: heap flags 0x") || line.StartsWith("RT: the game's first render target"))
            {
                var mf = RxNotResFlag.Match(line);
                if (mf.Success && int.TryParse(mf.Groups[1].Value, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out int flags) && (flags & 0x800) != 0)
                    sum.HasNotResidentFlags = true;
            }
            else if (line.StartsWith("AHEAD:")) sum.AheadLine = line.Trim();
            else if (line.StartsWith("MARK ") && line.Contains("by the player")) sum.Marks++;
            else if (line.StartsWith("SUB fix "))
            {
                sum.SubSummaryLine = line.Trim();
                var mc = RxFellBackCap.Match(line);
                if (mc.Success) sum.FellBackAtCap = Math.Max(sum.FellBackAtCap, int.Parse(mc.Groups[1].Value, CultureInfo.InvariantCulture));
            }
            else if (line.StartsWith("STATS 30 s:"))
            {
                var m = RxStats.Match(line);
                if (m.Success)
                {
                    winIdx++;
                    var w = new StatsWindow
                    {
                        WindowIndex = winIdx,
                        Frames = int.Parse(m.Groups[1].Value, CultureInfo.InvariantCulture),
                        AvgMs = double.Parse(m.Groups[2].Value, CultureInfo.InvariantCulture),
                        WorstMs = double.Parse(m.Groups[3].Value, CultureInfo.InvariantCulture),
                        Hitches = int.Parse(m.Groups[4].Value, CultureInfo.InvariantCulture),
                        Creates = int.Parse(m.Groups[5].Value, CultureInfo.InvariantCulture),
                        CreateMs = double.Parse(m.Groups[6].Value, CultureInfo.InvariantCulture),
                        ResidencyWaitMs = double.Parse(m.Groups[7].Value, CultureInfo.InvariantCulture),
                        Pipelines = int.Parse(m.Groups[8].Value, CultureInfo.InvariantCulture),
                        VramMB = int.Parse(m.Groups[9].Value, CultureInfo.InvariantCulture),
                        VramBudgetMB = int.Parse(m.Groups[10].Value, CultureInfo.InvariantCulture)
                    };
                    sum.StatsWindows.Add(w);
                    sum.TotalFrames += w.Frames;
                    sum.TotalHitches += w.Hitches;
                    if (w.WorstMs > sum.OverallWorstMs) sum.OverallWorstMs = w.WorstMs;
                    var sp = RxSpill.Match(line);
                    if (sp.Success)
                    {
                        sum.MaxVramMB = Math.Max(sum.MaxVramMB, int.Parse(sp.Groups[1].Value, CultureInfo.InvariantCulture));
                        sum.VramBudgetMB = int.Parse(sp.Groups[2].Value, CultureInfo.InvariantCulture);
                        sum.MaxSystemRamSpillMB = Math.Max(sum.MaxSystemRamSpillMB, int.Parse(sp.Groups[3].Value, CultureInfo.InvariantCulture));
                    }
                }
            }
            else if (line.StartsWith("CAUSE "))
            {
                var c = RxCause.Match(line);
                if (c.Success)
                    sum.Causes.Add(new CauseEvent
                    {
                        FrameMs = double.Parse(c.Groups[1].Value, CultureInfo.InvariantCulture),
                        AtSec = double.Parse(c.Groups[2].Value, CultureInfo.InvariantCulture) / 1000.0,
                        Kind = c.Groups[3].Value.Trim(),
                        Confidence = c.Groups[4].Value.Trim(),
                        Subject = c.Groups[5].Value.Trim(),
                        Detail = c.Groups[6].Value.Trim(),
                    });
            }
            else if (line.StartsWith("HITCH "))
            {
                var m = RxHitch.Match(line);
                if (m.Success)
                {
                    var ex = RxHitchExtra.Match(line);
                    var pl = RxPlaced.Match(line);
                    string topThreads = m.Groups[9].Value.Trim();
                    if (topThreads.Contains("RenderThread", StringComparison.OrdinalIgnoreCase) ||
                        topThreads.Contains("RHIThread", StringComparison.OrdinalIgnoreCase) ||
                        topThreads.Contains("GameThread", StringComparison.OrdinalIgnoreCase))
                        sum.SawUeThreads = true;
                    hitches.Add(new HitchEvent
                    {
                        CreateMB = ex.Success ? double.Parse(ex.Groups[1].Value, CultureInfo.InvariantCulture) : 0,
                        KmtWaitMs = ex.Success ? double.Parse(ex.Groups[2].Value, CultureInfo.InvariantCulture) : 0,
                        FixOn = !line.Contains("| fix off |"),
                        FrameMs = double.Parse(m.Groups[1].Value, CultureInfo.InvariantCulture),
                        Creates = int.Parse(m.Groups[2].Value, CultureInfo.InvariantCulture),
                        Committed = int.Parse(m.Groups[3].Value, CultureInfo.InvariantCulture),
                        Suballocated = int.Parse(m.Groups[4].Value, CultureInfo.InvariantCulture),
                        Placed = pl.Success ? int.Parse(pl.Groups[1].Value, CultureInfo.InvariantCulture) : 0,
                        CreateMs = double.Parse(m.Groups[5].Value, CultureInfo.InvariantCulture),
                        ResidencyWaitMs = double.Parse(m.Groups[6].Value, CultureInfo.InvariantCulture),
                        Pipelines = int.Parse(m.Groups[7].Value, CultureInfo.InvariantCulture),
                        PipelinesMs = double.Parse(m.Groups[8].Value, CultureInfo.InvariantCulture),
                        TopThreads = topThreads,
                        EndTimeSec = double.Parse(m.Groups[10].Value, CultureInfo.InvariantCulture) / 1000.0
                    });
                }
            }
        }

        if (sum.StatsWindows.Count > 0 && sum.TotalFrames > 0)
        {
            double weightedSum = sum.StatsWindows.Sum(w => w.AvgMs * w.Frames);
            sum.OverallAvgMs = weightedSum / sum.TotalFrames;
        }

        sum.AllHitches = hitches;
        sum.TopHitches = hitches.OrderByDescending(h => h.FrameMs).Take(40).ToList();
        return sum;
    }
}
