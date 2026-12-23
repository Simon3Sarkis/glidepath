using System.IO;
using GlidepathManager.Models;
using Microsoft.Win32;

namespace GlidepathManager.Services;

public enum CheckState { Good, Consider, Info }

/// <summary>One Windows or driver setting that affects smoothness, as found on this PC.</summary>
public record SystemCheck(string Title, string Status, string Advice, CheckState State, string? OpenTarget = null, string? OpenText = null)
{
    public string Glyph => State switch { CheckState.Good => "", CheckState.Consider => "", _ => "" };
    public string StateText => State switch { CheckState.Good => "Good", CheckState.Consider => "Worth a look", _ => "For your information" };
}

/// <summary>
/// Reads Windows and graphics-driver settings that matter for stutter and reports them with
/// plain advice. It only reads: nothing here changes a setting. "Open" buttons go to the
/// Windows page where the user can change it.
/// </summary>
public static partial class SystemCheckService
{
    public static List<SystemCheck> Run(HardwareInfo hw, IReadOnlyList<GameEntry>? games = null)
    {
        games ??= Array.Empty<GameEntry>();
        var list = new List<SystemCheck>();
        void Try(Func<SystemCheck?> f) { try { if (f() is { } c) list.Add(c); } catch { } }
        Try(GpuScheduling);
        Try(GameMode);
        Try(BackgroundRecording);
        Try(() => ShaderCache(hw));
        Try(PageFile);
        Try(() => Memory(hw));
        Try(() => DualDieCpu(hw));
        Try(() => GameDrives(games));
        Try(() => HybridGraphics(games));
        Try(() => VideoMemoryInUse(hw));
        return list;
    }

    static object? Reg(RegistryKey hive, string path, string name)
    {
        using var k = hive.OpenSubKey(path);
        return k?.GetValue(name);
    }

    static SystemCheck GpuScheduling()
    {
        var v = Reg(Registry.LocalMachine, @"SYSTEM\CurrentControlSet\Control\GraphicsDrivers", "HwSchMode");
        const string why = "Lets the graphics card manage its own work queue. NVIDIA DLSS Frame Generation needs it, and it usually gives steadier frame times.";
        return v switch
        {
            2 => new("Hardware-accelerated GPU scheduling", "On", why, CheckState.Good, "ms-settings:display-advancedgraphics", "Open graphics settings"),
            1 => new("Hardware-accelerated GPU scheduling", "Off", why + " Turn it on in Settings › System › Display › Graphics, then restart the PC.", CheckState.Consider,
                         "ms-settings:display-advancedgraphics", "Open graphics settings"),
            _ => new("Hardware-accelerated GPU scheduling", "Windows default", why + " Check it's on in Settings › System › Display › Graphics.", CheckState.Info,
                     "ms-settings:display-advancedgraphics", "Open graphics settings"),
        };
    }

    static SystemCheck GameMode()
    {
        var v = Reg(Registry.CurrentUser, @"Software\Microsoft\GameBar", "AutoGameModeEnabled");
        bool on = v is not int i || i != 0;   // missing = Windows' default, which is on
        const string why = "While you play, Windows holds back updates, driver installs and other background work.";
        return on ? new("Game Mode", "On", why, CheckState.Good, "ms-settings:gaming-gamemode", "Open Game Mode")
                  : new("Game Mode", "Off", why + " Turning it on avoids background work interrupting a game.", CheckState.Consider, "ms-settings:gaming-gamemode", "Open Game Mode");
    }

    static SystemCheck BackgroundRecording()
    {
        var dvr = Reg(Registry.CurrentUser, @"System\GameConfigStore", "GameDVR_Enabled");
        var capture = Reg(Registry.CurrentUser, @"Software\Microsoft\Windows\CurrentVersion\GameDVR", "AppCaptureEnabled");
        var history = Reg(Registry.CurrentUser, @"Software\Microsoft\Windows\CurrentVersion\GameDVR", "HistoricalCaptureEnabled");
        bool recording = (dvr is int d && d != 0) && (capture is not int c || c != 0) && history is int hc && hc != 0;
        const string why = "“Record what happened” keeps recording the last minutes of every game, which takes graphics card time and can cause hitches.";
        return recording
            ? new("Background recording (Xbox Game Bar)", "On", why + " Turn it off unless you use it (Settings › Gaming › Captures).", CheckState.Consider, "ms-settings:gaming-gamedvr", "Open Captures")
            : new("Background recording (Xbox Game Bar)", "Off", why, CheckState.Good, "ms-settings:gaming-gamedvr", "Open Captures");
    }

    static long FolderBytes(string dir)
    {
        if (!Directory.Exists(dir)) return -1;
        long total = 0;
        foreach (var f in new DirectoryInfo(dir).EnumerateFiles("*", SearchOption.AllDirectories))
            try { total += f.Length; } catch { }
        return total;
    }

    static SystemCheck? ShaderCache(HardwareInfo hw)
    {
        string local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        bool nvidia = hw.GpuName.Contains("NVIDIA", StringComparison.OrdinalIgnoreCase) || hw.GpuName.Contains("GeForce", StringComparison.OrdinalIgnoreCase);
        bool amd = hw.GpuName.Contains("AMD", StringComparison.OrdinalIgnoreCase) || hw.GpuName.Contains("Radeon", StringComparison.OrdinalIgnoreCase);
        if (nvidia)
        {
            var sizes = ShaderStateService.CacheFolders(nvidia: true).Select(FolderBytes).Where(b => b >= 0).ToList();   // older drivers keep it in LocalLow
            long bytes = sizes.Count > 0 ? sizes.Sum() : -1;
            if (bytes < 0) return new("Graphics driver shader cache", "Not found", "NVIDIA keeps built shaders in %LOCALAPPDATA%\\NVIDIA\\DXCache. If it's missing, the cache may be turned off: set Shader Cache Size to Unlimited in NVIDIA Control Panel › Manage 3D settings.", CheckState.Consider);
            double gb = bytes / 1073741824.0;
            const string how = "In NVIDIA Control Panel › Manage 3D settings, set Shader Cache Size to Unlimited (the default keeps about 16 GB, older drivers 4 GB).";
            const string full = "When the cache is full, the driver throws away older shaders and games build them again, which brings shader stutter back. ";
            // the driver's own size setting can't be read here, so judge by how much is in use
            if (gb >= 14.4 && gb < 16.6)
                return new("Graphics driver shader cache", $"{gb:F1} GB used, near the default size", full + how, CheckState.Consider);
            if (gb >= 9.4 && gb < 10.2)
                return new("Graphics driver shader cache", $"{gb:F1} GB used, near 10 GB", full + "If you set it to 10 GB, Unlimited keeps more (NVIDIA Control Panel › Manage 3D settings › Shader Cache Size).", CheckState.Consider);
            return gb >= 16.6
                ? new("Graphics driver shader cache", $"{gb:F1} GB used", "More than the driver's default allows, so the cache size has been raised. Shaders of many games can stay cached.", CheckState.Good)
                : new("Graphics driver shader cache", $"{gb:F1} GB used", "Room to spare. With many big games installed, a bigger cache keeps their shaders: " + how, CheckState.Good);
        }
        if (amd)
        {
            long bytes = Math.Max(FolderBytes(Path.Combine(local, "AMD", "DxcCache")), 0) + Math.Max(FolderBytes(Path.Combine(local, "AMD", "DxCache")), 0);
            return new("Graphics driver shader cache", $"{bytes / 1073741824.0:F1} GB used",
                "AMD keeps built shaders in %LOCALAPPDATA%\\AMD. Keep Shader Cache on in AMD Software › Gaming › Graphics; avoid “Reset Shader Cache” unless a game misbehaves.", CheckState.Info);
        }
        return null;
    }

    static SystemCheck PageFile()
    {
        var v = Reg(Registry.LocalMachine, @"SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management", "PagingFiles") as string[];
        bool none = v == null || v.All(s => string.IsNullOrWhiteSpace(s));
        const string why = "Games set aside more memory than they use; without a page file Windows can run out of room and the game stutters or crashes.";
        return none
            ? new("Page file", "Turned off", why + " Let Windows manage it: System Properties › Advanced › Performance › Virtual memory.", CheckState.Consider, "SystemPropertiesPerformance.exe", "Open Performance Options")
            : new("Page file", "On", why, CheckState.Good);
    }

    static SystemCheck Memory(HardwareInfo hw)
    {
        double gb = hw.RamMB / 1024.0;
        return gb < 15
            ? new("System memory", $"{gb:F0} GB", "Recent games want 16 GB or more. With less, close the browser and other programs while playing, and prefer the “Any PC” engine settings.", CheckState.Consider)
            : new("System memory", $"{gb:F0} GB", gb >= 30 ? "Plenty for the “High-end PC” engine settings." : "Enough for games; the “Any PC” engine settings suit it best.", CheckState.Good);
    }

    static SystemCheck? DualDieCpu(HardwareInfo hw)
    {
        if (!hw.IsDualCcdX3D) return null;
        return new("Processor with two dies", $"{hw.BigL3MB} MB + {hw.SmallL3MB} MB L3 cache",
            "Games run fastest on the die with the extra cache. Windows' Game Bar and AMD's driver move the games they recognize there. If one runs worse than expected, open Game Bar in it (Win+G), Settings, and tick “Remember this is a game”.",
            CheckState.Info);
    }
}
