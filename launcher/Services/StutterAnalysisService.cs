using System.Text.RegularExpressions;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

public enum FixVerdict { CanFix, MayHelp, CannotFix, Normal, Info, NotYet }

/// <summary>One setting the analysis or the optimizer wants changed, and why.</summary>
public record SettingChange(string Section, string Key, string Value, string Reason)
{
    public string Label => SettingCatalog.Find(Section, Key)?.Label ?? $"{Section} › {Key}";
    public string ValueText
    {
        get
        {
            var def = SettingCatalog.Find(Section, Key);
            if (def?.Kind == SettingKind.Toggle) return Value == "0" ? "off" : "on";
            var opt = def?.Options?.FirstOrDefault(o => o.Value.Equals(Value, StringComparison.OrdinalIgnoreCase))?.Label;
            return opt ?? (def?.Unit is { Length: > 0 } u ? $"{Value} {u}" : Value);
        }
    }
    public string Line => $"• {Loc.T(Label)}: {Loc.T(ValueText)} ({Loc.T(Reason)})";
}

/// <summary>Hitches that share a cause.</summary>
public class StutterGroup
{
    public string Title { get; init; } = "";
    public string Glyph { get; init; } = "";
    public int Count { get; set; }
    public double WorstMs { get; set; }
    public double TotalMs { get; set; }
    public List<double> Times { get; } = new();
    public string Explanation { get; set; } = "";
    public FixVerdict Verdict { get; set; }
    public string VerdictText { get; set; } = "";
    public List<SettingChange> Changes { get; set; } = new();

    /// <summary>Replaces the hitch count line (frame pacing isn't counted in hitches).</summary>
    public string? CountNote { get; set; }
    public string CountText => CountNote ?? (Count == 1 ? Loc.F("1 hitch · worst {0} ms", $"{WorstMs:F0}")
                                                     : Loc.F("{0} hitches · worst {1} ms", Count, $"{WorstMs:F0}"));
    public string WhenText
    {
        get
        {
            if (Times.Count == 0) return "";
            static string T(double s) => $"{(int)s / 60}:{(int)s % 60:00}";
            double a = Times.Min(), b = Times.Max();
            return a == b ? Loc.F("at {0}", T(a)) : Loc.F("between {0} and {1}", T(a), T(b));
        }
    }
    public string VerdictLabel => Verdict switch
    {
        FixVerdict.CanFix => "Glidepath can fix this",
        FixVerdict.MayHelp => "Glidepath may help",
        FixVerdict.CannotFix => "Inside the game",
        FixVerdict.Normal => "Normal",
        FixVerdict.NotYet => "No fix in Glidepath yet",
        _ => "Good to know",
    };
    public bool HasChanges => Changes.Count > 0;
    public string ApplyText => Changes.Count == 0 ? "" : Changes.Count > 1 ? $"Apply {Changes.Count} changes"
        : Changes[0].ValueText == "on" ? $"Turn on “{Changes[0].Label}”" : $"Set “{Changes[0].Label}”";
    public string ChangesText => string.Join(Environment.NewLine, Changes.Select(c => c.Line));
}

public class StutterReport
{
    public bool HasData { get; set; }
    public string Headline { get; set; } = "";
    public string Summary { get; set; } = "";
    public List<StutterGroup> Groups { get; } = new();
    /// <summary>Everything any group suggests, without duplicates (used by the optimizer).</summary>
    public List<SettingChange> AllChanges =>
        Groups.SelectMany(g => g.Changes).GroupBy(c => (c.Section.ToLowerInvariant(), c.Key.ToLowerInvariant())).Select(x => x.First()).ToList();
}

/// <summary>
/// Reads the last session's log and sorts every stutter by its cause: loading, shaders, graphics
/// memory requests, waits on the driver or Windows, video memory running out, or the game's own
/// work. Each cause says whether Glidepath can do something about it, and which setting would.
/// </summary>
public static class StutterAnalysisService
{
    const double LoadingMs = 250;        // a pause this long is a loading screen or similar
    const double AfterLoadingSec = 8;    // the game finishes setting up an area for a few seconds after

    static string Get(Dictionary<string, string> ini, string section, string key)
    {
        if (ini.TryGetValue($"{section}:{key}", out var v) && v.Length > 0) return v;
        return SettingCatalog.Find(section, key)?.Default ?? "";
    }
    static bool On(Dictionary<string, string> ini, string section, string key) => Get(ini, section, key) is not ("0" or "");

    /// <param name="tested">The settings of the game's tested setup; null when it has none.</param>
    public static StutterReport Analyze(GameEntry g, LogSummary log, Dictionary<string, string> ini, HardwareInfo hw, SessionData? frames = null, Dictionary<string, string>? tested = null)
    {
        // off in the game's tested setup, where it was tried: Khazan ran worse with it. (Lies of P has these two off because of
        // GitHub issue 6, but that player's logs show the same stop without them)
        bool TestedOff(string section, string key) => tested != null && !On(tested, section, key);
        var r = new StutterReport();
        var pacing = frames != null ? Pacing(frames, ini) : null;
        if (!log.HasLog || log.StatsWindows.Count == 0)
        {
            if (pacing == null) return r;
            r.HasData = true;
            r.Headline = "Frames arrive unevenly.";
            r.Groups.Add(pacing);
            return r;
        }
        r.HasData = true;
        bool isUe = g.Engine.StartsWith("UE") || log.SawUeThreads || EngineTweaksService.FindUeRootAndProject(g.BinDir) != null;

        var loading = new StutterGroup { Title = "Loading pauses", Glyph = "" };
        var afterLoad = new StutterGroup { Title = "Right after loading", Glyph = "" };
        var shaders = new StutterGroup { Title = "Shaders being built", Glyph = "" };
        var memory = new StutterGroup { Title = "Graphics memory requests", Glyph = "" };
        var vram = new StutterGroup { Title = "Video memory running out", Glyph = "" };
        var driver = new StutterGroup { Title = "Waiting on the graphics driver or Windows", Glyph = "" };
        var game = new StutterGroup { Title = "The game's own work", Glyph = "" };

        bool vramTight = log.VramBudgetMB > 0 && log.MaxVramMB >= log.VramBudgetMB * 0.9;
        var loadEnds = log.AllHitches.Where(h => h.FrameMs >= LoadingMs).Select(h => h.EndTimeSec).ToList();
        int fixOff = 0, ueStreamingSpikes = 0;

        foreach (var h in log.AllHitches)
        {
            StutterGroup grp;
            double frame = h.FrameMs;
            bool uePlacedBurst = isUe && h.Committed <= 2 && h.Placed >= 50 && h.ResidencyWaitMs < 3;
            if (h.PipelinesMs >= Math.Max(5, frame * 0.3)) grp = shaders;
            else if (frame >= LoadingMs) grp = loading;
            else if (!uePlacedBurst && (h.CreateMs >= Math.Max(5, frame * 0.25) || (h.Creates >= 50 && h.CreateMs >= 3)))
                grp = vramTight && h.ResidencyWaitMs >= h.CreateMs * 0.5 ? vram : memory;
            else if (h.KmtWaitMs >= Math.Max(5, frame * 0.3)) grp = driver;
            else if (loadEnds.Any(t => h.EndTimeSec > t && h.EndTimeSec - t <= AfterLoadingSec)) grp = afterLoad;
            else grp = game;
            if (grp == memory && !h.FixOn) fixOff++;
            if (grp == game && isUe && (uePlacedBurst || frame >= 50)) ueStreamingSpikes++;
            grp.Count++;
            grp.TotalMs += frame;
            grp.WorstMs = Math.Max(grp.WorstMs, frame);
            grp.Times.Add(h.EndTimeSec);
        }

        // ---- what each cause means, and what can be done
        loading.Verdict = FixVerdict.Normal;
        loading.Explanation = "Long pauses of a quarter second or more, almost always a loading screen, a save being loaded or the game starting up. Every game does this.";

        afterLoad.Verdict = FixVerdict.Normal;
        afterLoad.Explanation = "Short hitches in the seconds after a loading pause, while the game finishes setting up the new area. They usually stop once you start playing.";
        if (isUe)
        {
            afterLoad.Verdict = FixVerdict.MayHelp;
            afterLoad.Explanation += " In Unreal Engine games the Streaming and memory clean-up settings can spread this work out.";
        }

        shaders.Explanation = "The game needed a shader (a small graphics program) that wasn't built yet, so the frame waited while the driver built it.";
        if (!On(ini, "Shaders", "Record") || !On(ini, "Shaders", "Preload") || !On(ini, "Shaders", "Hold"))
        {
            shaders.Verdict = FixVerdict.CanFix;
            shaders.VerdictText = "Remembering and preparing shaders is switched off.";
            foreach (var k in new[] { "Record", "Preload", "Hold" })
                if (!On(ini, "Shaders", k)) shaders.Changes.Add(new("Shaders", k, "1", "builds the shaders from earlier sessions before you need them"));
        }
        else if (log.ShadersNewToFile > 0)
        {
            shaders.Verdict = FixVerdict.CanFix;
            shaders.VerdictText = $"{log.ShadersNewToFile} shaders were new this session. Glidepath has remembered them, so these hitches won't come back in the same places next time.";
        }
        else
        {
            shaders.Verdict = FixVerdict.MayHelp;
            shaders.VerdictText = "These shaders were already remembered but weren't ready in time (often because the game asked for them while the preparing at startup was still running).";
        }
        if (g.HasRecipesInstalled && !On(ini, "Shaders", "Ahead") && !TestedOff("Shaders", "Ahead"))
            shaders.Changes.Add(new("Shaders", "Ahead", "1", "builds the game's known shaders while a level loads"));
        if (On(ini, "Shaders", "Async") && (log.StandInsAvgMs >= 200 || log.StandInsDrawsSkipped >= 100) &&
            int.TryParse(Get(ini, "Shaders", "AsyncMaxQueue"), out int aq) && aq > 256 &&
            !(tested != null && Get(tested, "Shaders", "AsyncMaxQueue") == Get(ini, "Shaders", "AsyncMaxQueue")))
        {
            shaders.Changes.Add(new("Shaders", "AsyncMaxQueue", "256", "keeps loading bursts compiling normally instead of building a multi-second stand-in backlog"));
        }

        memory.Explanation = "The game asked Windows and the driver for a lot of new graphics memory in one frame (new textures, buffers or screen buffers), and waited for it. This is traversal stutter.";
        int rtLeft = log.LeftWithGame.Where(kv => kv.Key.StartsWith("render target", StringComparison.OrdinalIgnoreCase)).Sum(kv => kv.Value);
        int tooLarge = log.LeftWithGame.TryGetValue("too large", out var tl) ? tl : 0;
        if (!On(ini, "Fix", "Suballocate") || fixOff > 0)
        {
            memory.Verdict = FixVerdict.CanFix;
            memory.VerdictText = fixOff > 0 ? $"The traversal fix was off for {fixOff} of these (switched with the in-game key or in settings)." : "The traversal fix is switched off.";
            if (!On(ini, "Fix", "Suballocate")) memory.Changes.Add(new("Fix", "Suballocate", "1", "hands out graphics memory from ready-made blocks"));
        }
        else
        {
            memory.Verdict = FixVerdict.MayHelp;
            var why = new List<string>();
            if (rtLeft >= 20 && !On(ini, "Fix", "SuballocateRenderTargets"))
            {
                why.Add($"{rtLeft} screen buffers were left to the game");
                memory.Changes.Add(new("Fix", "SuballocateRenderTargets", "1", "screen buffers come from the pool too (turn it off again if you see flicker)"));
                if (hw.VramMB >= 11500 && int.TryParse(Get(ini, "Fix", "BlockMB"), out int bmb) && bmb < 256)
                    memory.Changes.Add(new("Fix", "BlockMB", "256", "bigger blocks fit screen-sized buffers"));
                if (hw.VramMB >= 11500 && int.TryParse(Get(ini, "Fix", "MaxResourceKB"), out int mk) && mk < 131072)
                    memory.Changes.Add(new("Fix", "MaxResourceKB", "131072", "lets 4K / HDR screen buffers fit in the pool"));
            }
            int wantMaxKb = On(ini, "Fix", "SuballocateRenderTargets") && hw.VramMB >= 11500 ? 131072 : 65536;
            if (tooLarge >= 10 && int.TryParse(Get(ini, "Fix", "MaxResourceKB"), out int maxKb) && maxKb < wantMaxKb)
            {
                why.Add($"{tooLarge} requests were too large for the pool");
                if (!memory.Changes.Any(c => c.Key == "MaxResourceKB"))   // screen buffers asked for more above
                    memory.Changes.Add(new("Fix", "MaxResourceKB", wantMaxKb.ToString(), "lets larger requests and screen buffers be pooled"));
            }
            int zeroedLeft = log.LeftWithGame.Where(kv => kv.Key.StartsWith("heap flags", StringComparison.OrdinalIgnoreCase)).Sum(kv => kv.Value);
            if (zeroedLeft >= 50 && !On(ini, "Fix", "SuballocateZeroed") && !TestedOff("Fix", "SuballocateZeroed"))
            {
                why.Add($"{zeroedLeft} requests for cleared memory were left to the game");
                memory.Changes.Add(new("Fix", "SuballocateZeroed", "1", "pools memory the game wants cleared, too"));
            }
            if (log.HasNotResidentFlags && zeroedLeft + rtLeft >= 50 && !On(ini, "Fix", "SuballocateNotResident"))
            {
                why.Add($"{zeroedLeft + rtLeft} requests used the not-resident flag (0x800) and stayed with the game");
                memory.Changes.Add(new("Fix", "SuballocateNotResident", "1", "pools not-resident memory requests inside Glidepath's resident blocks"));
            }
            // not on a small card: a player with an 8 GB one reported a crash in Lies of P after this advice (GitHub issue 6; the
            // player's logs show the same stop with 32 / 1024, so it isn't the cause of that)
            if (log.FellBackAtCap > 0 && hw.RamMB >= 24000 && (hw.VramMB == 0 || hw.VramMB >= 11500) && int.TryParse(Get(ini, "Fix", "MaxHostPoolMB"), out int hostCap) && hostCap < 2048)
            {
                why.Add($"{log.FellBackAtCap} requests hit a pool size cap");
                if (int.TryParse(Get(ini, "Fix", "HostBlockMB"), out int hb) && hb < 64)
                    memory.Changes.Add(new("Fix", "HostBlockMB", "64", "uses bigger upload blocks so fewer heaps are created during streaming bursts"));
                memory.Changes.Add(new("Fix", "MaxHostPoolMB", "2048", "raises the upload pool limit so streaming bursts don't fall back to Windows"));
            }
            memory.VerdictText = why.Count > 0
                ? Loc.T("The fix was on, but part of these requests are kinds it leaves to the game: ") + string.Join("; ", why.Select(w => Loc.T(w))) + Loc.T(".")
                : "The fix was on and already takes what it safely can. The rest are kinds of memory that have to come from the driver, so part of this stays.";
            if (memory.Changes.Count == 0) memory.Verdict = FixVerdict.CannotFix;
        }

        vram.Verdict = FixVerdict.CannotFix;
        vram.Explanation = $"The game used up to {log.MaxVramMB / 1024.0:F1} GB of the {log.VramBudgetMB / 1024.0:F1} GB of video memory it may use, so Windows had to move data in and out of the card.";
        vram.VerdictText = "Lower the game's texture quality or resolution a step. Glidepath can't make the card's memory bigger.";
        if (int.TryParse(Get(ini, "Fix", "MaxPoolMB"), out int pool) && (pool == 0 || pool > 2048))
        {
            vram.Verdict = FixVerdict.MayHelp;
            vram.Changes.Add(new("Fix", "MaxPoolMB", "2048", "keeps Glidepath's spare memory small, leaving more for the game"));
        }

        driver.Verdict = FixVerdict.CannotFix;
        driver.Explanation = "The frame spent its time waiting on the graphics driver or Windows itself (not on memory requests or shaders).";
        driver.VerdictText = "Usually background work: another program using the graphics card, an overlay or recording, or the driver. Check the PC check page, close overlays and recorders, and keep the graphics driver up to date.";

        game.Verdict = FixVerdict.CannotFix;
        game.Explanation = "The frame spent no notable time on graphics memory, shaders or driver waits. The time went into the game's own code: loading and starting things in the area, physics, scripts or audio.";
        game.VerdictText = "This is in the game's own code. Turn on Diagnose stutters (For troubleshooting) and play once: it names what the game was doing in each of these.";
        if (isUe)
        {
            bool ueEnabled = ini.TryGetValue("UE:Enabled", out var ueEn) && ueEn.Trim() != "0";   // off unless the ini turns it on, like the DLL
            var ueLines = EngineTweaksService.ReadSection(IniService.IniPath(g), EngineTweaksService.Section);
            if (!ueEnabled && tested != null && On(tested, "UE", "Enabled"))
            {
                game.VerdictText = "This is in the game's own code. This game's tested setup has Unreal Engine settings against it, but they are switched off in this game. “Use the tested setup” on the Overview brings them back.";
            }
            else if (!ueEnabled && g.HasProfile)
            {
                game.VerdictText = "This is in the game's own code. This game's tested setup leaves the Unreal Engine settings off on purpose. Turn on Diagnose stutters (For troubleshooting) and play once: it names what the game was doing in each of these.";
            }
            else if ((!ueEnabled || ueLines.Count == 0) && ueStreamingSpikes > 0)
            {
                game.Verdict = FixVerdict.CanFix;
                game.VerdictText = $"{ueStreamingSpikes} of these look like Unreal Engine level streaming or forced garbage collection stalls on the game thread, and Glidepath's UE streaming tweaks are currently off. Click Tune for my PC on the Settings tab to turn them on.";
            }
            else
            {
                game.Verdict = FixVerdict.MayHelp;
                game.VerdictText = "Mostly in the game's own code. In Unreal Engine games part of it is level streaming and memory clean-up, which the Streaming and memory clean-up settings can spread over more frames.";
            }
        }
        // CacheCores is no longer suggested (user, 2026-12-14): Windows' Game Bar already does it; only by hand.

        if (log.Causes.Count > 0)
            r.Groups.AddRange(CauseGroups(log, ini, isUe, shaders, memory, driver, loading, afterLoad, game));   // 0.7.7: Diagnose named each one
        else
        {
            foreach (var grp in new[] { memory, vram, shaders, driver, game, afterLoad, loading })
                if (grp.Count > 0) r.Groups.Add(grp);
            if (game.Count + memory.Count + driver.Count + shaders.Count > 0 && !On(ini, "Diagnostics", "Diagnose"))
                r.Groups.Add(new StutterGroup
                {
                    Title = "Want each stutter named?", Glyph = "\uE721", Verdict = FixVerdict.Info,
                    CountNote = "Diagnose stutters",
                    Explanation = "Turn on Diagnose stutters and play once, with no keys to press. Glidepath then names each stutter as it happens - a screen the game built, something it read from disk, a shader the frame waited for - and this card shows what fixes each one.",
                    Changes = { new("Diagnostics", "Diagnose", "1", "names the cause of each stutter while you play") },
                });
        }

        // ---- headline
        int gameplay = r.Groups.Where(x => x != loading && x != afterLoad && x.Title != loading.Title && x.Title != afterLoad.Title).Sum(x => x.Count);
        double minutes = log.StatsWindows.Count * 0.5;
        var top = r.Groups.Where(x => x != loading && x != afterLoad && x.Title != loading.Title && x.Title != afterLoad.Title).OrderByDescending(x => x.TotalMs).FirstOrDefault();
        if (gameplay == 0)
            r.Headline = loading.Count + afterLoad.Count > 0 ? "Smooth while playing: the only hitches were around loading." : "No stutters in the last session.";
        else
        {
            r.Headline = top == null ? "" : Loc.F("Mostly: {0}.", Loc.T(top.Title));
            // whole sentences per count (whole sentences translate; pieces don't)
            string mins = $"{minutes:F0}";
            int around = loading.Count + afterLoad.Count;
            r.Summary = (gameplay == 1
                    ? (minutes >= 1 ? Loc.F("1 hitch while playing, in about {0} min.", mins) : Loc.T("1 hitch while playing."))
                    : (minutes >= 1 ? Loc.F("{0} hitches while playing, in about {1} min.", gameplay, mins) : Loc.F("{0} hitches while playing.", gameplay)))
                + (around == 0 ? "" : around == 1 ? " " + Loc.T("Plus 1 around loading.") : " " + Loc.F("Plus {0} around loading.", around));
        }
        var rec = HitchRecorderService.Read(g.BinDir, g.ExeName, Math.Max(1, int.TryParse(Get(ini, "Advanced", "HitchMs"), out int hms) ? hms : 20));
        if (rec != null) r.Groups.Insert(Math.Min(r.Groups.Count, r.Groups.Count(x => x != loading && x != afterLoad && x.Title != loading.Title && x.Title != afterLoad.Title)), Recorder(rec, log));
        if (pacing != null)
        {
            r.Groups.Insert(Math.Min(r.Groups.Count, r.Groups.Count(x => x != loading && x != afterLoad && x.Title != loading.Title && x.Title != afterLoad.Title)), pacing);
            if (gameplay == 0) r.Headline = Loc.T("No big stutters, but frames arrive unevenly.");
            else r.Summary += Loc.T(" Frames also arrive unevenly between the hitches (see Uneven frame pacing).");
        }
        // a quiet second half means the trouble was early
        int half = log.StatsWindows.Count / 2;
        if (log.StatsWindows.Count >= 4)
        {
            int early = log.StatsWindows.Take(half).Sum(w => w.Hitches), late = log.StatsWindows.Skip(half).Sum(w => w.Hitches);
            if (early >= 10 && late <= early / 5)
                r.Summary += Loc.F(" Most came early ({0} in the first half, {1} in the second), so it settled down as you played.", early, late);
        }
        return r;
    }

    // ---- 0.7.7: [Diagnostics] Diagnose - the CAUSE lines, grouped by what each stutter was
    static readonly Regex RxOfClass = new(@": (\d+) of this class", RegexOptions.Compiled);

    /// <summary>"W_PDABookView_C" -> "PDA Book View"</summary>
    public static string ScreenName(string cls)
    {
        string s = cls;
        foreach (var pre in new[] { "WBP_", "WB_", "W_", "UI_", "BP_" })
            if (s.StartsWith(pre, StringComparison.OrdinalIgnoreCase)) { s = s[pre.Length..]; break; }
        if (s.EndsWith("_C")) s = s[..^2];
        s = Regex.Replace(s.Replace('_', ' '), @"(?<=[a-z])(?=[A-Z])|(?<=[A-Z])(?=[A-Z][a-z])", " ");
        return s.Trim();
    }

    static List<StutterGroup> CauseGroups(LogSummary log, Dictionary<string, string> ini, bool isUe,
                                          StutterGroup shadersRef, StutterGroup memoryRef, StutterGroup driverRef, StutterGroup loadingRef, StutterGroup afterLoadRef, StutterGroup gameRef)
    {
        var groups = new List<StutterGroup>();
        // unnamed hitches in the seconds after a load are the game settling into the area
        var loadEnds = log.Causes.Where(c => c.Kind == "loading").Select(c => c.AtSec).ToList();
        bool AfterLoad(CauseEvent c) => loadEnds.Any(t => c.AtSec > t && c.AtSec - t <= AfterLoadingSec);
        StutterGroup Fill(StutterGroup grp, IEnumerable<CauseEvent> evs)
        {
            foreach (var e in evs) { grp.Count++; grp.TotalMs += e.FrameMs; grp.WorstMs = Math.Max(grp.WorstMs, e.FrameMs); grp.Times.Add(e.AtSec); }
            return grp;
        }

        // screens: one group per screen class, first builds apart from rebuilds
        string keepNow = Get(ini, "Fix", "KeepWidgets");
        foreach (var byScreen in log.Causes.Where(c => c.Kind == "screen").GroupBy(c => (c.Subject, c.FirstTime)))
        {
            var (cls, first) = byScreen.Key;
            int perOpen = byScreen.Select(c => RxOfClass.Match(c.Detail)).Where(m => m.Success).Select(m => int.Parse(m.Groups[1].Value)).DefaultIfEmpty(1).Max();
            var grp = Fill(new StutterGroup { Title = Loc.F("Opening a screen: {0}", ScreenName(cls)), Glyph = "\uE737" }, byScreen);
            if (first)
            {
                grp.Explanation = Loc.F("The game builds this screen ({0}) from scratch the first time you open it, and the frame waits while it does. Later opens reuse it.", cls);
                grp.Verdict = FixVerdict.NotYet;
                grp.VerdictText = "Glidepath can't build screens ahead of time yet. Export report… and send it to the Glidepath developer: this stutter is named, so it can be worked on.";
            }
            else
            {
                grp.Explanation = Loc.F("The game throws this screen ({0}) away when you close it and builds it again every time you open it.", cls);
                bool kept = keepNow.Split(',', ';', ' ').Any(k => k.Trim().Equals(cls, StringComparison.OrdinalIgnoreCase));
                if (perOpen == 1 && !kept && isUe)
                {
                    grp.Verdict = FixVerdict.CanFix;
                    grp.VerdictText = "Glidepath can keep the screen after its first build and hand it back on the next open.";
                    string list = string.IsNullOrWhiteSpace(keepNow) ? cls : keepNow.Trim() + ", " + cls;
                    grp.Changes.Add(new("Fix", "KeepWidgets", list, "keeps this screen after its first build"));
                }
                else if (kept)
                {
                    grp.Verdict = FixVerdict.MayHelp;
                    grp.VerdictText = "Glidepath already keeps this screen; the game still rebuilt it (a different world or owner, or it was still on screen).";
                }
                else
                {
                    grp.Verdict = FixVerdict.NotYet;
                    grp.VerdictText = Loc.F("The game builds {0} of these each time, as separate pieces; keeping one doesn't cover them. Export report… and send it to the Glidepath developer.", perOpen);
                }
            }
            groups.Add(grp);
        }

        // assets read from disk while playing
        var assets = log.Causes.Where(c => c.Kind == "asset").ToList();
        if (assets.Count > 0)
        {
            var grp = Fill(new StutterGroup { Title = "Waiting for something to load from disk", Glyph = "\uE896" }, assets);
            var names = assets.GroupBy(a => a.Subject).OrderByDescending(x => x.Count()).Take(3).Select(x => x.Key.Split('/').Last());
            grp.Explanation = Loc.F("The game stopped to read something it needed right away from disk: {0}.", string.Join(", ", names));
            if (isUe && (!On(ini, "Preload", "Keep") || !On(ini, "Preload", "Preload")))
            {
                grp.Verdict = FixVerdict.CanFix;
                grp.VerdictText = "Glidepath can remember these and load them in the background at the start, and keep them loaded.";
                foreach (var k in new[] { "Learn", "Keep", "Preload" })
                    if (!On(ini, "Preload", k)) grp.Changes.Add(new("Preload", k, "1", "loads what the game stopped for ahead of time"));
            }
            else
            {
                grp.Verdict = isUe ? FixVerdict.MayHelp : FixVerdict.CannotFix;
                grp.VerdictText = isUe ? "Loading ahead is on; these were new this session and are remembered for next time." : "Glidepath's loading ahead works in Unreal Engine 5 games only.";
            }
            groups.Add(grp);
        }

        // shaders: on the frame's own thread (sure), or a background build the frame waited for (likely)
        var sh = log.Causes.Where(c => c.Kind is "shader" or "shaderbg").ToList();
        if (sh.Count > 0)
        {
            var grp = Fill(new StutterGroup { Title = shadersRef.Title, Glyph = shadersRef.Glyph }, sh);
            int bg = sh.Count(c => c.Kind == "shaderbg");
            grp.Explanation = Loc.Join(Loc.T(shadersRef.Explanation), bg > 0 ? Loc.F("{0} of these were built on a background thread that the frame then waited for.", bg) : "");
            grp.Verdict = shadersRef.Verdict; grp.VerdictText = shadersRef.VerdictText; grp.Changes = shadersRef.Changes;
            groups.Add(grp);
        }

        void Reuse(string kind, StutterGroup reference)
        {
            var evs = log.Causes.Where(c => c.Kind == kind).ToList();
            if (evs.Count == 0) return;
            var grp = Fill(new StutterGroup { Title = reference.Title, Glyph = reference.Glyph }, evs);
            grp.Explanation = reference.Explanation; grp.Verdict = reference.Verdict; grp.VerdictText = reference.VerdictText; grp.Changes = reference.Changes;
            groups.Add(grp);
        }
        Reuse("memory", memoryRef);
        Reuse("driver", driverRef);

        var settle = log.Causes.Where(c => c.Kind == "unknown" && AfterLoad(c)).ToList();
        var unknown = log.Causes.Where(c => c.Kind == "unknown" && !AfterLoad(c)).ToList();
        if (unknown.Count > 0)
        {
            var grp = Fill(new StutterGroup { Title = "Cause not named yet", Glyph = gameRef.Glyph }, unknown);
            grp.Explanation = Loc.T("None of Glidepath's checks explains these: no screen was built, nothing was read from disk, no shader or graphics memory work took the time. The game's own code did something else.");
            int withBg = unknown.Count(c => c.Detail.Contains("shader build(s) on background threads"));
            if (withBg >= unknown.Count / 2 && withBg > 0)
                grp.Explanation = Loc.Join(grp.Explanation, Loc.F("In {0} of them the game was building shaders on background threads at the same time, so that is the lead to follow.", withBg));
            grp.Verdict = FixVerdict.Info;
            grp.VerdictText = "What the game's threads were doing is in \"What the game was doing in the hitches\" below. Export report… sends it to the Glidepath developer to name.";
            groups.Add(grp);
        }
        if (settle.Count > 0)
        {
            var grp = Fill(new StutterGroup { Title = afterLoadRef.Title, Glyph = afterLoadRef.Glyph }, settle);
            grp.Explanation = afterLoadRef.Explanation; grp.Verdict = FixVerdict.Normal;
            groups.Add(grp);
        }
        Reuse("loading", loadingRef);
        return groups.OrderBy(x => x.Verdict == FixVerdict.Normal).ThenByDescending(x => x.TotalMs).ToList();
    }

    /// <summary>The hitch recorder's samples, in words: what the frame thread did, and what kept the other threads busy.</summary>
    static StutterGroup Recorder(HitchFindings f, LogSummary log)
    {
        static string List(IEnumerable<(string What, double Share)> xs) =>
            string.Join(Loc.T(", "), xs.Where(x => x.Share >= 0.05).Take(4).Select(x => $"{Loc.T(x.What)} {x.Share:P0}"));
        string when = log.LogTime != default && Math.Abs((f.When - log.LogTime).TotalMinutes) > 30 ? $"an earlier session ({Loc.Date(f.When, true)})" : "the last session";
        var grp = new StutterGroup
        {
            Title = "What the game was doing in the hitches",
            Glyph = "",
            Verdict = FixVerdict.Info,
            Count = f.Hitches,
            CountNote = $"{f.Hitches} hitches sampled by the hitch recorder in {when}",
        };
        var parts = new List<string>();
        if (f.FrameThread.Count > 0) parts.Add(Loc.T("The thread that hands frames to the screen spent its time on: ") + List(f.FrameThread) + Loc.T("."));
        if (f.Busy.Count > 0) parts.Add(Loc.T("The game's other threads were busiest with: ") + List(f.Busy) + Loc.T("."));
        grp.Explanation = string.Join(" ", parts);

        double Share(List<(string What, double Share)> l, string w) => l.FirstOrDefault(x => x.What == w).Share;
        double gpu = Share(f.FrameThread, HitchRecorderService.WaitGpu), threads = Share(f.FrameThread, HitchRecorderService.WaitThreads);
        double driver = Share(f.Busy, HitchRecorderService.Driver) + Share(f.FrameThread, HitchRecorderService.Driver);
        double overlays = Share(f.Busy, HitchRecorderService.Overlays) + Share(f.FrameThread, HitchRecorderService.Overlays);
        string top = f.Busy.FirstOrDefault().What ?? "";
        var says = new List<string>();
        if (overlays >= 0.08) says.Add("Overlays took a noticeable share of the time; try a session with RivaTuner, the Steam overlay and NVIDIA's overlay off.");
        if (driver >= 0.3) says.Add("The graphics driver was busy, usually building shaders; remembered shaders cut this down in later sessions.");
        if (gpu >= 0.4) says.Add("The frame mostly waited on the graphics card: those moments are heavy for the GPU, and lower graphics settings help there.");
        else if (threads >= 0.4 && top.Length > 0 && top != HitchRecorderService.Driver)
            says.Add($"The frame mostly waited for the game's other threads, which were busy with {top}. That's the game's own work, which settings from outside can't shorten.");
        grp.VerdictText = says.Count > 0 ? string.Join(" ", says) : "Good to know for bug reports: Export report includes the full file.";
        return grp;
    }

    /// <summary>
    /// Microstutter: frames that take very different times one after the other (16, 9, 22, 11 ms...) feel
    /// rough even with a good average and no hitches. Measured from the recorded frame times, leaving out
    /// loading pauses and hitches (the other groups cover those). The fix is a frame cap at the rate the game
    /// holds 95% of the time, so every frame waits to the same length.
    /// </summary>
    public static StutterGroup? Pacing(SessionData d, Dictionary<string, string> ini)
    {
        var ms = new List<float>(d.Ms.Length);
        for (int i = 1; i < d.Ms.Length; i++)
            if (d.Ms[i] > 0 && d.Ms[i] < LoadingMs) ms.Add(d.Ms[i]);
        if (ms.Count < 3000) return null;   // under a minute or so: too little to judge
        var sorted = ms.OrderBy(x => x).ToList();
        double med = sorted[sorted.Count / 2], p95 = sorted[(int)(sorted.Count * 0.95)];
        double avgFps = ms.Count * 1000.0 / ms.Sum(x => (double)x);
        int pairs = 0, uneven = 0; double sumDelta = 0;
        double limit = Math.Max(2.0, med * 0.3);
        for (int i = 1; i < ms.Count; i++)
        {
            double a = ms[i - 1], b = ms[i];
            if (a >= med * 2.5 || b >= med * 2.5) continue;   // a hitch, not pacing
            pairs++;
            double dl = Math.Abs(b - a);
            sumDelta += dl;
            if (dl >= limit) uneven++;
        }
        if (pairs < 1000) return null;
        double share = uneven / (double)pairs;
        if (share < 0.10) return null;   // even enough (Phantom Blade Zero at 80 fps: 3-8%, at 60 fps with dips: 17%)

        int cur = int.TryParse(Get(ini, "FrameRate", "MaxFps"), out int c) ? c : 0;
        int target = (int)(1000.0 / p95) / 5 * 5;
        if (target < 30) target = 30;
        var grp = new StutterGroup
        {
            Title = "Uneven frame pacing",
            Glyph = "",
            Count = uneven,
            CountNote = $"{share:P0} of frames · {sumDelta / pairs:F1} ms average change from one frame to the next",
            Explanation = $"Between the hitches, frames took quite different times one after another (more than {limit:F0} ms apart in {share:P0} of frames). " +
                          "That feels like a slight judder even when the average frame rate is good.",
        };
        if (cur > 0 && cur <= target + 2)
        {
            grp.Verdict = FixVerdict.CannotFix;
            grp.VerdictText = $"The frame rate limit ({cur} fps) is already at or below what the game holds, so this comes from the game itself. Lower graphics settings give it more headroom.";
        }
        else if (target < avgFps * 0.75)
        {
            // not applied by Optimize: it would cost a quarter or more of the frame rate
            grp.Verdict = FixVerdict.MayHelp;
            grp.VerdictText = $"A frame rate limit of {target} fps would even it out, but costs {1 - target / avgFps:P0} of the {avgFps:F0} fps average, so it's your call " +
                              "(Settings › Frame rate limit). Lower graphics settings give the game more headroom instead.";
        }
        else
        {
            grp.Verdict = FixVerdict.CanFix;
            grp.VerdictText = $"The game held {target} fps or more 95% of the time. With the frame rate limit there, every frame waits to the same length. " +
                              "With frame generation (DLSS FG, FSR FG), set the limit in the driver instead.";
            grp.Changes.Add(new("FrameRate", "MaxFps", target.ToString(), $"the game held {target} fps 95% of the time; frames come at an even pace"));
        }
        return grp;
    }
}
