using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Net.Http;
using System.Net.Http.Headers;
using System.Reflection;
using System.Text.Json;

namespace GlidepathManager.Services;

public record ReleaseInfo(string Version, string Title, string Notes, string PageUrl, string ZipUrl, long ZipSize, string Sha256 = "");

/// <summary>
/// Checks GitHub for a newer Glidepath release and installs it over this copy of the app:
/// download the zip, unpack it beside the app, move the running exe aside (Windows allows
/// renaming a running exe), copy the new files in, start the new app and close this one.
/// </summary>
public class UpdateService
{
    public const string Repo = "Simon3Sarkis/glidepath";
    public static string ReleasesPage => $"https://github.com/{Repo}/releases/latest";

    private static readonly HttpClient Http = CreateClient();
    private readonly AppPaths _paths;

    public UpdateService(AppPaths paths) => _paths = paths;

    static HttpClient CreateClient()
    {
        var c = new HttpClient { Timeout = TimeSpan.FromMinutes(10) };
        c.DefaultRequestHeaders.UserAgent.Add(new ProductInfoHeaderValue("GlidepathManager", CurrentVersion));
        c.DefaultRequestHeaders.Accept.Add(new MediaTypeWithQualityHeaderValue("application/vnd.github+json"));
        return c;
    }

    public static string CurrentVersion
    {
        get
        {
            var v = Assembly.GetExecutingAssembly().GetName().Version;
            return v == null ? "0.0.0" : $"{v.Major}.{v.Minor}.{v.Build}";
        }
    }

    /// <summary>The app folder holds the whole package (profiles beside the exe), so it can update itself.</summary>
    public bool CanSelfUpdate =>
        string.Equals(Path.GetFullPath(_paths.RootDir).TrimEnd('\\'), Path.GetFullPath(AppContext.BaseDirectory).TrimEnd('\\'), StringComparison.OrdinalIgnoreCase)
        && Environment.ProcessPath != null;

    /// <summary>The newest release when it is newer than this app; null when up to date. Throws when offline.</summary>
    public async Task<ReleaseInfo?> CheckAsync()
    {
        using var resp = await Http.GetAsync($"https://api.github.com/repos/{Repo}/releases/latest");
        resp.EnsureSuccessStatusCode();
        using var doc = JsonDocument.Parse(await resp.Content.ReadAsStringAsync());
        var r = doc.RootElement;
        string tag = r.GetProperty("tag_name").GetString() ?? "";
        string version = tag.TrimStart('v', 'V');
        if (Models.GameEntry.VersionCompare(version, CurrentVersion) <= 0) return null;
        string zipUrl = "", sha = ""; long size = 0;
        foreach (var a in r.GetProperty("assets").EnumerateArray())
        {
            string name = a.GetProperty("name").GetString() ?? "";
            if (name.StartsWith("Glidepath-", StringComparison.OrdinalIgnoreCase) && name.EndsWith(".zip", StringComparison.OrdinalIgnoreCase))
            {
                zipUrl = a.GetProperty("browser_download_url").GetString() ?? "";
                size = a.GetProperty("size").GetInt64();
                // GitHub lists a SHA-256 for every file ("sha256:..."); older ones have none
                if (a.TryGetProperty("digest", out var d) && d.ValueKind == JsonValueKind.String && d.GetString() is string ds && ds.StartsWith("sha256:", StringComparison.OrdinalIgnoreCase))
                    sha = ds["sha256:".Length..];
                break;
            }
        }
        return new ReleaseInfo(version, r.GetProperty("name").GetString() ?? tag, r.GetProperty("body").GetString() ?? "",
                               r.GetProperty("html_url").GetString() ?? ReleasesPage, zipUrl, size, sha);
    }

    /// <summary>Downloads and installs the release, then starts the new app. The caller closes this one.</summary>
    public async Task InstallAsync(ReleaseInfo release, IProgress<(double pct, string text)> progress, CancellationToken ct)
    {
        if (string.IsNullOrEmpty(release.ZipUrl)) throw new InvalidOperationException("The release has no Glidepath zip to download.");
        var uri = new Uri(release.ZipUrl);
        if (uri.Scheme != "https" || !(uri.Host == "github.com" || uri.Host.EndsWith(".github.com") || uri.Host.EndsWith(".githubusercontent.com")))
            throw new InvalidOperationException("The download isn't on GitHub, so it wasn't used.");

        string appDir = AppContext.BaseDirectory.TrimEnd('\\');
        string work = Path.Combine(_paths.AppDataDir, "update");
        if (Directory.Exists(work)) Directory.Delete(work, true);
        Directory.CreateDirectory(work);
        string zip = Path.Combine(work, $"Glidepath-{release.Version}.zip");

        // 1. download
        using (var resp = await Http.GetAsync(uri, HttpCompletionOption.ResponseHeadersRead, ct))
        {
            resp.EnsureSuccessStatusCode();
            long total = resp.Content.Headers.ContentLength ?? release.ZipSize;
            await using var src = await resp.Content.ReadAsStreamAsync(ct);
            await using var dst = File.Create(zip);
            var buf = new byte[1 << 16];
            long got = 0; int n;
            while ((n = await src.ReadAsync(buf, ct)) > 0)
            {
                await dst.WriteAsync(buf.AsMemory(0, n), ct);
                got += n;
                if (total > 0) progress.Report((got * 90.0 / total, $"Downloading… {got / 1048576.0:F0} of {total / 1048576.0:F0} MB"));
            }
        }

        if (release.Sha256.Length > 0)
        {
            await using var fs = File.OpenRead(zip);
            string got = Convert.ToHexString(await System.Security.Cryptography.SHA256.HashDataAsync(fs, ct));
            if (!got.Equals(release.Sha256, StringComparison.OrdinalIgnoreCase))
                throw new InvalidOperationException("The download arrived damaged (it isn't the file GitHub lists), so nothing was changed. Try again.");
        }

        // 2. unpack and check it is a Glidepath package
        progress.Report((92, "Unpacking…"));
        string unpack = Path.Combine(work, "files");
        await Task.Run(() => ZipFile.ExtractToDirectory(zip, unpack), ct);
        string pkg = Directory.GetFiles(unpack, "GlidepathManager.exe", SearchOption.AllDirectories)
                              .Select(Path.GetDirectoryName).FirstOrDefault(d => File.Exists(Path.Combine(d!, "profiles", "registry.json")))
                     ?? throw new InvalidOperationException("The download doesn't look like a Glidepath package.");

        // 3. check we may write here
        string probe = Path.Combine(appDir, ".write-test");
        try { File.WriteAllText(probe, ""); File.Delete(probe); }
        catch (UnauthorizedAccessException)
        {
            throw new UnauthorizedAccessException($"Windows doesn't allow changing files in {appDir}. Move the Glidepath folder somewhere you own (for example Documents), or download the update yourself.");
        }

        // 4. swap files: running exe moved aside first, then everything copied over
        progress.Report((95, "Installing…"));
        string exe = Environment.ProcessPath!;
        string old = exe + ".old";
        if (File.Exists(old)) File.Delete(old);
        File.Move(exe, old);
        // every file that gets overwritten is kept first, so a failure halfway puts ALL of them back, not just the exe
        string keep = Path.Combine(work, "before");
        var replaced = new List<(string Target, string Kept)>();
        var added = new List<string>();
        try
        {
            await Task.Run(() =>
            {
                foreach (string file in Directory.GetFiles(pkg, "*", SearchOption.AllDirectories))
                {
                    string rel = Path.GetRelativePath(pkg, file);
                    string target = Path.Combine(appDir, rel);
                    Directory.CreateDirectory(Path.GetDirectoryName(target)!);
                    if (File.Exists(target))
                    {
                        string kept = Path.Combine(keep, rel);
                        Directory.CreateDirectory(Path.GetDirectoryName(kept)!);
                        // one an antivirus has blocked can't be copied, only written over
                        try { File.Copy(target, kept, true); replaced.Add((target, kept)); }
                        catch (Exception ex) when (AntivirusService.Blocked(ex)) { }
                    }
                    else added.Add(target);
                    File.Copy(file, target, true);
                }
            });
        }
        catch
        {
            foreach (var (target, kept) in replaced) try { File.Copy(kept, target, true); } catch { }
            foreach (string a in added) try { File.Delete(a); } catch { }
            if (File.Exists(old)) { try { if (File.Exists(exe)) File.Delete(exe); File.Move(old, exe); } catch { } }   // put the old app back
            throw;
        }

        progress.Report((100, "Restarting…"));
        Process.Start(new ProcessStartInfo(exe, $"--updated-from {CurrentVersion}") { UseShellExecute = false, WorkingDirectory = appDir });
        try { Directory.Delete(work, true); } catch { }
    }

    /// <summary>
    /// Removes what an update leaves behind: the old exe (it was still running then), and the DLL for the games, which lay beside
    /// the app up to 0.8.0. It is in the folder "dll" now: 0.8.0 copies every file it is about to replace, and Windows Defender
    /// lets nobody copy 0.8.0's DLL any more, so an update that brings a file of that name would stop there.
    /// </summary>
    public static void CleanUpOldFiles()
    {
        if (File.Exists(Path.Combine(AppContext.BaseDirectory, "dll", "glidepath.dll")))
            try { File.Delete(Path.Combine(AppContext.BaseDirectory, "glidepath.dll")); } catch { }
        if (Environment.ProcessPath is not string exe) return;
        string old = exe + ".old";
        for (int i = 0; i < 10 && File.Exists(old); i++)
        {
            try { File.Delete(old); } catch { Thread.Sleep(300); }
        }
    }
}
