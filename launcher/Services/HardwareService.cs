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
                    // GPU NVIDIA GeForce RTX 4090 | 32.0.16.2147 | 24138 MB
                    var m = Regex.Match(output, @"GPU\s+(.+?)\s*\|\s*([0-9.]+|unknown)\s*\|\s*(\d+)\s*MB");
                    if (m.Success)
                    {
                        info.GpuName = m.Groups[1].Value.Trim();
                        info.DriverVersion = m.Groups[2].Value.Trim();
                        ulong.TryParse(m.Groups[3].Value, out var vram);
                        info.VramMB = vram;
                    }
                }
            }
            catch { /* keep fallback */ }
        }

        return info;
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
