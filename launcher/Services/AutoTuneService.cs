using System.IO;
using System.Text.Json;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

public class TuneChange
{
    public string Section { get; set; } = "";
    public string Key { get; set; } = "";
    public string Value { get; set; } = "";
    public string? Original { get; set; }       // null = the key wasn't in glidepath.ini
}

public class TuneStep
{
    public string Label { get; set; } = "";
    public string Why { get; set; } = "";
    public List<TuneChange> Changes { get; set; } = new();
    public bool Selected { get; set; } = true;
    public string Result { get; set; } = "";    // "", "kept", "undone"
    public string? Run { get; set; }             // the benchmark run that decided it
    public double Avg { get; set; }
    public double Low1 { get; set; }
    public double Low01 { get; set; }
    public string Note { get; set; } = "";
}

public class TuneState
{
    public DateTime Started { get; set; }
    public DateTime StepStart { get; set; }      // a run saved after this one decides the current step
    public int Index { get; set; } = -1;         // -1 = waiting for the baseline run
    public string? BaselineRun { get; set; }
    public double BestAvg { get; set; }
    public double BestLow1 { get; set; }
    public double BestLow01 { get; set; }
    public double BaseAvg { get; set; }
    public double BaseLow1 { get; set; }
    public double BaseLow01 { get; set; }
    public double BaseSeconds { get; set; }
    public List<TuneStep> Steps { get; set; } = new();
    public bool Done { get; set; }
    public TuneStep? Current => Index >= 0 && Index < Steps.Count ? Steps[Index] : null;
}

/// <summary>
/// Auto-tune (0.6.2): a baseline benchmark run, then one setting changed per run. A change is kept
/// when the 1% low rises at least 3% and neither the 0.1% low (5%) nor the average (10%) drops
/// beyond run-to-run noise; otherwise it's put back. Kept changes stack, so each one is measured
/// against the best so far. State: glidepath_autotune.json in the game folder.
/// </summary>
public static class AutoTuneService
{
    public const double NeedLow1 = 1.03, AllowLow01 = 0.95, AllowAvg = 0.90;
    static readonly JsonSerializerOptions Json = new() { WriteIndented = true };

    public static string StatePath(GameEntry g) => Path.Combine(g.BinDir, "glidepath_autotune.json");

    public static TuneState? Load(GameEntry g)
    {
        try { return File.Exists(StatePath(g)) ? JsonSerializer.Deserialize<TuneState>(File.ReadAllText(StatePath(g))) : null; }
        catch { return null; }
    }

    /// <summary>When the game run this belongs to was started, from the first line of Glidepath's logs; null = not known.</summary>
    public static DateTime? LaunchOf(GameEntry g, DateTime run)
    {
        DateTime? best = null;
        foreach (string f in new[] { "glidepath.log", "glidepath.last-launch.log", "glidepath.previous.log" })
        {
            try
            {
                using var sr = new StreamReader(new FileStream(Path.Combine(g.BinDir, f), FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete));
                string line = sr.ReadLine() ?? "";
                int at = line.LastIndexOf("--- ", StringComparison.Ordinal);   // "... --- Sun Dec 13 18:27:59 2026"
                string when = at < 0 ? "" : System.Text.RegularExpressions.Regex.Replace(line[(at + 4)..].Trim(), @"\s+", " ");
                if (DateTime.TryParseExact(when, "ddd MMM d HH:mm:ss yyyy", System.Globalization.CultureInfo.InvariantCulture, System.Globalization.DateTimeStyles.None, out var start)
                    && start <= run && (best == null || start > best)) best = start;
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }
        return best;
    }

    public static void Save(GameEntry g, TuneState s) => File.WriteAllText(StatePath(g), JsonSerializer.Serialize(s, Json));
    public static void Clear(GameEntry g) { try { File.Delete(StatePath(g)); } catch { } }

    /// <summary>What's worth trying in this game on this PC, given its current settings.</summary>
    public static List<TuneStep> Candidates(GameEntry g, HardwareInfo hw, Dictionary<string, string> ini)
    {
        string? Raw(string s, string k) => ini.TryGetValue($"{s}:{k}", out var v) ? v.Trim() : null;
        string Get(string s, string k) => Raw(s, k) ?? SettingCatalog.Find(s, k)?.Default ?? "";
        var list = new List<TuneStep>();
        void Try(string label, string why, params (string s, string k, string v)[] ch)
        {
            if (ch.All(c => Get(c.s, c.k).Equals(c.v, StringComparison.OrdinalIgnoreCase))) return;   // already so
            list.Add(new TuneStep
            {
                Label = label, Why = why,
                Changes = ch.Select(c => new TuneChange { Section = c.s, Key = c.k, Value = c.v, Original = Raw(c.s, c.k) }).ToList(),
            });
        }
        double vramGb = hw.VramMB / 1024.0;
        bool fixOn = Get("Fix", "Suballocate") != "0";
        bool ue = g.Engine.StartsWith("UE", StringComparison.OrdinalIgnoreCase);

        if (fixOn && hw.VramMB >= 11500 && Get("Fix", "SuballocateRenderTargets") == "0")
            Try("Pool screen buffers too", "Render targets made while you play come from the pool (with 256 MB blocks, which they need).",
                ("Fix", "SuballocateRenderTargets", "1"), ("Fix", "BlockMB", "256"));
        else if (fixOn && hw.VramMB >= 11500 && Get("Fix", "BlockMB") == "128")
            Try("Bigger memory blocks (256 MB)", "Fewer, bigger reservations: larger requests fit the pool.", ("Fix", "BlockMB", "256"));
        else if (fixOn && vramGb > 0 && vramGb <= 8 && Get("Fix", "BlockMB") == "128")
            Try("Smaller memory blocks (64 MB)", "Less memory sits reserved but unused on cards with 8 GB or less.", ("Fix", "BlockMB", "64"));

        if (fixOn) Try("Load textures faster", "The copy queue the game streams textures on runs at high priority.", ("Fix", "RaiseCopyQueue", "1"));
        Try("High priority for the game's drawing", "The game's main graphics queue runs at high priority.", ("Advanced", "RaiseDirectQueue", "1"));
        if (ue && Get("Shaders", "Record") != "0")
            Try("Build shaders ahead", "Shaders the game will need are built on spare CPU cores before it asks.", ("Shaders", "Ahead", "1"));
        if (Get("FrameRate", "MaxFps") == "0")
            Try("Cap just under the refresh rate", "Frames stay inside the monitor's refresh window, which evens out pacing with G-Sync / FreeSync.",
                ("FrameRate", "AutoCap", "1"));
        // CacheCores is never tuned on (user, 2026-12-14): Windows' Game Bar already places games on the V-Cache cores;
        // the player turns it on by hand if they want it.
        Try("Finer Windows timer", "Waits in the game end closer to when they should.", ("FrameRate", "TimerResolution", "1"));
        return list;
    }

    /// <summary>The value a change puts back when undone: the original, or the default when the key wasn't set.</summary>
    public static string UndoValue(TuneChange c) => c.Original ?? SettingCatalog.Find(c.Section, c.Key)?.Default ?? "0";

    /// <summary>
    /// A new run came in. Returns the settings to write (the step's undo, then the next step's changes).
    /// </summary>
    public static List<(string Section, string Key, string Value)> OnRun(TuneState s, SessionFile run, FrameStats st, Func<TuneChange, string?> currentValue)
    {
        var writes = new List<(string, string, string)>();
        if (s.Index < 0)
        {
            s.BaselineRun = Path.GetFileName(run.FramesPath);
            s.BestAvg = s.BaseAvg = st.AvgFps; s.BestLow1 = s.BaseLow1 = st.Low1Fps; s.BestLow01 = s.BaseLow01 = st.Low01Fps;
            s.BaseSeconds = st.Seconds;
        }
        else if (s.Current is TuneStep step)
        {
            step.Run = Path.GetFileName(run.FramesPath);
            step.Avg = st.AvgFps; step.Low1 = st.Low1Fps; step.Low01 = st.Low01Fps;
            bool keep = st.Low1Fps >= s.BestLow1 * NeedLow1 && st.Low01Fps >= s.BestLow01 * AllowLow01 && st.AvgFps >= s.BestAvg * AllowAvg;
            string Pct(double a, double b) => b > 0 ? $"{(a - b) / b * 100:+0;-0;0}%" : "";
            step.Note = $"1% low {Pct(st.Low1Fps, s.BestLow1)}, 0.1% low {Pct(st.Low01Fps, s.BestLow01)}, average {Pct(st.AvgFps, s.BestAvg)}";
            if (keep)
            {
                step.Result = "kept";
                s.BestAvg = st.AvgFps; s.BestLow1 = st.Low1Fps; s.BestLow01 = st.Low01Fps;
            }
            else
            {
                step.Result = "undone";
                foreach (var c in step.Changes) writes.Add((c.Section, c.Key, UndoValue(c)));
                step.Note += st.Low1Fps < s.BestLow1 * NeedLow1 && st.Low1Fps >= s.BestLow1 * 0.97 ? " · no clear change" : "";
            }
        }
        // the next selected step
        int next = s.Index + 1;
        while (next < s.Steps.Count && !s.Steps[next].Selected) next++;
        s.Index = next;
        s.StepStart = DateTime.Now;
        if (s.Current is TuneStep n)
            foreach (var c in n.Changes)
            {
                c.Original = currentValue(c);   // what the game has now, after the steps before
                writes.Add((c.Section, c.Key, c.Value));
            }
        else s.Done = true;
        return writes;
    }

    /// <summary>Stopping: the step being tried is put back; with undoAll, every kept one too.</summary>
    public static List<(string Section, string Key, string Value)> Stop(TuneState s, bool undoAll)
    {
        var writes = new List<(string, string, string)>();
        if (s.Current is TuneStep cur && !s.Done) foreach (var c in cur.Changes) writes.Add((c.Section, c.Key, UndoValue(c)));
        if (undoAll)
            foreach (var st in s.Steps.Where(x => x.Result == "kept").Reverse())
                foreach (var c in st.Changes) writes.Add((c.Section, c.Key, UndoValue(c)));
        return writes;
    }
}
