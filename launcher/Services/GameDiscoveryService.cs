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
    /// <summary>The DLL that is copied into games. Looked for each time: an antivirus may take it away, or give it back, while the app runs.</summary>
    public string CoreDll => _coreDll ?? FirstExisting(Path.Combine(AppContext.BaseDirectory, "dll", "glidepath.dll"), Path.Combine(DistDir, "winmm.dll"), Path.Combine(AppContext.BaseDirectory, "winmm.dll"));
    public string AppDataDir { get; }
    public string CustomGamesPath { get; }
    public string WarmStatePath { get; }
    public string GameMemoryPath { get; }
    public string SettingsPath { get; }
    public string CoversDir { get; }

    readonly string? _coreDll;

    /// <summary>The tests bring a data folder of their own, and a small text file in place of the DLL: hundreds of copies of the
    /// real one, some of them changed, would go to Microsoft as samples and could turn Windows Defender against it.</summary>
    public AppPaths(string? appData = null, string? coreDll = null)
    {
        _coreDll = coreDll;
        RootDir = FindRootDir();
        ProfilesDir = Path.Combine(RootDir, "profiles");
        DistDir = Path.Combine(RootDir, "dist");
        PrecompileExe = FirstExisting(Path.Combine(AppContext.BaseDirectory, "glidepath-precompile.exe"), Path.Combine(DistDir, "glidepath-precompile.exe"));

        AppDataDir = appData ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GlidepathManager");
        Directory.CreateDirectory(AppDataDir);
        CustomGamesPath = Path.Combine(AppDataDir, "custom_games.json");
        WarmStatePath = Path.Combine(AppDataDir, "warm_state.json");
        GameMemoryPath = Path.Combine(AppDataDir, "games.json");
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

    private readonly GameMemory _memory;

    public GameDiscoveryService(AppPaths paths) { _paths = paths; _memory = new GameMemory(paths); }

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

        var oursList = AllProxyDlls
            .Select(name => (name, path: Path.Combine(g.BinDir, name)))
            .Where(x => File.Exists(x.path) && IniService.IsGlidepathDll(x.path))
            .ToList();
        bool proxyOurs = oursList.Any(x => x.name.Equals(g.ProxyDll, StringComparison.OrdinalIgnoreCase));
        g.IsInstalled = oursList.Count > 0 && File.Exists(iniPath);
        // Its DLL is gone, or there but blocked: beside a glidepath.ini that is its own. The antivirus takes it away in a moment, and
        // then nothing shows any more that it was here when the game was never started, so that is remembered.
        bool blocked = oursList.Count == 0 && File.Exists(iniPath) && AntivirusService.IsBlocked(proxyPath);
        if (blocked) _memory.SetInstalled(g.BinDir, true);
        g.DllRemoved = blocked || (oursList.Count == 0 && _memory.WasHere(g.BinDir) && !File.Exists(proxyPath));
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
        g.IsLocked = (oursList.Count > 0 || g.DllRemoved) && VersionKeepService.IsLocked(g);   // also without its glidepath.ini: the DLL is what's locked
        g.PreviousVersion = g.IsInstalled ? VersionKeepService.Previous(g)?.Version : null;

        warmRecords.TryGetValue(g.Id, out var warm);
        ShaderStateService.Refresh(g, hw, warm, _memory);

        g.Conflicts.Clear();
        if (oursList.Count > 1)
            g.Conflicts.Add($"Glidepath is installed more than once ({string.Join(", ", oursList.Select(x => x.name))}). Click Update or remove the extra one.");
        else if (File.Exists(proxyPath) && !proxyOurs && !blocked)
            g.Conflicts.Add($"Another mod already uses {g.ProxyDll} in this folder, so Glidepath can't be installed under that name.");
        if (g.IsInstalled && File.Exists(Path.Combine(g.BinDir, "d3d12.dll")) && SetupService.Value(IniService.Read(iniPath), "Advanced:LoadD3D12Early") != "0")
            g.Conflicts.Add("Another DirectX 12 mod (d3d12.dll, such as OptiScaler) is in this folder. Keep 'Load DirectX 12 early' off.");
        string dxgiPath = Path.Combine(g.BinDir, "dxgi.dll");
        if (File.Exists(dxgiPath) && !IniService.IsGlidepathDll(dxgiPath) && !(blocked && g.ProxyDll.Equals("dxgi.dll", StringComparison.OrdinalIgnoreCase)))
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
