using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using GlidepathManager.Models;
using Microsoft.Win32;

namespace GlidepathManager.Services;

public static class HardwareService
{
    private const int RelationCache = 2;

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool GetLogicalProcessorInformationEx(int relationshipType, IntPtr buffer, ref uint returnLength);

    public static async Task<HardwareInfo> DetectAsync(string precompileExePath)
    {
        var info = new HardwareInfo
        {
            LogicalProcessors = Environment.ProcessorCount,
            CpuName = ReadCpuName()
        };

        DetectL3Topology(info);
        info.RamMB = TotalRamMB();

        if (File.Exists(precompileExePath))
        {
            try
            {
                var psi = new ProcessStartInfo(precompileExePath, "--gpu-info")
                {
                    RedirectStandardOutput = true,
                    UseShellExecute = false,
                    CreateNoWindow = true
                };
                using var proc = Process.Start(psi);
                if (proc != null)
                {
                    // a driver that doesn't answer must not keep the app waiting at its start
                    using var stop = new CancellationTokenSource(TimeSpan.FromSeconds(10));
                    string output;
                    try
                    {
                        output = await proc.StandardOutput.ReadToEndAsync(stop.Token);
                        await proc.WaitForExitAsync(stop.Token);
                    }
                    catch (OperationCanceledException) { try { proc.Kill(); } catch { } throw; }
                    if (ParseGpuLine(output) is { } gpu) { info.GpuName = gpu.Name; info.DriverVersion = gpu.Driver; info.VramMB = gpu.VramMB; }
                }
            }
            catch { /* keep fallback */ }
        }
        if (info.VramMB == 0) FromRegistry(info);   // the preparer is missing (an antivirus?) or gave no answer
        return info;
    }

    /// <summary>The graphics card as Windows lists it (Device Manager): name, driver version and memory of the biggest one.</summary>
    static void FromRegistry(HardwareInfo info)
    {
        try
        {
            using var cls = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}");
            if (cls == null) return;
            var present = PresentCards();   // Windows keeps the entry of a card that was taken out
            foreach (string sub in cls.GetSubKeyNames().Where(n => n.Length == 4 && n.All(char.IsDigit)))
            {
                using var k = cls.OpenSubKey(sub);
                if (k?.GetValue("HardwareInformation.qwMemorySize") is not long bytes || (ulong)bytes >> 20 <= info.VramMB) continue;
                string name = k.GetValue("DriverDesc") as string ?? "";
                if (present.Count > 0 && name.Length > 0 && !present.Contains(name)) continue;
                info.VramMB = (ulong)bytes >> 20;
                if (name.Length > 0) info.GpuName = name;
                if (k.GetValue("DriverVersion") is string ver && ver.Length > 0) info.DriverVersion = ver;
            }
        }
        catch { }
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct DISPLAY_DEVICE
    {
        public int cb;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string DeviceName;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DeviceString;
        public int StateFlags;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DeviceID;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DeviceKey;
    }
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern bool EnumDisplayDevicesW(string? device, uint index, ref DISPLAY_DEVICE d, uint flags);

    /// <summary>The names of the graphics cards that are in the PC now; empty = not known.</summary>
    static HashSet<string> PresentCards()
    {
        var names = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        for (uint i = 0; i < 64; i++)
        {
            var d = new DISPLAY_DEVICE { cb = Marshal.SizeOf<DISPLAY_DEVICE>() };
            if (!EnumDisplayDevicesW(null, i, ref d, 0)) break;
            if (d.DeviceString.Length > 0) names.Add(d.DeviceString);
        }
        return names;
    }

    /// <summary>The line glidepath-precompile.exe starts with: GPU NVIDIA GeForce RTX 4090 | 32.0.16.2147 | 24138 MB</summary>
    public static (string Name, string Driver, ulong VramMB)? ParseGpuLine(string text)
    {
        var m = Regex.Match(text, @"^GPU\s+(.+?)\s*\|\s*([0-9.]+|unknown)\s*\|\s*(\d+)\s*MB", RegexOptions.Multiline);
        return m.Success && ulong.TryParse(m.Groups[3].Value, out var vram) ? (m.Groups[1].Value.Trim(), m.Groups[2].Value.Trim(), vram) : null;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct MEMORYSTATUSEX
    {
        public uint dwLength, dwMemoryLoad;
        public ulong ullTotalPhys, ullAvailPhys, ullTotalPageFile, ullAvailPageFile, ullTotalVirtual, ullAvailVirtual, ullAvailExtendedVirtual;
    }
    [DllImport("kernel32.dll")] private static extern bool GlobalMemoryStatusEx(ref MEMORYSTATUSEX m);

    public static ulong TotalRamMB()
    {
        var m = new MEMORYSTATUSEX { dwLength = (uint)Marshal.SizeOf<MEMORYSTATUSEX>() };
        return GlobalMemoryStatusEx(ref m) ? (m.ullTotalPhys >> 20) : 0;
    }

    private static string ReadCpuName()
    {
        try
        {
            using var key = Registry.LocalMachine.OpenSubKey(@"HARDWARE\DESCRIPTION\System\CentralProcessor\0");
            return (key?.GetValue("ProcessorNameString") as string)?.Trim() ?? "Unknown CPU";
        }
        catch { return "Unknown CPU"; }
    }

    private static void DetectL3Topology(HardwareInfo info)
    {
        try
        {
            uint len = 0;
            GetLogicalProcessorInformationEx(RelationCache, IntPtr.Zero, ref len);
            if (len == 0) return;

            IntPtr buf = Marshal.AllocHGlobal((int)len);
            try
            {
                if (!GetLogicalProcessorInformationEx(RelationCache, buf, ref len)) return;
                uint off = 0;
                uint big = 0, small = uint.MaxValue;
                int l3Count = 0;
                while (off + 32 <= len)
                {
                    int rel = Marshal.ReadInt32(buf, (int)off);
                    uint size = (uint)Marshal.ReadInt32(buf, (int)off + 4);
                    if (size < 8) break;
                    if (rel == RelationCache)
                    {
                        // CACHE_RELATIONSHIP starts at offset 8: Level(byte 0), Associativity(byte 1), LineSize(ushort 2), CacheSize(uint 4)
                        byte level = Marshal.ReadByte(buf, (int)off + 8);
                        uint cacheSize = (uint)Marshal.ReadInt32(buf, (int)off + 12);
                        if (level == 3)
                        {
                            l3Count++;
                            if (cacheSize > big) big = cacheSize;
                            if (cacheSize < small) small = cacheSize;
                        }
                    }
                    off += size;
                }

                if (l3Count >= 2 && big > small)
                {
                    info.IsDualCcdX3D = true;
                    info.BigL3MB = big >> 20;
                    info.SmallL3MB = small >> 20;
                }
            }
            finally
            {
                Marshal.FreeHGlobal(buf);
            }
        }
        catch { /* ignore */ }
    }
}
