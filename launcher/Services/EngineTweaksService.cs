using System.IO;
using System.Text.RegularExpressions;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

/// <summary>A ready-made set of Unreal Engine console settings for [UE.SystemSettings].</summary>
public record EnginePreset(string Id, string Label, string Summary, IReadOnlyList<string> Lines);

/// <summary>
/// Unreal Engine streaming and memory clean-up settings. Glidepath writes the lines in
/// glidepath.ini [UE.SystemSettings] into the game's Engine.ini at every launch (ue5.cpp),
/// so they survive games that rewrite or delete Engine.ini.
///
/// Two presets:
///  * "Any PC": time-slices level streaming and object clean-up across frames instead of
///    doing it in one go, stops forced garbage collection after a level streams out, turns
///    off GPU crash tracking (NVIDIA Aftermath) and lets ray-tracing shaders build in the
///    background. None of it needs more memory, so it suits any PC.
///  * "High-end PC": everything above plus larger memory pools (render targets, transient
///    resources, Nanite pages) so the engine reuses memory instead of making new memory
///    mid-game. This is the setup Glidepath was tuned with on an RTX 4090 / Ryzen 9 9950X3D
///    (STAR WARS Galactic Racer, Generic-UE5.ini). It needs 12 GB of video memory or more.
/// </summary>
public static class EngineTweaksService
{
    public const string Section = "UE.SystemSettings";

    static readonly string[] AnyPcLines =
    {
        // GPU crash tracking costs time in every draw; Glidepath has its own crash reports
        "r.GPUCrashDebugging=0",
        "r.GPUCrashDebugging.Aftermath=0",
        "r.GPUCrashDebugging.Aftermath.ResourceTracking=0",
        "r.GPUCrashDebugging.Aftermath.DumpShaderDebugInfo=0",
        "r.GPUCrashDebugging.Aftermath.ShaderRegistration=0",
        "r.GPUCrashDebugging.Aftermath.Markers=0",
        // level streaming: small pieces per frame, never stop the game to wait for it
        "wp.Runtime.BlockOnSlowStreaming=0",
        "s.AsyncLoadingTimeLimit=3",
        "s.PriorityAsyncLoadingExtraTime=5",
        "s.LevelStreamingActorsUpdateTimeLimit=1",
        "s.PriorityLevelStreamingActorsUpdateExtraTime=0",
        "s.LevelStreamingComponentsRegistrationGranularity=1",
        "s.LevelStreamingComponentsUnregistrationGranularity=2",
        "s.LevelStreamingRouteActorInitializationGranularity=1",
        "s.UnregisterComponentsTimeLimit=0.5",
        "s.LevelStreamingAddPrimitiveGranularity=10",
        // memory clean-up (garbage collection): no forced full clean-up when an area unloads
        "s.ContinuouslyIncrementalGCWhileLevelsPendingPurge=0",
        "s.ForceGCAfterLevelStreamedOut=0",
        // texture streaming spread over frames, within the card's memory
        "r.GPUScene.UseGrowOnlyAllocationPolicy=1",
        "r.Streaming.AmortizeCPUToGPUCopy=1",
        "r.Streaming.MaxNumTexturesToStreamPerFrame=8",
        "r.Streaming.LimitPoolSizeToVRAM=1",
        // shaders
        "r.PSOPrecaching=1",
        "r.PSOPrecache.ProxyCreationWhenPSOReady=1",
        "r.ShaderPipelineCache.Enabled=1",
        "r.RayTracing.NonBlockingPipelineCreation=1",
    };

    static readonly string[] HighEndExtraLines =
    {
        // keep memory around for reuse instead of making new memory mid-game
        "r.RenderTargetPoolMin=1024",
        "RHI.TransientAllocator.TextureCacheSize=256",
        "RHI.TransientAllocator.BufferCacheSize=256",
        "RHI.TransientAllocator.GarbageCollectLatency=300",
        "r.Nanite.Streaming.MaxPageInstallsPerFrame=64",
        "r.Nanite.Streaming.NumInitialRootPages=4096",
    };

    public static readonly EnginePreset AnyPc = new("anypc", "Any PC (safe)",
        "Spreads level streaming and memory clean-up over several frames instead of doing it all at once, and turns off GPU crash tracking. Uses no extra memory, so it suits every PC.",
        AnyPcLines);

    public static readonly EnginePreset HighEnd = new("highend", "High-end PC (Glidepath's tested setup)",
        "Everything in “Any PC”, plus bigger memory pools so the engine reuses memory instead of making new memory while you play. This is the setup Glidepath was tuned with (RTX 4090, Ryzen 9 9950X3D). Needs 12 GB of video memory or more.",
        AnyPcLines.Concat(HighEndExtraLines).ToArray());

    /// <summary>12 GB of video memory and 32 GB of RAM: the High-end preset's extra pools fit.</summary>
    public static bool IsHighEndPc(HardwareInfo hw) => hw.VramMB >= 11500 && hw.RamMB >= 30000;

    /// <summary>
    /// Engine settings that keep extra video memory around for reuse. Right on a 12 GB card or more;
    /// on a smaller one the game needs that memory itself, so they go and the engine's own (smaller)
    /// values apply.
    /// </summary>
    static readonly HashSet<string> BigPoolKeys = new(StringComparer.OrdinalIgnoreCase)
    {
        "r.RenderTargetPoolMin",
        "RHI.TransientAllocator.TextureCacheSize",
        "RHI.TransientAllocator.BufferCacheSize",
        "RHI.TransientAllocator.GarbageCollectLatency",
        "RHI.TransientResource.GarbageCollectLatency",
        "RHI.TransientAllocator.MinimumHeapSize",
        "r.Nanite.Streaming.NumInitialRootPages",
    };

    /// <summary>
    /// The same engine settings, sized for this card: below 12 GB the bigger memory pools are left out,
    /// and below 16 GB a texture pool set in MB takes at most a quarter of the card. Everything else
    /// stays. A card of 16 GB or more, or one whose memory isn't known, gets the lines as they are.
    /// </summary>
    public static List<string> FitToCard(IEnumerable<string> lines, HardwareInfo hw)
    {
        var fit = new List<string>();
        foreach (string raw in lines)
        {
            string line = NormalizeLine(raw);
            int eq = line.IndexOf('=');
            string key = eq > 0 ? line[..eq] : line, value = eq > 0 ? line[(eq + 1)..] : "";
            if (hw.VramMB > 0 && hw.VramMB < 11500 && BigPoolKeys.Contains(key)) continue;
            if (hw.VramMB > 0 && hw.VramMB < 15000 && key.Equals("r.Streaming.PoolSize", StringComparison.OrdinalIgnoreCase)
                && int.TryParse(value, out int poolMB))
            {
                int most = Math.Max(1000, (int)hw.VramMB / 4 / 100 * 100);
                if (poolMB > most) line = $"{key}={most}";
            }
            fit.Add(line);
        }
        return fit;
    }

    /// <summary>An engine setting FitToCard changes or leaves out on a smaller card.</summary>
    public static bool IsSizedForCard(string key) => BigPoolKeys.Contains(key) || key.Equals("r.Streaming.PoolSize", StringComparison.OrdinalIgnoreCase);

    public static EnginePreset RecommendedFor(HardwareInfo hw) => IsHighEndPc(hw) ? HighEnd : AnyPc;

    /// <summary>The key=value lines of an ini section, as written (comments and blanks left out).</summary>
    public static List<string> ReadSection(string iniPath, string section)
    {
        var list = new List<string>();
        if (!File.Exists(iniPath)) return list;
        bool inSec = false;
        foreach (string raw in File.ReadAllLines(iniPath))
        {
            string t = raw.Trim();
            if (t.StartsWith('[') && t.EndsWith(']')) { inSec = t[1..^1].Trim().Equals(section, StringComparison.OrdinalIgnoreCase); continue; }
            if (!inSec || t.Length == 0 || t[0] == ';' || t[0] == '#' || !t.Contains('=')) continue;
            list.Add(NormalizeLine(t));
        }
        return list;
    }

    /// <summary>"a.b = 1" → "a.b=1", the form Engine.ini uses.</summary>
    public static string NormalizeLine(string line)
    {
        int eq = line.IndexOf('=');
        return eq <= 0 ? line.Trim() : $"{line[..eq].Trim()}={line[(eq + 1)..].Trim()}";
    }

    /// <summary>Lines typed by the user: one setting per line; comments and blank lines dropped.</summary>
    public static List<string> ParseText(string text, out List<string> bad)
    {
        var good = new List<string>();
        bad = new List<string>();
        foreach (string raw in text.Replace("\r\n", "\n").Split('\n'))
        {
            string t = raw.Trim();
            if (t.Length == 0 || t[0] == ';' || t[0] == '#') continue;
            if (Regex.IsMatch(t, @"^[A-Za-z][A-Za-z0-9_.]*\s*=\s*\S")) good.Add(NormalizeLine(t));
            else bad.Add(t);
        }
        return good;
    }

    public static bool SameSettings(IEnumerable<string> a, IEnumerable<string> b) =>
        new HashSet<string>(a.Select(NormalizeLine), StringComparer.OrdinalIgnoreCase)
            .SetEquals(b.Select(NormalizeLine));

    /// <summary>
    /// Detects an Unreal Engine install root and project folder name even when the exe sits outside
    /// &lt;Project&gt;\Binaries\Win64 (e.g. Phantom Blade Zero's platform\steam\PBZ.exe next to ProjectPBZ\Content\Paks).
    /// </summary>
    public static (string rootDir, string projectName)? FindUeRootAndProject(string binDir)
    {
        try
        {
            var cur = new DirectoryInfo(binDir);
            for (int depth = 0; depth <= 3 && cur != null; depth++, cur = cur.Parent)
            {
                if (!Directory.Exists(Path.Combine(cur.FullName, "Engine"))) continue;
                foreach (var sub in cur.EnumerateDirectories())
                {
                    if (sub.Name.Equals("Engine", StringComparison.OrdinalIgnoreCase)) continue;
                    if (Directory.Exists(Path.Combine(sub.FullName, "Content", "Paks")))
                        return (cur.FullName, sub.Name);
                }
            }
        }
        catch { }
        return null;
    }

    /// <summary>
    /// Where the game keeps Saved\Config, as the value for [UE] ConfigFolder: a folder name under
    /// %LOCALAPPDATA%, or "..\.." when Saved sits in the game's own folder. Found = a Saved\Config
    /// folder exists there already (the game has been started at least once).
    /// </summary>
    public static (string folder, string shownPath, bool found) FindConfigFolder(GameEntry g)
    {
        string local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        var ueLayout = FindUeRootAndProject(g.BinDir);
        string projectDir = ueLayout != null ? Path.Combine(ueLayout.Value.rootDir, ueLayout.Value.projectName)
                                             : Path.GetFullPath(Path.Combine(g.BinDir, "..", ".."));
        string projectName = ueLayout?.projectName ?? Path.GetFileName(projectDir);
        string exePrefix = Regex.Replace(Path.GetFileNameWithoutExtension(g.ExeName), @"-Win(64|GDK)-Shipping$", "", RegexOptions.IgnoreCase);

        foreach (string cand in new[] { projectName, exePrefix }.Where(c => c.Length > 0).Distinct(StringComparer.OrdinalIgnoreCase))
        {
            string p = Path.Combine(local, cand, "Saved", "Config");
            if (Directory.Exists(p)) return (cand, p, true);
        }
        // relative to the exe's folder: ..\.. for <Project>\Binaries\Win64, ..\..\ProjectPBZ for an exe elsewhere
        string beside = Path.Combine(projectDir, "Saved", "Config");
        if (Directory.Exists(beside)) return (Path.GetRelativePath(g.BinDir, projectDir), beside, true);

        // a folder named after the game (STAR WARS Galactic Racer → StarWarsGalacticRacer)
        string want = Simple(g.Name);
        try
        {
            foreach (string d in Directory.EnumerateDirectories(local))
                if (Simple(Path.GetFileName(d)) == want && Directory.Exists(Path.Combine(d, "Saved", "Config")))
                    return (Path.GetFileName(d), Path.Combine(d, "Saved", "Config"), true);
        }
        catch { }

        return (projectName, Path.Combine(local, projectName, "Saved", "Config"), false);
    }

    static string Simple(string s) => Regex.Replace(s.ToLowerInvariant(), "[^a-z0-9]", "");
}
