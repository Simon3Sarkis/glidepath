using System.IO;
using System.Text.Json;
using System.Text.RegularExpressions;
using GlidepathManager.Models;
using Microsoft.Win32;

namespace GlidepathManager.Services;

public class AppPaths
{
    public string RootDir { get; }
    public string ProfilesDir { get; }
    public string DistDir { get; }
    public string PrecompileExe { get; }
    public string CoreDll { get; }
    public string AppDataDir { get; }
    public string CustomGamesPath { get; }
    public string WarmStatePath { get; }
    public string SettingsPath { get; }
    public string CoversDir { get; }

    public AppPaths()
    {
        RootDir = FindRootDir();
        ProfilesDir = Path.Combine(RootDir, "profiles");
        DistDir = Path.Combine(RootDir, "dist");
        PrecompileExe = FirstExisting(Path.Combine(AppContext.BaseDirectory, "glidepath-precompile.exe"), Path.Combine(DistDir, "glidepath-precompile.exe"));
        CoreDll = FirstExisting(Path.Combine(DistDir, "winmm.dll"), Path.Combine(AppContext.BaseDirectory, "glidepath.dll"), Path.Combine(AppContext.BaseDirectory, "winmm.dll"));

        AppDataDir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GlidepathManager");
        Directory.CreateDirectory(AppDataDir);
        CustomGamesPath = Path.Combine(AppDataDir, "custom_games.json");
        WarmStatePath = Path.Combine(AppDataDir, "warm_state.json");
        SettingsPath = Path.Combine(AppDataDir, "settings.json");
        CoversDir = Path.Combine(AppDataDir, "covers");
        Directory.CreateDirectory(CoversDir);
    }

    static string FirstExisting(params string[] paths) => paths.FirstOrDefault(File.Exists) ?? paths[0];

    private static string FindRootDir()
    {
        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        for (int i = 0; i < 6 && dir != null; i++)
        {
            if (File.Exists(Path.Combine(dir.FullName, "profiles", "registry.json")))
                return dir.FullName;
            dir = dir.Parent;
        }
        return AppContext.BaseDirectory;
    }
}

public class GameDiscoveryService
{
    private readonly AppPaths _paths;
    private Dictionary<string, int>? _steamInstallDirs;   // steamapps\common\<installdir> (full path) -> appid

    public GameDiscoveryService(AppPaths paths) => _paths = paths;

    public RegistryRoot LoadRegistry()
    {
        string regPath = Path.Combine(_paths.ProfilesDir, "registry.json");
        if (!File.Exists(regPath)) return new RegistryRoot();
        return JsonSerializer.Deserialize<RegistryRoot>(File.ReadAllText(regPath)) ?? new RegistryRoot();
    }

    public List<CustomGameRecord> LoadCustomGames()
    {
        if (!File.Exists(_paths.CustomGamesPath)) return new();
        try { return JsonSerializer.Deserialize<List<CustomGameRecord>>(File.ReadAllText(_paths.CustomGamesPath)) ?? new(); }
        catch { return new(); }
    }

    public void SaveCustomGames(List<CustomGameRecord> games) =>
        File.WriteAllText(_paths.CustomGamesPath, JsonSerializer.Serialize(games, new JsonSerializerOptions { WriteIndented = true }));

    public List<GameEntry> DiscoverGames(RegistryRoot registry, HardwareInfo hw, Dictionary<string, WarmRecord> warmRecords, IEnumerable<string> extraRoots,
                                        IProgress<string>? progress = null)
    {
        var scan = new ScanService(_paths);
        var customs = LoadCustomGames().Where(c => !string.IsNullOrWhiteSpace(c.ExePath) && File.Exists(c.ExePath))
                                       .Select(c => (c, facts: scan.Inspect(c.ExePath))).ToList();
        var scanned = scan.Scan(extraRoots, progress);
        _steamInstallDirs = null;
        var roots = GetGameSearchRoots(extraRoots);
        var results = new List<GameEntry>();

        foreach (var spec in registry.Games)
        {
            string? binDir = LocateGameBinDir(spec, roots);
            if (binDir == null) continue;
            var entry = new GameEntry
            {
                Id = spec.Id,
                Name = spec.Name,
                Engine = spec.Engine,
                ExeName = spec.ExeName,
                BinDir = binDir,
                ProxyDll = spec.ProxyDll,
                Spec = spec,
                LatestVersion = registry.Version,
                SteamAppId = spec.SteamAppId ?? FindSteamAppId(binDir),
                HasRecipesAvailable = !string.IsNullOrEmpty(spec.RecipesFile) && File.Exists(Path.Combine(_paths.ProfilesDir, spec.RecipesFile)),
                Api = "D3D12",
            };
            RefreshGameStatus(entry, hw, warmRecords);
            results.Add(entry);
        }

        foreach (var (custom, facts) in customs)
        {
            string binDir = Path.GetDirectoryName(custom.ExePath) ?? "";
            if (results.Any(r => string.Equals(r.BinDir, binDir, StringComparison.OrdinalIgnoreCase))) continue;
            var entry = new GameEntry
            {
                Id = custom.Id,
                Name = custom.Name,
                Engine = custom.Engine,
                IsCustom = true,
                ExeName = Path.GetFileName(custom.ExePath),
                BinDir = binDir,
                ProxyDll = custom.ProxyDll,
                LatestVersion = registry.Version,
                SteamAppId = FindSteamAppId(binDir),
            };
            if (facts != null)
            {
                entry.Api = facts.Api;
                entry.AntiCheat = facts.AntiCheat;
                entry.ProxyImported = facts.ProxyImported;
                // the name this game really loads, unless Glidepath already sits there under the saved one
                string saved = Path.Combine(binDir, custom.ProxyDll);
                if (facts.ProxyImported && !(File.Exists(saved) && IniService.IsGlidepathDll(saved))) entry.ProxyDll = facts.ProxyDll;
            }
            RefreshGameStatus(entry, hw, warmRecords);
            results.Add(entry);
        }

        // everything else the stores and game folders list
        foreach (var s in scanned)
        {
            string exeDir = Path.GetDirectoryName(s.ExePath) ?? "";
            var known = results.FirstOrDefault(r =>
                string.Equals(r.BinDir, exeDir, StringComparison.OrdinalIgnoreCase) ||
                r.BinDir.StartsWith(s.InstallDir + "\\", StringComparison.OrdinalIgnoreCase));
            if (known != null)
            {
                if (known.Store.Length == 0) known.Store = s.Store;
                known.AntiCheat = s.AntiCheat;
                known.SteamAppId ??= s.SteamAppId;
                if (known.Api == "Unknown") known.Api = s.Api;
                continue;
            }
            var entry = new GameEntry
            {
                Id = s.Id,
                Name = s.Name,
                Engine = s.Engine,
                IsScanned = true,
                Store = s.Store,
                Api = s.Api,
                AntiCheat = s.AntiCheat,
                ProxyImported = s.ProxyImported,
                ExeName = Path.GetFileName(s.ExePath),
                BinDir = exeDir,
                ProxyDll = s.ProxyDll,
                LatestVersion = registry.Version,
                SteamAppId = s.SteamAppId,
            };
            RefreshGameStatus(entry, hw, warmRecords);
            results.Add(entry);
        }

        return results.OrderBy(g => g.Name, StringComparer.CurrentCultureIgnoreCase).ToList();
    }

    static readonly string[] AllProxyDlls = { "winmm.dll", "version.dll", "dinput8.dll", "dxgi.dll" };

    public void RefreshGameStatus(GameEntry g, HardwareInfo hw, Dictionary<string, WarmRecord> warmRecords)
    {
        string proxyPath = Path.Combine(g.BinDir, g.ProxyDll);
        string iniPath = Path.Combine(g.BinDir, "glidepath.ini");
        string logPath = Path.Combine(g.BinDir, "glidepath.log");
        string pipePath = Path.Combine(g.BinDir, "glidepath_pipelines.bin");

        var oursList = AllProxyDlls
            .Select(name => (name, path: Path.Combine(g.BinDir, name)))
            .Where(x => File.Exists(x.path) && IniService.IsGlidepathDll(x.path))
            .ToList();
        bool proxyOurs = oursList.Any(x => x.name.Equals(g.ProxyDll, StringComparison.OrdinalIgnoreCase));
        g.IsInstalled = oursList.Count > 0 && File.Exists(iniPath);
        g.HasRecipesInstalled = File.Exists(Path.Combine(g.BinDir, "glidepath_recipes.bin"));

        string version = "";
        if (g.IsInstalled)
        {
            string dll = proxyOurs ? proxyPath : oursList[0].path;
            // The log's first line names the version that last ran - right unless the DLL was replaced since.
            if (File.Exists(logPath) && File.GetLastWriteTimeUtc(logPath) >= File.GetLastWriteTimeUtc(dll))
            {
                try
                {
                    using var sr = new StreamReader(new FileStream(logPath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite));
                    var m = Regex.Match(sr.ReadLine() ?? "", @"Glidepath v([0-9]+\.[0-9]+\.[0-9]+)");
                    if (m.Success) version = m.Groups[1].Value;
                }
                catch { }
            }
            if (version.Length == 0) version = DetectDllVersion(dll);
        }
        g.InstalledVersion = version;
        g.IsLocked = g.IsInstalled && VersionKeepService.IsLocked(g);
        g.PreviousVersion = g.IsInstalled ? VersionKeepService.Previous(g)?.Version : null;

        if (File.Exists(pipePath))
        {
            var fi = new FileInfo(pipePath);
            g.HasPipelinesFile = fi.Length >= 16;
            g.PipelinesBytes = fi.Length;
        }
        else { g.HasPipelinesFile = false; g.PipelinesBytes = 0; }

        warmRecords.TryGetValue(g.Id, out var warm);
        g.LastWarm = warm;
        if (!g.HasPipelinesFile) { g.CacheDetail = "Play the game once with Glidepath installed to record its shaders."; g.NeedsRebake = false; }
        else if (warm == null) { g.CacheDetail = "Recorded shaders haven't been prepared for your graphics driver yet."; g.NeedsRebake = true; }
        else if (hw.DriverVersion != "unknown" && !string.Equals(warm.DriverVersion, hw.DriverVersion, StringComparison.OrdinalIgnoreCase))
        { g.CacheDetail = $"Your graphics driver changed ({warm.DriverVersion} → {hw.DriverVersion}). Prepare the shaders again."; g.NeedsRebake = true; }
        else if (warm.GpuName.Length > 0 && !hw.GpuName.StartsWith("Unknown", StringComparison.OrdinalIgnoreCase) && hw.GpuName.Length > 0 &&
                 !string.Equals(warm.GpuName, hw.GpuName, StringComparison.OrdinalIgnoreCase))
        { g.CacheDetail = $"Your graphics card changed ({warm.GpuName} → {hw.GpuName}). Prepare the shaders again."; g.NeedsRebake = true; }
        else if (Math.Abs(warm.PipelinesFileSize - g.PipelinesBytes) > 4096)
        { g.CacheDetail = "New shaders were recorded since they were last prepared."; g.NeedsRebake = true; }
        else { g.CacheDetail = $"Prepared for driver {warm.DriverVersion} on {warm.WarmedAtUtc.ToLocalTime():d MMM yyyy}."; g.NeedsRebake = false; }

        g.Conflicts.Clear();
        if (oursList.Count > 1)
            g.Conflicts.Add($"Glidepath is installed more than once ({string.Join(", ", oursList.Select(x => x.name))}). Click Update or remove the extra one.");
        else if (File.Exists(proxyPath) && !proxyOurs)
            g.Conflicts.Add($"Another mod already uses {g.ProxyDll} in this folder, so Glidepath can't be installed under that name.");
        if (File.Exists(Path.Combine(g.BinDir, "d3d12.dll")))
            g.Conflicts.Add("Another DirectX 12 mod (d3d12.dll, such as OptiScaler) is in this folder. Keep 'Load DirectX 12 early' off.");
        string dxgiPath = Path.Combine(g.BinDir, "dxgi.dll");
        if (File.Exists(dxgiPath) && !IniService.IsGlidepathDll(dxgiPath))
            g.Conflicts.Add("A dxgi.dll mod (such as ReShade or Special K) is in this folder. It usually works alongside Glidepath.");
    }

    public static string DetectDllVersion(string dllPath)
    {
        try
        {
            string ascii = System.Text.Encoding.ASCII.GetString(File.ReadAllBytes(dllPath));
            var m = Regex.Match(ascii, @"Glidepath v([0-9]+\.[0-9]+\.[0-9]+)");
            if (m.Success) return m.Groups[1].Value;
            m = Regex.Match(ascii, @"\b0\.[0-9]+\.[0-9]+\b");
            return m.Success ? m.Value : "";
        }
        catch { return ""; }
    }

    /// <summary>The Steam app id of the game in this folder, from the library's appmanifest files.</summary>
    public int? FindSteamAppId(string binDir)
    {
        try
        {
            _steamInstallDirs ??= LoadSteamInstallDirs();
            var dir = new DirectoryInfo(binDir);
            while (dir != null)
            {
                if (_steamInstallDirs.TryGetValue(dir.FullName.TrimEnd('\\'), out int id)) return id;
                dir = dir.Parent;
            }
        }
        catch { }
        return null;
    }

    static Dictionary<string, int> LoadSteamInstallDirs()
    {
        var map = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);
        foreach (string steamapps in SteamAppsFolders())
        {
            try
            {
                foreach (string acf in Directory.GetFiles(steamapps, "appmanifest_*.acf"))
                {
                    string txt = File.ReadAllText(acf);
                    var id = Regex.Match(txt, @"""appid""\s+""(\d+)""");
                    var dir = Regex.Match(txt, @"""installdir""\s+""([^""]+)""");
                    if (id.Success && dir.Success)
                        map[Path.Combine(steamapps, "common", dir.Groups[1].Value)] = int.Parse(id.Groups[1].Value);
                }
            }
            catch { }
        }
        return map;
    }

    public static IEnumerable<string> SteamAppsFolders()
    {
        var found = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        try
        {
            string? steamPath = Registry.CurrentUser.OpenSubKey(@"Software\Valve\Steam")?.GetValue("SteamPath") as string;
            if (!string.IsNullOrEmpty(steamPath))
            {
                string root = steamPath.Replace('/', '\\');
                found.Add(Path.Combine(root, "steamapps"));
                string vdf = Path.Combine(root, "steamapps", "libraryfolders.vdf");
                if (File.Exists(vdf))
                    foreach (Match m in Regex.Matches(File.ReadAllText(vdf), @"""path""\s+""([^""]+)"""))
                        found.Add(Path.Combine(m.Groups[1].Value.Replace(@"\\", @"\"), "steamapps"));
            }
        }
        catch { }
        foreach (var drv in SafeDrives())
        {
            string p = Path.Combine(drv, "SteamLibrary", "steamapps");
            if (Directory.Exists(p)) found.Add(p);
        }
        return found.Where(Directory.Exists);
    }

    public static IEnumerable<string> SafeDrives()
    {
        foreach (var d in DriveInfo.GetDrives())
        {
            bool ok;
            try { ok = d.DriveType == DriveType.Fixed && d.IsReady; } catch { ok = false; }
            if (ok) yield return d.RootDirectory.FullName;
        }
    }

    private static List<string> GetGameSearchRoots(IEnumerable<string> extraRoots)
    {
        var roots = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (string sa in SteamAppsFolders())
        {
            string common = Path.Combine(sa, "common");
            if (Directory.Exists(common)) roots.Add(common);
        }
        foreach (string r in SafeDrives())
            foreach (string sub in new[] { "Games", "Epic Games", "XboxGames", "GOG Games", @"Program Files\Epic Games", @"Program Files (x86)\GOG Galaxy\Games" })
            {
                string p = Path.Combine(r, sub);
                if (Directory.Exists(p)) roots.Add(p);
            }
        foreach (string extra in extraRoots)
            if (Directory.Exists(extra)) roots.Add(extra);
        return roots.ToList();
    }

    private static string? LocateGameBinDir(ProfileSpec spec, List<string> roots)
    {
        foreach (string root in roots)
            foreach (string hint in spec.FolderHints)
            {
                string gameDir = Path.Combine(root, hint);
                if (!Directory.Exists(gameDir)) continue;
                string binDir = string.IsNullOrEmpty(spec.RelativeBinDir) ? gameDir : Path.Combine(gameDir, spec.RelativeBinDir);
                if (File.Exists(Path.Combine(binDir, spec.ExeName))) return binDir;
                try
                {
                    foreach (string sub in Directory.GetDirectories(gameDir))   // X:\Games\Name\Name\...
                    {
                        string nested = string.IsNullOrEmpty(spec.RelativeBinDir) ? sub : Path.Combine(sub, spec.RelativeBinDir);
                        if (File.Exists(Path.Combine(nested, spec.ExeName))) return nested;
                    }
                }
                catch { }
            }
        return null;
    }
}
