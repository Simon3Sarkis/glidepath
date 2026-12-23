using System.Diagnostics;
using System.IO;
using System.Text.Json;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

public record PrecompileProgress(int Done, int Total, int Built, int Failed, long ElapsedMs, string StatusLine);

public class PrecompileService
{
    private readonly AppPaths _paths;

    public PrecompileService(AppPaths paths)
    {
        _paths = paths;
    }

    public Dictionary<string, WarmRecord> LoadWarmRecords()
    {
        if (!File.Exists(_paths.WarmStatePath)) return new(StringComparer.OrdinalIgnoreCase);
        try
        {
            return JsonSerializer.Deserialize<Dictionary<string, WarmRecord>>(File.ReadAllText(_paths.WarmStatePath))
                ?? new(StringComparer.OrdinalIgnoreCase);
        }
        catch { return new(StringComparer.OrdinalIgnoreCase); }
    }

    public void SaveWarmRecords(Dictionary<string, WarmRecord> records)
    {
        var opts = new JsonSerializerOptions { WriteIndented = true };
        File.WriteAllText(_paths.WarmStatePath, JsonSerializer.Serialize(records, opts));
    }

    /// <summary>The preparer runs as a copy named like the game; one that was stopped can't delete that copy itself.</summary>
    public void CleanStage()
    {
        foreach (string dir in new[] { Path.Combine(_paths.AppDataDir, "warm"), Path.Combine(Path.GetTempPath(), "GlidepathWarm") })
            try { if (Directory.Exists(dir)) foreach (string f in Directory.GetFiles(dir, "*.exe")) File.Delete(f); }
            catch { }   // still running
    }

    public async Task<WarmRecord?> WarmGameAsync(
        GameEntry game,
        HardwareInfo hw,
        int threads,
        IProgress<PrecompileProgress> progress,
        CancellationToken ct)
    {
        if (!File.Exists(_paths.PrecompileExe))
            throw new FileNotFoundException($"Offline pre-compiler not found at {_paths.PrecompileExe}");

        string pipePath = Path.Combine(game.BinDir, "glidepath_pipelines.bin");
        if (!File.Exists(pipePath))
            throw new FileNotFoundException($"No glidepath_pipelines.bin recorded yet for {game.Name}.");

        string args = $"--stage-exe \"{game.ExeName}\" --pipelines \"{pipePath}\"";
        if (threads > 0) args += $" --threads {threads}";

        var psi = new ProcessStartInfo(_paths.PrecompileExe, args)
        {
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            UseShellExecute = false,
            CreateNoWindow = true
        };

        using var proc = Process.Start(psi) ?? throw new InvalidOperationException("Failed to start glidepath-precompile.exe");
        using var reg = ct.Register(() =>
        {
            try { if (!proc.HasExited) proc.Kill(true); } catch { }
        });

        int finalBuilt = 0, finalFailed = 0, finalTotal = 0; bool finished = false;
        long finalMs = 0;
        string driver = hw.DriverVersion, card = hw.GpuName;

        string? line;
        while ((line = await proc.StandardOutput.ReadLineAsync(ct)) != null)
        {
            if (string.IsNullOrWhiteSpace(line)) continue;
            var parts = line.Split(' ', StringSplitOptions.RemoveEmptyEntries);
            if (HardwareService.ParseGpuLine(line) is { } gpu) { card = gpu.Name; driver = gpu.Driver; }   // the driver that is really there now
            else if (parts.Length >= 5 && parts[0] == "LOADED")
            {
                int.TryParse(parts[1], out finalTotal);
                progress.Report(new PrecompileProgress(0, finalTotal, 0, 0, 0,
                    $"Loaded {finalTotal:N0} shaders ({parts[4]} MB). Preparing them for {game.Name}..."));
            }
            else if (parts.Length >= 6 && parts[0] == "PROGRESS")
            {
                int.TryParse(parts[1], out int done);
                int.TryParse(parts[2], out int tot);
                int.TryParse(parts[3], out int built);
                int.TryParse(parts[4], out int fail);
                long.TryParse(parts[5], out long ms);
                double rate = ms > 100 ? (done * 1000.0 / ms) : 0;
                progress.Report(new PrecompileProgress(done, tot, built, fail, ms,
                    $"Preparing {done:N0} of {tot:N0} shaders · {rate:F0} per second"));
            }
            else if (parts.Length >= 5 && parts[0] == "DONE")
            {
                finished = true;
                int.TryParse(parts[1], out finalBuilt);
                int.TryParse(parts[2], out finalFailed);
                int.TryParse(parts[3], out finalTotal);
                long.TryParse(parts[4], out finalMs);
                progress.Report(new PrecompileProgress(finalTotal, finalTotal, finalBuilt, finalFailed, finalMs,
                    $"Done: {finalBuilt:N0} shaders prepared in {finalMs / 1000.0:F0} s ({finalFailed:N0} skipped)"));
            }
        }

        await proc.WaitForExitAsync(ct);
        // it goes by what was built: a driver that crashes while the program closes doesn't undo a finished run
        if (!finished || finalBuilt + finalFailed < finalTotal)
        {
            string err = (await proc.StandardError.ReadToEndAsync()).Trim();
            // stopped halfway (the graphics driver was reset, or memory ran out): what was built stays in the driver's cache, but it isn't ready
            if (finalBuilt > 0) throw new Exception(Loc.F("it stopped after {0} of {1} shaders", $"{finalBuilt:N0}", $"{finalTotal:N0}"));
            throw new Exception(err.Length == 0 ? Loc.F("the shader preparer ended with code {0}", proc.ExitCode) : err);
        }

        return new WarmRecord
        {
            DriverVersion = driver,
            GpuName = card,
            PipelinesBuilt = finalBuilt,
            PipelinesTotal = finalTotal,
            PipelinesFileSize = new FileInfo(pipePath).Length,
            WarmedAtUtc = DateTime.UtcNow
        };
    }
}
