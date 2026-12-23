using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

/// <summary>
/// Safe mode (0.6.2, safemode.cpp): after two crashed launches in a row the DLL starts the game with the
/// optional and experimental parts off (level 1); two more and it stays out of the game (level 2). The state is
/// glidepath_safemode.txt next to glidepath.ini, one section per game exe. Safe mode ends when glidepath.ini
/// changes or Level is set back to 0.
/// 0.6.8: level 1 then turns the parts back on one launch at a time (Testing) and names the one whose launch
/// crashed (Found, with its settings in FoundKeys).
/// </summary>
public static class SafeModeService
{
    public record State(string Exe, int Level, string Reason, string Since, string Testing, string Found,
                        (string Section, string Key, string Value)[] FoundKeys)
    {
        /// <summary>Safe mode found the part that crashes (and is running with only that part off).</summary>
        public bool HasFound => Level == 1 && FoundKeys.Length > 0 && Testing.Length == 0;
    }

    /// <summary>
    /// What level 1 turns off - the same settings as safemode.cpp's GROUPS (tools/release_check.py compares the two lists).
    /// Default is what the DLL uses when glidepath.ini doesn't name the setting.
    /// </summary>
    static readonly (string Section, string Key, string Off, string Default)[] Parts =
    {
        ("UE", "Enabled", "0", "0"), ("Fix", "SuballocateZeroed", "0", "0"), ("Fix", "ZeroedGpuWrittenTextures", "0", "0"),
        ("Fix", "FreshGpuWrittenTextures", "0", "0"), ("Fix", "SuballocateRenderTargets", "0", "0"), ("Fix", "RenderTargetsNotZeroed", "0", "0"),
        ("Fix", "SuballocateNotResident", "0", "0"), ("Advanced", "SuballocateGpuWrittenTextures", "0", "0"), ("Fix", "DeferVirtualFree", "0", "0"),
        ("Fix", "AdjustVramReport", "0", "1"), ("Shaders", "Async", "0", "0"), ("Shaders", "AsyncCompute", "0", "0"), ("Shaders", "Ahead", "0", "0"),
        ("Shaders", "AheadCompute", "0", "1"), ("Shaders", "Scout", "0", "0"), ("Advanced", "CacheCores", "0", "0"),
        ("Advanced", "LoadD3D12Early", "0", "1"), ("FrameRate", "LowLatency", "0", "0"), ("Overlay", "Overlay", "0", "0"),
        ("Shaders", "PreloadMessage", "0", "0"), ("Prefetch", "Prefetch", "0", "0"), ("Fix", "CacheDisplayModes", "0", "0"),
        ("Fix", "CacheDeviceNames", "0", "0"), ("Fix", "DriverHeaps", "0", "0"), ("Environment", "Enabled", "0", "1"), ("Fix", "BatchAccelBuilds", "0", "0"),
        ("Diagnostics", "HitchRecorder", "0", "0"), ("Input", "Mode", "off", "off"), ("Advanced", "DebugLayer", "0", "0"),
        ("Advanced", "FakeVramMB", "0", "0"), ("Witcher3", "ParallelProximity", "0", "0"), ("Fix", "GcIncrementalPurge", "0", "0"),
        ("Fix", "AreaSweepFast", "0", "0"), ("Fix", "SkyLightNoWait", "0", "0"), ("Fix", "SkyRecaptureOnChange", "0", "0"),
        ("Fix", "ReflectionUploadsPerFrame", "0", "0"), ("Fix", "CacheAllocationInfo", "0", "0"), ("Streaming", "TimeSliceBlockingLevels", "0", "0"),
        ("Shaders", "RayTracingNoWait", "0", "0"), ("Shaders", "RayTracingAhead", "0", "0"), ("Shaders", "RayTracingBuildPriority", "0", "0"),
        ("Shaders", "RayTracingKeepPipeline", "0", "0"), ("Preload", "Preload", "0", "0"), ("Preload", "Learn", "0", "0"), ("Preload", "Keep", "0", "0"),
        ("Fix", "KeepWidgets", "", ""), ("Fix", "PrebuildWidgets", "", ""), ("Shaders", "Preload", "0", "1"), ("Shaders", "RayTracing", "0", "1"),
        ("Shaders", "AsyncBackground", "0", "0"), ("Fix", "DirectStreamViews", "0", "0"), ("Fix", "DlssSpares", "0", "0"), ("UE", "RemoveBlock", "1", "1"),
        ("Diagnostics", "Diagnose", "0", "0"), ("Advanced", "RaiseDirectQueue", "0", "0"),
        ("UE.Live", "Enabled", "0", "0"), ("Fix", "SuballocateSystemBuffers", "0", "0"), ("Shaders", "AheadLibrary", "0", "0"),
        ("Mono", "GCParams", "", ""), ("Mono", "JitRecord", "0", "0"), ("Streaming", "TimeSliceBeforeMatchStart", "0", "0"),
    };

    /// <summary>The settings to write so everything level 1 turns off is off for good: the ones that aren't off already.</summary>
    public static (string Section, string Key, string Value)[] TurnOff(GameEntry g)
    {
        var ini = IniService.Read(IniService.IniPath(g));
        return Parts.Where(p => !(ini.TryGetValue($"{p.Section}:{p.Key}", out var v) ? v : p.Default).Equals(p.Off, StringComparison.OrdinalIgnoreCase))
                    .Select(p => (p.Section, p.Key, p.Off)).ToArray();
    }

    public static string StatePath(GameEntry g) =>
        Path.Combine(Path.GetDirectoryName(IniService.IniPath(g)) ?? g.BinDir, "glidepath_safemode.txt");

    /// <summary>"Fix:ZeroedGpuWrittenTextures=0;Shaders:Async=0" (safemode.cpp's FoundKeys) as settings.</summary>
    static (string, string, string)[] ParseKeys(string s)
    {
        var list = new List<(string, string, string)>();
        foreach (var part in s.Split(';', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries))
        {
            int colon = part.IndexOf(':'), eq = part.IndexOf('=');
            if (colon <= 0 || eq <= colon + 1) continue;
            list.Add((part[..colon], part[(colon + 1)..eq], part[(eq + 1)..]));
        }
        return list.ToArray();
    }

    /// <summary>The game's safe mode, if any exe of it is in safe mode now; null when all is normal.</summary>
    public static State? Get(GameEntry g)
    {
        string path = StatePath(g);
        if (!File.Exists(path)) return null;
        State? worst = null;
        string? sec = null;
        int level = 0; string reason = "", since = "", testing = "", found = "", keys = "", stamp = "";
        ulong iniNow = 0;
        try { iniNow = (ulong)File.GetLastWriteTimeUtc(IniService.IniPath(g)).ToFileTimeUtc(); } catch { }
        void Flush()
        {
            // the DLL ends safe mode at the next launch when glidepath.ini changed; say so already
            bool over = iniNow != 0 && ulong.TryParse(stamp, System.Globalization.NumberStyles.HexNumber, null, out ulong then) && then != 0 && then != iniNow;
            if (sec != null && level > 0 && !over && (worst == null || level > worst.Level))
                worst = new State(sec, level, reason, since, testing, found, ParseKeys(keys));
            level = 0; reason = ""; since = ""; testing = ""; found = ""; keys = ""; stamp = "";
        }
        try
        {
            foreach (var raw in File.ReadAllLines(path))
            {
                string line = raw.Trim();
                if (line.StartsWith('[') && line.EndsWith(']')) { Flush(); sec = line[1..^1]; continue; }
                int eq = line.IndexOf('=');
                if (eq <= 0 || sec == null) continue;
                string k = line[..eq].Trim(), v = line[(eq + 1)..].Trim();
                if (k.Equals("Level", StringComparison.OrdinalIgnoreCase)) int.TryParse(v, out level);
                else if (k.Equals("Reason", StringComparison.OrdinalIgnoreCase)) reason = v;
                else if (k.Equals("Since", StringComparison.OrdinalIgnoreCase)) since = v;
                else if (k.Equals("Testing", StringComparison.OrdinalIgnoreCase)) testing = v;
                else if (k.Equals("Found", StringComparison.OrdinalIgnoreCase)) found = v;
                else if (k.Equals("FoundKeys", StringComparison.OrdinalIgnoreCase)) keys = v;
                else if (k.Equals("IniStamp", StringComparison.OrdinalIgnoreCase)) stamp = v;
            }
            Flush();
        }
        catch { return null; }
        return worst;
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool WritePrivateProfileString(string section, string? key, string? value, string file);

    /// <summary>Back to normal at the next launch.</summary>
    public static void TryNormal(GameEntry g, string exe)
    {
        string path = StatePath(g);
        WritePrivateProfileString(exe, "Level", "0", path);
        WritePrivateProfileString(exe, "Crashes", "0", path);
        foreach (var k in new[] { "Reason", "Since", "IniStamp", "Step", "Kept", "Blamed", "Testing", "Found", "FoundKeys" })
            WritePrivateProfileString(exe, k, null, path);
    }
}
