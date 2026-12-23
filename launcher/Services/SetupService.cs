using System.IO;
using System.Reflection;
using System.Text.Json;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

// What a glidepath.ini really means: a line that isn't there is the DLL's built-in value (tools/dll_defaults.json, which
// tools/profile_check.py keeps equal to the code). Used to compare two settings files by what they do.
public static class SetupService
{
    static readonly Lazy<Dictionary<string, string>> BuiltIn = new(() =>
    {
        using var s = Assembly.GetExecutingAssembly().GetManifestResourceStream("dll_defaults.json");
        var d = s == null ? null : JsonSerializer.Deserialize<Dictionary<string, string>>(s);
        return new Dictionary<string, string>(d ?? new(), StringComparer.OrdinalIgnoreCase);
    });

    /// <summary>The DLL's own value for "Section:Key"; null for one it has none for (an engine variable, say).</summary>
    public static string? DefaultOf(string sectionKey) => BuiltIn.Value.TryGetValue(sectionKey, out var v) ? v : null;

    /// <summary>A setting the DLL knows but works its own value out for: without a line in the file nobody can say what it is.</summary>
    public static bool WorkedOut(string sectionKey) => BuiltIn.Value.TryGetValue(sectionKey, out var v) && v == null;

    /// <summary>The value a settings file leads to; null = neither in the file nor known.</summary>
    public static string? Value(Dictionary<string, string> ini, string sectionKey) =>
        ini.TryGetValue(sectionKey, out var v) && v.Trim().Length > 0 ? v.Trim() : DefaultOf(sectionKey);

    static bool On(Dictionary<string, string> ini, string sectionKey) => (Value(ini, sectionKey) ?? "0") != "0";

    // the sections that hold a game's fixes; the others (frame rate limit, stats panel, benchmark, diagnostics) are the player's own taste
    static readonly string[] FixSections = { "Fix", "Shaders", "Advanced", "UE", "UE.SystemSettings", "UE.Live", "UE.Live.Set", "Preload", "Streaming", "Mono", "Environment" };
    // sized for the graphics card or this PC, keys and logging, and what is never part of a setup
    static readonly HashSet<string> NotCompared = new(StringComparer.OrdinalIgnoreCase)
    {
        "Fix:BlockMB", "Fix:PrewarmBlocks", "Fix:MaxPoolMB", "Fix:MaxHostPoolMB", "Fix:HostBlockMB", "Shaders:MaxHeld", "Shaders:PreloadThreads", "Shaders:AheadThreads",
        "Shaders:AheadScanThreads", "Shaders:AsyncThreads", "Shaders:AsyncMaxQueue", "Shaders:PreloadMessage", "Shaders:PreloadMessageGame", "Shaders:MaxRecordingMB",
        "Advanced:CacheCores", "Advanced:LoadD3D12Early", "Advanced:ToggleKey", "Advanced:CaptureKey", "Advanced:Logging", "Advanced:FrameTimes", "Advanced:HitchMs",
        "Advanced:SafeMode", "Advanced:CrashInfo", "Fix:ToggleKey", "Shaders:AsyncComputeGuard", "UE.Live:DumpAfter", "UE.Live:DumpEvery", "UE:RemoveBlock", "UE:ConfigFolder",
    };

    /// <summary>
    /// Does this settings file have the same fixes on as the game's tested setup? What is sized for the card and what is the
    /// player's own taste (keys, limits, panels) doesn't count.
    /// </summary>
    public static bool SameFixes(string iniPath, string setupPath)
    {
        try
        {
            if (!File.Exists(iniPath) || !File.Exists(setupPath)) return false;
            var a = IniService.Read(iniPath); var b = IniService.Read(setupPath);
            bool ue = On(a, "UE:Enabled") || On(b, "UE:Enabled"), live = On(a, "UE.Live:Enabled") || On(b, "UE.Live:Enabled");
            // on a PC with less memory "Tune for my PC" puts the Any PC engine settings in place of the High-end ones (S.T.A.L.K.E.R. 2's setup has those)
            bool smallerPc = EngineTweaksService.SameSettings(EngineTweaksService.ReadSection(setupPath, EngineTweaksService.Section), EngineTweaksService.HighEnd.Lines) &&
                             EngineTweaksService.SameSettings(EngineTweaksService.ReadSection(iniPath, EngineTweaksService.Section), EngineTweaksService.AnyPc.Lines);
            foreach (string k in a.Keys.Union(b.Keys, StringComparer.OrdinalIgnoreCase))
            {
                int sep = k.IndexOf(':');
                if (sep <= 0 || !FixSections.Contains(k[..sep], StringComparer.OrdinalIgnoreCase) || NotCompared.Contains(k)) continue;
                if (k.StartsWith("UE.SystemSettings:", StringComparison.OrdinalIgnoreCase) &&
                    (!ue || smallerPc || EngineTweaksService.IsSizedForCard(k[(sep + 1)..]))) continue;    // off in both, or left out on a smaller card
                if (!live && k.StartsWith("UE.Live", StringComparison.OrdinalIgnoreCase)) continue;
                if (WorkedOut(k) && !(a.ContainsKey(k) && b.ContainsKey(k))) continue;
                if (!string.Equals(Value(a, k) ?? "", Value(b, k) ?? "", StringComparison.OrdinalIgnoreCase)) return false;
            }
            return true;
        }
        catch { return true; }   // unreadable right now: say nothing about it
    }
}
