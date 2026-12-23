using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using GlidepathManager.Models;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;

namespace GlidepathManager.Services;

// GLIDEPATH 0.6.1: drive type per game, laptops with two graphics chips, and video memory other
// programs hold before a game starts. Read-only, like the rest of the PC check.
public static partial class SystemCheckService
{
    // ------------------------------------------------------------------ games on a hard drive

    [StructLayout(LayoutKind.Sequential)]
    struct StoragePropertyQuery { public int PropertyId, QueryType; public byte Extra; }
    [StructLayout(LayoutKind.Sequential)]
    struct SeekPenaltyDescriptor { public uint Version, Size; [MarshalAs(UnmanagedType.U1)] public bool IncursSeekPenalty; }

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr sa, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(SafeFileHandle h, uint code, ref StoragePropertyQuery inBuf, int inSize,
                                       out SeekPenaltyDescriptor outBuf, int outSize, out int returned, IntPtr overlapped);

    /// <summary>True for a spinning hard drive, false for an SSD, null when Windows can't say (network, some USB drives).</summary>
    public static bool? IsHardDrive(string path)
    {
        string? root = Path.GetPathRoot(Path.GetFullPath(path));
        if (string.IsNullOrEmpty(root) || root.StartsWith(@"\\")) return null;
        if (new DriveInfo(root).DriveType != DriveType.Fixed && new DriveInfo(root).DriveType != DriveType.Removable) return null;
        // no access rights needed to ask the device about itself
        using var h = CreateFileW(@"\\.\" + root.TrimEnd('\\'), 0, 3 /* read | write share */, IntPtr.Zero, 3 /* open existing */, 0, IntPtr.Zero);
        if (h.IsInvalid) return null;
        var q = new StoragePropertyQuery { PropertyId = 7 /* StorageDeviceSeekPenaltyProperty */, QueryType = 0 };
        if (!DeviceIoControl(h, 0x2D1400 /* IOCTL_STORAGE_QUERY_PROPERTY */, ref q, Marshal.SizeOf<StoragePropertyQuery>(),
                             out var d, Marshal.SizeOf<SeekPenaltyDescriptor>(), out _, IntPtr.Zero)) return null;
        return d.IncursSeekPenalty;
    }

    static SystemCheck? GameDrives(IReadOnlyList<GameEntry> games)
    {
        var mine = games.Where(g => g.IsInstalled && Directory.Exists(g.BinDir)).ToList();
        if (mine.Count == 0) return null;
        var slow = new List<string>();
        var drives = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var byDrive in mine.GroupBy(g => Path.GetPathRoot(g.BinDir) ?? "", StringComparer.OrdinalIgnoreCase))
        {
            bool? hdd = null;
            try { hdd = IsHardDrive(byDrive.Key); } catch { }
            if (hdd == null) continue;
            drives.Add(byDrive.Key.TrimEnd('\\'));
            if (hdd == true) slow.AddRange(byDrive.Select(g => $"{g.Name} ({byDrive.Key.TrimEnd('\\')})"));
        }
        if (drives.Count == 0) return null;
        const string why = "Games load the world while you move through it. A hard drive takes several milliseconds per read, so that loading turns into hitches; an SSD is many times faster.";
        return slow.Count > 0
            ? new("Games on a hard drive", string.Join(", ", slow.Take(4)) + (slow.Count > 4 ? $" and {slow.Count - 4} more" : ""),
                  why + " Move these to an SSD (Steam: Properties › Installed Files › Move install folder).", CheckState.Consider)
            : new("Game drives", $"SSD ({string.Join(", ", drives.OrderBy(d => d))})", why, CheckState.Good);
    }

    // ------------------------------------------------------------------ laptops with two graphics chips

    [StructLayout(LayoutKind.Sequential)]
    struct SystemPowerStatus { public byte ACLineStatus, BatteryFlag, BatteryLifePercent, SystemStatusFlag; public int BatteryLifeTime, BatteryFullLifeTime; }
    [DllImport("kernel32.dll")] static extern bool GetSystemPowerStatus(out SystemPowerStatus s);

    static List<string> DisplayAdapters()
    {
        var list = new List<string>();
        using var cls = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}");
        if (cls == null) return list;
        foreach (var name in cls.GetSubKeyNames())
        {
            if (name.Length != 4 || !name.All(char.IsDigit)) continue;
            try
            {
                using var k = cls.OpenSubKey(name);
                if (k?.GetValue("DriverDesc") is string d && !d.Contains("Basic", StringComparison.OrdinalIgnoreCase) &&
                    !d.Contains("Virtual", StringComparison.OrdinalIgnoreCase) && !d.Contains("Parsec", StringComparison.OrdinalIgnoreCase) &&
                    !d.Contains("Remote", StringComparison.OrdinalIgnoreCase) && !d.Contains("Indirect", StringComparison.OrdinalIgnoreCase))
                    list.Add(d);
            }
            catch { }
        }
        return list.Distinct(StringComparer.OrdinalIgnoreCase).ToList();
    }

    static bool IsIntegrated(string n)
    {
        string s = n.ToLowerInvariant();
        if (s.Contains("intel") && (s.Contains("uhd") || s.Contains("iris") || s.Contains("hd graphics") || s == "intel(r) arc(tm) graphics")) return true;
        if ((s.Contains("amd") || s.Contains("radeon")) && !s.Contains(" rx ") && !s.Contains("pro w") && !s.Contains("radeon pro") &&
            (s.EndsWith("radeon(tm) graphics") || s.EndsWith("radeon graphics") || System.Text.RegularExpressions.Regex.IsMatch(s, @"radeon(\(tm\))? \d{3}m"))) return true;
        return false;
    }

    static SystemCheck? HybridGraphics(IReadOnlyList<GameEntry> games)
    {
        var adapters = DisplayAdapters();
        var integrated = adapters.Where(IsIntegrated).ToList();
        var discrete = adapters.Where(a => !IsIntegrated(a)).ToList();
        if (integrated.Count == 0 || discrete.Count == 0) return null;
        bool battery = GetSystemPowerStatus(out var ps) && ps.BatteryFlag != 128 && ps.BatteryFlag != 255;
        if (!battery)
            return new("Two graphics chips", Loc.F("{0} and {1}", discrete[0], integrated[0]),
                "The processor's built-in graphics are switched on next to the graphics card. That's fine as long as the monitor is plugged into the graphics card, not the motherboard.",
                CheckState.Info);

        // Windows' own choice per program: Settings › System › Display › Graphics
        using var prefs = Registry.CurrentUser.OpenSubKey(@"Software\Microsoft\DirectX\UserGpuPreferences");
        string? global = prefs?.GetValue("DirectXUserGlobalSettings") as string;
        bool globalHigh = global != null && global.Contains("GpuPreference=2;");
        var notSet = new List<string>();
        foreach (var g in games.Where(g => g.IsInstalled && File.Exists(g.ExePath)))
        {
            string? v = prefs?.GetValue(g.ExePath) as string;
            bool high = v != null ? v.Contains("GpuPreference=2;") : globalHigh;
            if (!high) notSet.Add(g.Name);
        }
        const string why = "Laptops with two graphics chips can run a game on the processor's built-in one, which is much slower and stutters. The graphics driver usually picks the right one, but not always.";
        return notSet.Count > 0
            ? new("Laptop graphics: which chip games use", Loc.F("{0} and {1}", discrete[0], integrated[0]),
                  why + $" Set High performance for {string.Join(", ", notSet.Take(4))}{(notSet.Count > 4 ? $" and {notSet.Count - 4} more" : "")} in Settings › System › Display › Graphics.",
                  CheckState.Consider, "ms-settings:display-advancedgraphics", "Open graphics settings")
            : new("Laptop graphics: which chip games use", "High performance for every game with Glidepath", why, CheckState.Good,
                  "ms-settings:display-advancedgraphics", "Open graphics settings");
    }

    // ------------------------------------------------------------------ video memory already in use

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct PdhItem { public IntPtr Name; public uint CStatus; public double Value; }
    [DllImport("pdh.dll", CharSet = CharSet.Unicode)] static extern uint PdhOpenQueryW(string? src, IntPtr user, out IntPtr q);
    [DllImport("pdh.dll", CharSet = CharSet.Unicode)] static extern uint PdhAddEnglishCounterW(IntPtr q, string path, IntPtr user, out IntPtr c);
    [DllImport("pdh.dll")] static extern uint PdhCollectQueryData(IntPtr q);
    [DllImport("pdh.dll", CharSet = CharSet.Unicode)] static extern uint PdhGetFormattedCounterArrayW(IntPtr c, uint fmt, ref uint bytes, out uint count, IntPtr items);
    [DllImport("pdh.dll")] static extern uint PdhCloseQuery(IntPtr q);

    /// <summary>A Windows performance counter with a * instance, as instance name → value.</summary>
    static Dictionary<string, double> ReadCounter(string path)
    {
        var r = new Dictionary<string, double>();
        if (PdhOpenQueryW(null, IntPtr.Zero, out var q) != 0) return r;
        try
        {
            if (PdhAddEnglishCounterW(q, path, IntPtr.Zero, out var c) != 0 || PdhCollectQueryData(q) != 0) return r;
            uint bytes = 0;
            PdhGetFormattedCounterArrayW(c, 0x200 /* double */ | 0x1000 /* no cap at 100 */, ref bytes, out _, IntPtr.Zero);
            if (bytes == 0) return r;
            IntPtr buf = Marshal.AllocHGlobal((int)bytes);
            try
            {
                if (PdhGetFormattedCounterArrayW(c, 0x200 | 0x1000, ref bytes, out uint n, buf) != 0) return r;
                int size = Marshal.SizeOf<PdhItem>();
                for (int i = 0; i < n; i++)
                {
                    var it = Marshal.PtrToStructure<PdhItem>(buf + i * size);
                    string name = Marshal.PtrToStringUni(it.Name) ?? "";
                    r[name] = r.TryGetValue(name, out var v) ? v + it.Value : it.Value;
                }
            }
            finally { Marshal.FreeHGlobal(buf); }
        }
        finally { PdhCloseQuery(q); }
        return r;
    }

    static SystemCheck? VideoMemoryInUse(HardwareInfo hw)
    {
        if (hw.VramMB == 0) return null;
        // per adapter: "luid_0x00000000_0x0001234_phys_0" -> bytes; the graphics card is the one with the most
        var adapters = ReadCounter(@"\GPU Adapter Memory(*)\Dedicated Usage");
        if (adapters.Count == 0) return null;
        var card = adapters.OrderByDescending(kv => kv.Value).First();
        string luid = card.Key.Contains("_phys") ? card.Key[..card.Key.IndexOf("_phys")] : card.Key;
        double usedMB = card.Value / 1048576.0;
        // which programs hold it: "pid_1234_luid_0x..._phys_0"
        var perProcess = ReadCounter(@"\GPU Process Memory(*)\Dedicated Usage")
            .Where(kv => kv.Key.Contains(luid, StringComparison.OrdinalIgnoreCase))
            .Select(kv => (pid: int.TryParse(kv.Key.Split('_')[1], out int p) ? p : 0, mb: kv.Value / 1048576.0))
            .Where(x => x.pid > 0 && x.pid != Environment.ProcessId && x.mb >= 100)
            .GroupBy(x => { try { return Process.GetProcessById(x.pid).ProcessName; } catch { return "?"; } })
            // dwm also counts the windows of other programs it puts on screen, so its own number overstates it
            .Where(gr => gr.Key != "?" && !gr.Key.Equals("dwm", StringComparison.OrdinalIgnoreCase) && gr.Sum(x => x.mb) <= usedMB)
            .Select(gr => (name: gr.Key, mb: gr.Sum(x => x.mb)))
            .OrderByDescending(x => x.mb).Take(4).ToList();
        string who = perProcess.Count > 0
            ? Loc.T(" Most of it: ") + string.Join(", ", perProcess.Select(p => $"{p.name} {(p.mb >= 1024 ? Loc.F("{0} GB", $"{p.mb / 1024:F1}") : Loc.F("{0} MB", $"{p.mb:F0}"))}")) + "."
            : "";
        double total = hw.VramMB;
        string status = $"{usedMB / 1024:F1} GB of {total / 1024:F0} GB in use right now";
        bool tight = total <= 8500 ? usedMB >= 1200 : total <= 12500 ? usedMB >= 2000 : usedMB >= 3500;
        const string why = "Run this check with no game open. Video memory other programs hold (browser, Discord, wallpaper apps, Windows itself) is not available to a game. Games that run short of it move data in and out of the card, which stutters.";
        return tight
            ? new("Video memory in use before playing", status, Loc.T(why) + who + Loc.T(" Close what you don't need before starting a game."), CheckState.Consider)
            : new("Video memory in use before playing", status, Loc.T(why) + who, CheckState.Good);
    }
}
