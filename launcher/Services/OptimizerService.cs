using GlidepathManager.Models;

namespace GlidepathManager.Services;

public class OptimizePlan
{
    public List<SettingChange> Changes { get; } = new();
    /// <summary>Unreal Engine games: engine settings to use (null = leave them as they are).</summary>
    public IReadOnlyList<string>? EngineLines { get; set; }
    /// <summary>What those settings are, for the list of changes.</summary>
    public string EngineLabel { get; set; } = "";
    public string EngineReason { get; set; } = "";
    /// <summary>Things the player can do in the game or Windows (not settings Glidepath can change).</summary>
    public List<string> Tips { get; } = new();
    public bool UsedSession { get; set; }
    public int Count => Changes.Count + (EngineLines != null ? 1 : 0);
}

/// <summary>
/// One-click settings for a game, worked out from three things: this PC (video memory, memory,
/// processor), the kind of game (Unreal Engine or not, recipe file) and how the last session went
/// (the stutter analysis of its log). Only settings that differ from the current ones are listed,
/// each with the reason, so the player sees what changes and can undo it.
/// </summary>
public static class OptimizerService
{
    static string Get(Dictionary<string, string> ini, string section, string key)
    {
        if (ini.TryGetValue($"{section}:{key}", out var v) && v.Length > 0) return v;
        return SettingCatalog.Find(section, key)?.Default ?? "";
    }

    /// <summary>Optional parts that have crashed or glitched some game: Optimize suggests them, never sets them.</summary>
    static readonly (string Section, string Key)[] Experimental =
    {
        ("Shaders", "Async"), ("Shaders", "AsyncCompute"),
        ("Fix", "ZeroedGpuWrittenTextures"), ("Fix", "SuballocateRenderTargets"), ("Fix", "RenderTargetsNotZeroed"),
        ("Fix", "SuballocateNotResident"), ("Fix", "DeferVirtualFree"), ("Advanced", "SuballocateGpuWrittenTextures"),
    };

    static bool IsExperimental(string section, string key) =>
        Experimental.Any(e => e.Section.Equals(section, StringComparison.OrdinalIgnoreCase) && e.Key.Equals(key, StringComparison.OrdinalIgnoreCase));

    /// <summary>The setting is at or below this already. 0 counts as automatic, i.e. higher; for the blocks made at startup it is simply none.</summary>
    static bool WithinLimit(Dictionary<string, string> ini, string section, string key, int value) =>
        int.TryParse(Get(ini, section, key), out int cur) && cur <= value && (cur > 0 || key == "PrewarmBlocks");

    /// <summary>
    /// Glidepath's own share of the video memory. The profiles were tuned on a 24 GB card (256 MB blocks, up to
    /// 2 GB of them made at startup), so every smaller card gets limits that leave the game its memory. Only what
    /// has to go down is listed; nothing for a card of 20 GB or more, or one whose memory isn't known.
    /// </summary>
    public static List<SettingChange> VramLimits(HardwareInfo hw, Dictionary<string, string> ini)
    {
        var list = new List<SettingChange>();
        if (hw.VramMB == 0) return list;
        double vramGb = hw.VramMB / 1024.0;
        string startReason = $"{vramGb:F0} GB of video memory: fewer blocks made at startup, the game needs the memory to load";
        void AtMost(string key, int value, string reason)
        {
            if (!WithinLimit(ini, "Fix", key, value)) list.Add(new("Fix", key, value.ToString(), reason));
        }
        void Fit(int blockMB, int startBlocks, int poolMB)
        {
            AtMost("BlockMB", blockMB, $"{vramGb:F0} GB of video memory: smaller blocks, so less sits unused");
            AtMost("PrewarmBlocks", startBlocks, startReason);
            AtMost("MaxPoolMB", poolMB, "keeps Glidepath's spare video memory small on this card");
        }
        if (hw.VramMB < 5000) Fit(128, 1, 768);             // 4 GB cards
        else if (hw.VramMB < 7000) Fit(128, 1, 1024);       // 6 GB
        else if (hw.VramMB < 9000) Fit(128, 2, 1536);       // 8 GB
        else if (hw.VramMB < 11500) Fit(128, 2, 2048);      // 10-11 GB
        else if (hw.VramMB < 15000) Fit(256, 3, 3072);      // 12 GB
        else if (hw.VramMB < 20000)                         // 16 GB: only a startup reserve above 1 GB is too much
        {
            if (int.TryParse(Get(ini, "Fix", "BlockMB"), out int block) && block > 0) AtMost("PrewarmBlocks", Math.Max(1, 1024 / block), startReason);
        }
        return list;
    }

    /// <summary>Glidepath hands out graphics memory in this setup, so its limits matter.</summary>
    public static bool LimitsMemory(Dictionary<string, string> ini) => Get(ini, "Fix", "Suballocate") != "0";

    /// <summary>FitNewSettings would change nothing: the memory limits and the engine's pools suit this card.</summary>
    public static bool FitsCard(GameEntry g, HardwareInfo hw, Dictionary<string, string> ini)
    {
        if (hw.VramMB == 0) return true;
        if (LimitsMemory(ini) && VramLimits(hw, ini).Count > 0) return false;
        string path = IniService.IniPath(g);
        if (!ini.TryGetValue("UE:Enabled", out var en) || en.Trim() == "0" || !System.IO.File.Exists(path)) return true;
        var lines = EngineTweaksService.ReadSection(path, EngineTweaksService.Section);
        return EngineTweaksService.SameSettings(EngineTweaksService.FitToCard(lines, hw), lines);
    }

    /// <summary>
    /// GLIDEPATH 0.7.9: settings just put in a game (install, pack, ready-made setup) come from the 24 GB card they
    /// were tuned on. This sizes their video memory for the card in this PC, right there in glidepath.ini: the limits
    /// above, and the engine settings' memory pools when the setup uses engine settings. Nothing else changes.
    /// With template, what the player set differently from it before installing is left alone.
    /// Returns how many settings changed.
    /// </summary>
    public static int FitNewSettings(IniService files, GameEntry g, HardwareInfo hw, string? template = null)
    {
        string path = IniService.IniPath(g);
        if (!System.IO.File.Exists(path)) return 0;
        var ini = IniService.Read(path);
        if (ini.TryGetValue("Glidepath:Enabled", out var all) && all.Trim() == "0") return 0;   // everything off
        var tpl = template != null ? IniService.Read(template) : ini;
        // another DirectX 12 mod in the folder (d3d12.dll: OptiScaler, RE4RS): with DirectX 12 loaded early such a game may not start
        if (System.IO.File.Exists(System.IO.Path.Combine(g.BinDir, "d3d12.dll")) && Get(ini, "Advanced", "LoadD3D12Early") != "0" &&
            Get(ini, "Advanced", "LoadD3D12Early") == Get(tpl, "Advanced", "LoadD3D12Early"))
            files.Write(g, new[] { ("Advanced", "LoadD3D12Early", "0") });
        if (hw.VramMB == 0) return 0;
        int n = 0;
        if (LimitsMemory(ini))   // shader caching only or everything off: no memory to limit
        {
            var changes = VramLimits(hw, ini).Where(c => Get(ini, c.Section, c.Key) == Get(tpl, c.Section, c.Key)).ToList();
            if (changes.Count > 0) files.Write(g, changes.Select(c => (c.Section, c.Key, c.Value)));
            n += changes.Count;
        }
        if (ini.TryGetValue("UE:Enabled", out var en) && en.Trim() != "0")
        {
            var now = EngineTweaksService.ReadSection(path, EngineTweaksService.Section);
            if (template == null || EngineTweaksService.SameSettings(now, EngineTweaksService.ReadSection(template, EngineTweaksService.Section)))
                n += files.EditSection(g, EngineTweaksService.Section, line =>
                {
                    var fit = EngineTweaksService.FitToCard(new[] { line }, hw);
                    if (fit.Count == 0) return $"; left out, this card has {hw.VramMB / 1024.0:F0} GB of video memory: {line}";
                    return fit[0] == EngineTweaksService.NormalizeLine(line) ? line : fit[0];
                });
        }
        return n;
    }

    /// <param name="gameLines">The engine settings of the game's tested setup (empty = it has none).</param>
    public static OptimizePlan Plan(GameEntry g, HardwareInfo hw, Dictionary<string, string> ini, StutterReport? report, LogSummary? log,
                                    IReadOnlyList<string>? gameLines = null)
    {
        var plan = new OptimizePlan();
        void Want(string section, string key, string value, string reason)
        {
            if (string.Equals(Get(ini, section, key), value, StringComparison.OrdinalIgnoreCase)) return;
            if (plan.Changes.Any(c => c.Section.Equals(section, StringComparison.OrdinalIgnoreCase) && c.Key.Equals(key, StringComparison.OrdinalIgnoreCase))) return;
            plan.Changes.Add(new(section, key, value, reason));
        }

        // ---- the base every game gets. What a tested setup turned off stays off (Stellar Blade runs without Hold).
        void WantBase(string section, string key, string reason)
        {
            // A setup lists only what differs from the built-in values, so a line that isn't there counts too.
            if (g.HasProfile && Get(ini, section, key) == "0") return;
            Want(section, key, "1", reason);
        }
        Want("Fix", "Suballocate", "1", "the traversal stutter fix itself");
        WantBase("Fix", "RaiseCopyQueue", "textures reach the graphics card sooner");
        WantBase("Shaders", "Record", "remembers every shader the game builds");
        WantBase("Shaders", "Preload", "builds remembered shaders at startup");
        WantBase("Shaders", "Hold", "keeps them ready, so the game gets them at once");
        WantBase("FrameRate", "TimerResolution", "steadier frame pacing");
        Want("Advanced", "FrameTimes", "1", "needed for the graph and for optimizing again later");
        if (int.TryParse(Get(ini, "Advanced", "Logging"), out int logging) && logging < 2)
            Want("Advanced", "Logging", "2", "lists each stutter and its cause, so the next optimize can use it");
        if (g.HasRecipesInstalled) WantBase("Shaders", "Ahead", "this game has a recipe file: its shaders are built while levels load");

        // ---- this PC: never raise a limit that's already lower
        void WantAtMost(string section, string key, int value, string reason)
        {
            if (!WithinLimit(ini, section, key, value)) Want(section, key, value.ToString(), reason);
        }
        double vramGb = hw.VramMB / 1024.0, ramGb = hw.RamMB / 1024.0;
        foreach (var c in VramLimits(hw, ini)) Want(c.Section, c.Key, c.Value, c.Reason);
        if (hw.RamMB > 0 && hw.RamMB < 15000)           // 8-12 GB of RAM
        {
            WantAtMost("Fix", "MaxHostPoolMB", 256, $"{ramGb:F0} GB of memory: a smaller upload pool");
            WantAtMost("Shaders", "MaxHeld", 15000, $"{ramGb:F0} GB of memory: fewer prepared shaders kept at once");
        }
        else if (hw.RamMB > 0 && hw.RamMB < 20000)      // 16 GB of RAM
        {
            WantAtMost("Fix", "MaxHostPoolMB", 512, $"{ramGb:F0} GB of memory: a smaller upload pool");
            WantAtMost("Shaders", "MaxHeld", 30000, $"{ramGb:F0} GB of memory: fewer prepared shaders kept at once");
        }
        if (hw.LogicalProcessors > 0 && hw.LogicalProcessors < 12)
        {
            // a thread count set by hand can take most of a small CPU: automatic leaves it to the game
            int third = Math.Max(1, hw.LogicalProcessors / 3);
            foreach (var (key, label) in new[] { ("PreloadThreads", "preparing shaders"), ("AheadThreads", "building ahead"),
                                                  ("AheadScanThreads", "finding shaders"), ("AsyncThreads", "stand-in builds") })
                if (int.TryParse(Get(ini, "Shaders", key), out int n) && n > third)
                    Want("Shaders", key, "0", $"{hw.LogicalProcessors} CPU threads: automatic leaves the game enough of them for {label}");
        }
        // CacheCores: never switched on here (user, 2026-12-14) - only by hand.
        if (!g.HasProfile && Get(ini, "Shaders", "Async") == "1" && int.TryParse(Get(ini, "Shaders", "AsyncMaxQueue"), out int aq) && aq > 256)
            Want("Shaders", "AsyncMaxQueue", "256", "keeps loading bursts compiling normally instead of building a multi-second stand-in backlog");

        // ---- how the last session went
        if (report is { HasData: true })
        {
            plan.UsedSession = true;
            // a game with a tested setup keeps its memory-pool settings: those changes stay suggestions.
            // Every game: experimental parts are never switched on automatically - each has crashed or
            // glitched some game (ZeroedGpuWrittenTextures crashed Alan Wake 2), so the player tries them
            // one at a time.
            var held = new List<SettingChange>();
            var experimental = new List<SettingChange>();
            foreach (var c in report.AllChanges)
            {
                // troubleshooting recorders (Diagnose, hitch recorder) are for one session, not a lasting tune
                if (c.Section.Equals("Diagnostics", StringComparison.OrdinalIgnoreCase)) continue;
                if (c.Value != "0" && IsExperimental(c.Section, c.Key))
                    experimental.Add(c);
                // a card that ran out of memory needs a smaller pool, tested setup or not (20 GB and up: a suggestion)
                else if (c.Key.Equals("MaxPoolMB", StringComparison.OrdinalIgnoreCase) && hw.VramMB > 0 && hw.VramMB < 20000)
                {
                    var limit = plan.Changes.FirstOrDefault(x => x.Key == "MaxPoolMB");   // the card's own limit, set above
                    if (limit != null && int.Parse(limit.Value) > int.Parse(c.Value)) plan.Changes.Remove(limit);
                    Want(c.Section, c.Key, c.Value, c.Reason);
                }
                else if (g.HasProfile && c.Section.Equals("Fix", StringComparison.OrdinalIgnoreCase) && !c.Key.Equals("Suballocate", StringComparison.OrdinalIgnoreCase))
                    held.Add(c);
                else if (g.HasProfile && c.Section.Equals("Shaders", StringComparison.OrdinalIgnoreCase) && c.Value != "0" && Get(ini, c.Section, c.Key) == "0")
                    held.Add(c);   // off in the tested setup, often for a reason (Khazan: frame rate bumps with shaders built ahead)
                else Want(c.Section, c.Key, c.Value, c.Reason);
            }
            if (held.Count > 0)
                plan.Tips.Add($"This game has a tested setup, so these were left for you to try (and compare with the A/B test): {string.Join(", ", held.Select(c => $"{c.Label} {c.ValueText}"))}. They're under Sessions › Why it stuttered.");
            if (experimental.Count > 0)
                plan.Tips.Add($"Experimental, so left for you to try one at a time (turn it off again if the game crashes or shows glitches): {string.Join(", ", experimental.Select(c => $"{c.Label} {c.ValueText}"))}. They're under Sessions › Why it stuttered.");
            if (log != null && log.VramBudgetMB > 0 && log.MaxVramMB >= log.VramBudgetMB * 0.9)
                plan.Tips.Add($"The game used {log.MaxVramMB / 1024.0:F1} of {log.VramBudgetMB / 1024.0:F1} GB of video memory. Lower texture quality one step in the game's settings.");
            if (log != null && log.MaxSystemRamSpillMB >= 1024 && log.VramBudgetMB > 0 && log.MaxVramMB >= log.VramBudgetMB * 0.8)
                plan.Tips.Add($"Up to {log.MaxSystemRamSpillMB / 1024.0:F1} GB of graphics data had to sit in system memory. Lower texture or shadow quality in the game.");
            if (report.Groups.Any(x => x.Title.StartsWith("Waiting on") && x.Count >= 5))
                plan.Tips.Add("Several hitches were waits on the driver or Windows: close overlays and recording apps while playing, and look at the PC check page.");
        }

        // ---- Unreal Engine: streaming and memory clean-up (also catches non-standard layouts like platform\steam\*.exe)
        bool isUe = g.Engine.StartsWith("UE") || (log?.SawUeThreads ?? false) || EngineTweaksService.FindUeRootAndProject(g.BinDir) != null;
        if (isUe)
        {
            var (folder, _, found) = EngineTweaksService.FindConfigFolder(g);
            if (found && string.IsNullOrWhiteSpace(Get(ini, "UE", "ConfigFolder")))
                Want("UE", "ConfigFolder", folder, $"found this game's Unreal Engine config folder ({folder})");
            bool set = ini.TryGetValue("UE:Enabled", out var en);
            bool enabled = set && en!.Trim() != "0";   // 0.7.6: off unless the ini turns it on
            var current = EngineTweaksService.ReadSection(IniService.IniPath(g), EngineTweaksService.Section);
            bool highEnd = EngineTweaksService.IsHighEndPc(hw);
            if (g.HasProfile && !enabled)
            {
                // off in this game's tested setup (or by the player): some games break with engine settings, so they stay off
            }
            else if (!enabled || current.Count == 0)
            {
                if (gameLines is { Count: > 0 }) UseGameLines(gameLines);
                else
                {
                    var want = EngineTweaksService.RecommendedFor(hw);
                    plan.EngineLines = want.Lines;
                    plan.EngineLabel = want.Label;
                    plan.EngineReason = highEnd
                        ? $"{hw.VramMB / 1024.0:F0} GB of video memory and {hw.RamMB / 1024.0:F0} GB of memory: the High-end set with bigger memory pools"
                        : "the Any PC set: smoother streaming without using extra memory";
                }
            }
            else if (EngineTweaksService.SameSettings(current, EngineTweaksService.HighEnd.Lines) && !highEnd)
            {
                plan.EngineLines = EngineTweaksService.AnyPc.Lines;
                plan.EngineLabel = EngineTweaksService.AnyPc.Label;
                plan.EngineReason = "the High-end set needs 12 GB of video memory and 32 GB of memory; Any PC suits this PC";
            }
            else if (!EngineTweaksService.SameSettings(current, EngineTweaksService.AnyPc.Lines) &&
                     !EngineTweaksService.SameSettings(current, EngineTweaksService.HighEnd.Lines))
            {
                if (!EngineTweaksService.SameSettings(current, EngineTweaksService.FitToCard(current, hw))) UseGameLines(current);
                else plan.Tips.Add("This game already has its own engine settings (from its setup or edited by you), so the optimizer leaves them alone.");
            }

            void UseGameLines(IReadOnlyList<string> lines)
            {
                var fit = EngineTweaksService.FitToCard(lines, hw);
                plan.EngineLines = fit;
                plan.EngineLabel = "this game's own engine settings";
                plan.EngineReason = EngineTweaksService.SameSettings(lines, fit) ? "tested with this game"
                    : fit.Count < lines.Count ? $"{vramGb:F0} GB of video memory: without the bigger memory pools, so the game keeps that memory"
                    : $"{vramGb:F0} GB of video memory: a smaller texture pool, so it fits this card";
            }
        }

        if (!plan.UsedSession)
            plan.Tips.Add("Play the game for 10 minutes or so with Glidepath, then optimize again: the next time it also uses what happened in that session.");
        return plan;
    }
}
