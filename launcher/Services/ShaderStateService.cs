using System.IO;
using System.Text.RegularExpressions;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

// Are a game's recorded shaders in the graphics driver's cache? Two things put them there: "Prepare shaders now" in this app, and
// playing - Glidepath builds every recorded shader at each start of the game. A new driver, or an emptied cache, throws them away.
public static class ShaderStateService
{
    /// <summary>A session, from its log: the driver it ran on ("" = not said), whether every recorded shader was built, and when it ended.</summary>
    record Play(string Driver, string Card, bool AllBuilt, DateTime EndUtc);

    /// <summary>
    /// The last two sessions, the newest first. One of a minute or two can end before everything is built; the session before it
    /// still counts, because what a game adds to the recording later is in the driver's cache as well: the game built it itself.
    /// </summary>
    static List<Play> LastPlays(GameEntry g)
    {
        Play? Of(string file) => ReadLog(Path.Combine(g.BinDir, file));
        var last = Of("glidepath.log");
        // a long session's log is cut in two: its first part is in the other file
        if (last is { AllBuilt: false } && Of("glidepath.previous.log") is { } first)
            last = last with { AllBuilt = first.AllBuilt, Driver = last.Driver.Length > 0 ? last.Driver : first.Driver, Card = last.Card.Length > 0 ? last.Card : first.Card };
        return new[] { last, Of("glidepath.last-launch.log") }.OfType<Play>().ToList();
    }

    static Play? ReadLog(string path)
    {
        try
        {
            if (!File.Exists(path)) return null;
            string driver = "", card = ""; bool built = false; long read = 0;
            using var sr = new StreamReader(new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete));
            while (read < 4 << 20 && !(built && driver.Length > 0) && sr.ReadLine() is string raw)   // both are near the top
            {
                read += raw.Length + 2;
                string line = LogParserService.Bare(raw);
                if (driver.Length == 0 && line.StartsWith("graphics memory:", StringComparison.Ordinal))
                {
                    // graphics memory: NVIDIA GeForce RTX 4090, 24138 MB on the card | driver 32.0.16.1088 (NVIDIA 610.88)
                    var m = Regex.Match(line, @"^graphics memory: (.+?), \d+ MB.*\bdriver ([0-9.]+)");
                    if (m.Success) { card = m.Groups[1].Value.Trim(); driver = m.Groups[2].Value; }
                }
                // a first session, also the first after a game update, has nothing to build ahead: the game itself built all that was recorded
                else if (line.StartsWith("SHADERS: ", StringComparison.Ordinal) &&
                         (line.StartsWith("SHADERS: preload done", StringComparison.Ordinal) || line.StartsWith("SHADERS: no glidepath_pipelines.bin yet", StringComparison.Ordinal) ||
                          line.StartsWith("SHADERS: the game's exe changed since the pipelines were recorded", StringComparison.Ordinal) || line.EndsWith(" - starting a new one", StringComparison.Ordinal)))
                    built = true;
            }
            return new Play(driver, card, built, File.GetLastWriteTimeUtc(path));
        }
        catch { return null; }
    }

    /// <summary>The folders a graphics driver keeps its shader cache in; newer NVIDIA drivers use the first one.</summary>
    public static string[] CacheFolders(bool nvidia)
    {
        string local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        string low = Path.Combine(Path.GetDirectoryName(local) ?? local, "LocalLow");
        return nvidia ? new[] { Path.Combine(local, "NVIDIA", "DXCache"), Path.Combine(low, "NVIDIA", "PerDriverVersion", "DXCache"), Path.Combine(low, "NVIDIA", "DXCache") }
                      : new[] { Path.Combine(local, "AMD", "DxcCache"), Path.Combine(local, "AMD", "DxCache") };
    }

    /// <summary>
    /// Since when the driver's shader cache holds what it holds: the age of its oldest file. A driver installation, or emptying the
    /// cache by hand, starts it anew. Null = not known; NoGames = it holds nothing the size of a game's shaders.
    /// NVIDIA keeps a file for every program there, Windows' own too. Those (1 MB at most) are in use and stay when somebody
    /// empties the folder, so only bigger files count: a game's has 16 MB and more.
    /// </summary>
    static (DateTime? Since, bool NoGames) CacheSinceUtc(HardwareInfo hw)
    {
        if (_since is { } s && s.Nvidia == hw.IsNvidia && DateTime.UtcNow - s.ReadAt < TimeSpan.FromSeconds(20)) return (s.Since, s.NoGames);   // asked once per game
        DateTime? since = null; bool noGames = false;
        try
        {
            if (CacheFolders(hw.IsNvidia).FirstOrDefault(Directory.Exists) is string dir)
            {
                var files = new DirectoryInfo(dir).EnumerateFiles().Where(f => !hw.IsNvidia || f.Extension.Equals(".nvph", StringComparison.OrdinalIgnoreCase)).ToList();
                var games = hw.IsNvidia ? files.Where(f => f.Length >= 4 << 20).ToList() : files;
                if (games.Count > 0) since = games.Min(f => f.CreationTimeUtc);
                else if (hw.IsNvidia && files.Count > 0) noGames = true;
                else since = Directory.GetCreationTimeUtc(dir);
            }
        }
        catch { }
        _since = (hw.IsNvidia, DateTime.UtcNow, since, noGames);
        return (since, noGames);
    }
    static (bool Nvidia, DateTime ReadAt, DateTime? Since, bool NoGames)? _since;

    /// <summary>The recording is for another version of the game: Glidepath starts a new one at the next launch.</summary>
    static bool IsOutdated(string recording, string exe)
    {
        try
        {
            var head = new byte[16];
            using var f = new FileStream(recording, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            if (f.Read(head, 0, 16) < 16) return false;
            // any program in the folder may be the game: one added by hand can be listed under its launcher
            ulong made = BitConverter.ToUInt64(head, 8);
            var sizes = new DirectoryInfo(Path.GetDirectoryName(exe) ?? "").EnumerateFiles("*.exe").Select(x => (ulong)x.Length).ToList();
            return sizes.Count > 0 && !sizes.Contains(made);
        }
        catch { return false; }
    }

    /// <summary>Fills in HasPipelinesFile, RecordingOutdated, NeedsRebake and CacheDetail (why, in plain words).</summary>
    public static void Refresh(GameEntry g, HardwareInfo hw, WarmRecord? warm, GameMemory memory)
    {
        string recording = Path.Combine(g.BinDir, "glidepath_pipelines.bin");
        var fi = new FileInfo(recording);
        g.LastWarm = warm;
        g.HasPipelinesFile = fi.Exists && fi.Length >= 16;
        g.PipelinesBytes = fi.Exists ? fi.Length : 0;
        g.RecordingOutdated = g.HasPipelinesFile && IsOutdated(recording, g.ExePath);
        if (!g.HasPipelinesFile) { g.CacheDetail = "Play the game once with Glidepath installed to record its shaders."; g.NeedsRebake = false; return; }
        if (g.RecordingOutdated) { g.CacheDetail = "The game was updated, so Glidepath records its shaders again the next time you play."; g.NeedsRebake = false; return; }

        bool known = hw.DriverVersion != "unknown";
        bool SameCard(string card) => card.Length == 0 || hw.GpuName.Length == 0 || hw.GpuName.StartsWith("Unknown", StringComparison.OrdinalIgnoreCase) ||
                                      card.Equals(hw.GpuName, StringComparison.OrdinalIgnoreCase);
        // a log that doesn't name the driver (cards before 2018, up to 0.8.0): the age of the cache has to do
        bool SameDriver(string driver) => !known || driver.Length == 0 || driver.Equals(hw.DriverVersion, StringComparison.OrdinalIgnoreCase);
        var (since, noGames) = CacheSinceUtc(hw);
        bool InCache(DateTime utc) => noGames ? g.PipelinesBytes < 4 << 20 : since == null || utc >= since;

        var plays = LastPlays(g);
        var play = plays.FirstOrDefault();
        if (plays.FirstOrDefault(p => p.AllBuilt) is { } full) memory.SetBuilt(g.BinDir, full.Driver, full.Card, full.EndUtc);
        if (memory.Built(g.BinDir) is { } seen) plays.Add(new Play(seen.Driver, seen.Card, true, seen.EndUtc));   // further back than the logs reach
        if (warm != null && SameDriver(warm.DriverVersion) && SameCard(warm.GpuName) && InCache(warm.WarmedAtUtc) && Math.Abs(warm.PipelinesFileSize - g.PipelinesBytes) <= 4096)
        {
            g.CacheDetail = $"Prepared for driver {HardwareInfo.DriverName(warm.DriverVersion, warm.GpuName)} on {warm.WarmedAtUtc.ToLocalTime():d MMM yyyy}.";
            g.NeedsRebake = false;
            // the preparer builds the ordinary shaders only
            try
            {
                var rt = new FileInfo(Path.Combine(g.BinDir, "glidepath_rtpipelines.bin"));
                if (rt.Exists && rt.Length > 65536 && !(play != null && play.EndUtc >= warm.WarmedAtUtc))
                    g.CacheDetail = "Prepared. The ray tracing shaders are built at the next start: wait about a minute in the main menu.";
            }
            catch { }
            return;
        }
        if (plays.Count > 0 && fi.LastWriteTimeUtc <= plays.Max(p => p.EndUtc).AddMinutes(10) &&
            plays.Any(p => p.AllBuilt && SameDriver(p.Driver) && SameCard(p.Card) && InCache(p.EndUtc)))
        {
            g.CacheDetail = "Built while you played, with the graphics driver you have now.";
            g.NeedsRebake = false;
            return;
        }

        g.NeedsRebake = true;
        // what they were last built with, whichever was later
        var last = play != null && (warm == null || play.EndUtc >= warm.WarmedAtUtc) ? (play.Driver, play.Card) : warm != null ? (warm.DriverVersion, warm.GpuName) : ("", "");
        string before = HardwareInfo.DriverName(last.Item1, last.Item2);
        var ini = IniService.Read(IniService.IniPath(g));
        bool atStart = g.IsInstalled && SetupService.Value(ini, "Glidepath:Enabled") != "0" && SetupService.Value(ini, "Shaders:Preload") != "0";
        const string Here = " Glidepath doesn't build them at the start of this game (it's switched off), so prepare them now.";
        g.CacheDetail = !SameCard(last.Item2)
            ? atStart ? $"Your graphics card changed ({last.Item2} → {hw.GpuName}). Glidepath builds the shaders again at the game's next start, or prepare them now."
                      : $"Your graphics card changed ({last.Item2} → {hw.GpuName})." + Here
            : last.Item1.Length > 0 && !SameDriver(last.Item1)
            ? atStart ? $"Your graphics driver changed ({before} → {hw.DriverName()}). Glidepath builds the shaders again at the game's next start, or prepare them now."
                      : $"Your graphics driver changed ({before} → {hw.DriverName()})." + Here
            : atStart ? "Not all of this game's shaders are in the graphics driver's cache yet. Glidepath builds them at the game's next start, or prepare them now."
                      : "Not all of this game's shaders are in the graphics driver's cache yet." + Here;
    }
}
