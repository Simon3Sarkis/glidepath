using System.Collections.Concurrent;
using System.IO;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using Microsoft.Win32;

namespace GlidepathManager.Services;

/// <summary>A game found on this PC by a store's records or in a game folder.</summary>
public class ScannedGame
{
    public string Id { get; set; } = "";
    public string Store { get; set; } = "";
    public string Name { get; set; } = "";
    public string InstallDir { get; set; } = "";
    public string ExePath { get; set; } = "";
    public int? SteamAppId { get; set; }
    public string Engine { get; set; } = "Other";     // UE5 | UE4 | Unity | RE Engine | Other
    public string Api { get; set; } = "Unknown";      // D3D12 | D3D11or12 | D3D11 | Vulkan | D3D9 | OpenGL | Unknown
    public string AntiCheat { get; set; } = "";
    public string ProxyDll { get; set; } = "winmm.dll";
    public bool ProxyImported { get; set; }
}

/// <summary>What one exe told us; cached by path, size and date so later scans are instant.</summary>
public class ExeFacts
{
    /// <summary>Bumped when the detection rules change, so older cached answers are read again.</summary>
    public const int CurrentRules = 3;   // 3: Unreal games whose exe sits outside <Project>\Binaries\Win64 (Phantom Blade Zero)
    public int Rules { get; set; }
    public long Size { get; set; }
    public long Ticks { get; set; }
    public string Engine { get; set; } = "Other";
    public string Api { get; set; } = "Unknown";
    public List<string> Imports { get; set; } = new();
}

/// <summary>
/// Finds installed games the way store launchers record them (Steam, Epic, GOG, Ubisoft,
/// EA, Battle.net, Rockstar, Xbox) plus the user's game folders, then reads each game's
/// main exe for its engine, graphics API and the Windows DLLs it loads.
/// </summary>
public class ScanService
{
    private readonly AppPaths _paths;
    private readonly string _cachePath;
    private ConcurrentDictionary<string, ExeFacts> _cache = new(StringComparer.OrdinalIgnoreCase);

    public ScanService(AppPaths paths)
    {
        _paths = paths;
        _cachePath = Path.Combine(paths.AppDataDir, "scan_cache.json");
        try
        {
            if (File.Exists(_cachePath))
                _cache = new(JsonSerializer.Deserialize<Dictionary<string, ExeFacts>>(File.ReadAllText(_cachePath)) ?? new(),
                             StringComparer.OrdinalIgnoreCase);
        }
        catch { }
    }

    public List<ScannedGame> Scan(IEnumerable<string> extraFolders, IProgress<string>? progress = null)
    {
        progress?.Report("Reading store libraries…");
        var found = new List<(ScannedGame g, string? hintExe)>();
        found.AddRange(Steam());
        found.AddRange(Epic());
        found.AddRange(Gog());
        found.AddRange(Ubisoft());
        found.AddRange(UninstallEntries());
        found.AddRange(Xbox());
        found.AddRange(Folders(extraFolders));

        // one entry per install folder; store records come first and win
        var unique = new List<(ScannedGame g, string? hintExe)>();
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var f in found)
        {
            string dir = Norm(f.g.InstallDir);
            if (dir.Length == 0 || !Directory.Exists(dir)) continue;
            if (seen.Any(s => dir.StartsWith(s + "\\", StringComparison.OrdinalIgnoreCase) || s == dir)) continue;
            seen.Add(dir);
            f.g.InstallDir = dir;
            unique.Add(f);
        }

        var results = new ConcurrentBag<ScannedGame>();
        int done = 0;
        Parallel.ForEach(unique, new ParallelOptions { MaxDegreeOfParallelism = 4 }, f =>
        {
            try
            {
                string? exe = FindMainExe(f.g.InstallDir, f.hintExe);
                if (exe != null)
                {
                    f.g.ExePath = exe;
                    Classify(f.g);
                    results.Add(f.g);
                }
            }
            catch { }
            int n = Interlocked.Increment(ref done);
            progress?.Report($"Checking games… {n} of {unique.Count}");
        });

        // keep only exes this scan used, so removed games and old picks don't pile up
        var used = new HashSet<string>(results.Select(r => r.ExePath).Concat(_inspected.Keys), StringComparer.OrdinalIgnoreCase);
        foreach (string key in _cache.Keys.Where(k => !used.Contains(k)).ToList()) _cache.TryRemove(key, out _);
        try { File.WriteAllText(_cachePath, JsonSerializer.Serialize(_cache)); } catch { }
        return results.OrderBy(g => g.Name, StringComparer.CurrentCultureIgnoreCase).ToList();
    }

    /// <summary>Folder names as titles: "AlanWake2" → "Alan Wake 2", "dead_space" → "dead space".</summary>
    static string PrettyName(string folder)
    {
        string n = folder.Replace('_', ' ');
        if (!n.Contains(' '))
            n = Regex.Replace(n, @"(?<=[a-z])(?=[A-Z])|(?<=[A-Za-z])(?=\d)|(?<=\d)(?=[A-Za-z])", " ");
        return Regex.Replace(n, @"\s+", " ").Trim();
    }

    static string Norm(string p)
    {
        try { return Path.GetFullPath(p.Replace('/', '\\')).TrimEnd('\\'); } catch { return ""; }
    }

    // ------------------------------------------------------------------ stores

    static readonly Regex NotAGame = new(
        @"redistributable|steamworks common|proton|steam linux runtime|steamvr|soundtrack|dedicated server|\bsdk\b|directx|vc\+\+|\.net framework|ea app|battle\.net|rockstar games launcher|ubisoft connect|epic games launcher|galaxy|unreal engine|^ue_\d",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);
    static readonly HashSet<int> SteamTools = new() { 228980, 1070560, 1391110, 1628350, 1493710, 250820, 2180100, 1826330, 1161040, 1580130 };

    static IEnumerable<(ScannedGame, string?)> Steam()
    {
        foreach (string steamapps in GameDiscoveryService.SteamAppsFolders())
        {
            string[] acfs;
            try { acfs = Directory.GetFiles(steamapps, "appmanifest_*.acf"); } catch { continue; }
            foreach (string acf in acfs)
            {
                string txt;
                try { txt = File.ReadAllText(acf); } catch { continue; }
                var id = Regex.Match(txt, @"""appid""\s+""(\d+)""");
                var name = Regex.Match(txt, @"""name""\s+""([^""]+)""");
                var dir = Regex.Match(txt, @"""installdir""\s+""([^""]+)""");
                if (!id.Success || !dir.Success) continue;
                int appId = int.Parse(id.Groups[1].Value);
                string n = name.Success ? name.Groups[1].Value : dir.Groups[1].Value;
                if (SteamTools.Contains(appId) || NotAGame.IsMatch(n)) continue;
                yield return (new ScannedGame
                {
                    Id = $"steam-{appId}", Store = "Steam", Name = n, SteamAppId = appId,
                    InstallDir = Path.Combine(steamapps, "common", dir.Groups[1].Value),
                }, null);
            }
        }
    }

    static IEnumerable<(ScannedGame, string?)> Epic()
    {
        string dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData), @"Epic\EpicGamesLauncher\Data\Manifests");
        if (!Directory.Exists(dir)) yield break;
        foreach (string item in Directory.GetFiles(dir, "*.item"))
        {
            ScannedGame? g = null; string? hint = null;
            try
            {
                using var doc = JsonDocument.Parse(File.ReadAllText(item));
                var r = doc.RootElement;
                string S(string k) => r.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.String ? v.GetString() ?? "" : "";
                if (r.TryGetProperty("bIsIncompleteInstall", out var inc) && inc.ValueKind == JsonValueKind.True) continue;
                if (r.TryGetProperty("AppCategories", out var cats) && cats.ValueKind == JsonValueKind.Array &&
                    !cats.EnumerateArray().Any(c => c.GetString() == "games")) continue;
                string name = S("DisplayName"), loc = S("InstallLocation");
                if (name.Length == 0 || loc.Length == 0 || NotAGame.IsMatch(name)) continue;
                g = new ScannedGame { Id = "epic-" + (S("AppName") is { Length: > 0 } a ? a : name), Store = "Epic", Name = name, InstallDir = loc };
                string launch = S("LaunchExecutable");
                if (launch.Length > 0) hint = Path.Combine(loc, launch);
            }
            catch { }
            if (g != null) yield return (g, hint);
        }
    }

    static IEnumerable<(ScannedGame, string?)> Gog()
    {
        var list = new List<(ScannedGame, string?)>();
        try
        {
            using var key = Registry.LocalMachine.OpenSubKey(@"SOFTWARE\WOW6432Node\GOG.com\Games");
            if (key == null) return list;
            foreach (string id in key.GetSubKeyNames())
            {
                using var k = key.OpenSubKey(id);
                string name = k?.GetValue("gameName") as string ?? "", path = k?.GetValue("path") as string ?? "";
                string exe = k?.GetValue("exe") as string ?? "";
                if (name.Length == 0 || path.Length == 0) continue;
                list.Add((new ScannedGame { Id = "gog-" + id, Store = "GOG", Name = name, InstallDir = path },
                          exe.Length == 0 ? null : Path.IsPathRooted(exe) ? exe : Path.Combine(path, exe)));
            }
        }
        catch { }
        return list;
    }

    static IEnumerable<(ScannedGame, string?)> Ubisoft()
    {
        var list = new List<(ScannedGame, string?)>();
        try
        {
            using var key = Registry.LocalMachine.OpenSubKey(@"SOFTWARE\WOW6432Node\Ubisoft\Launcher\Installs");
            if (key == null) return list;
            foreach (string id in key.GetSubKeyNames())
            {
                using var k = key.OpenSubKey(id);
                string dir = (k?.GetValue("InstallDir") as string ?? "").Replace('/', '\\').TrimEnd('\\');
                if (dir.Length == 0) continue;
                list.Add((new ScannedGame { Id = "ubisoft-" + id, Store = "Ubisoft", Name = PrettyName(Path.GetFileName(dir)), InstallDir = dir }, null));
            }
        }
        catch { }
        return list;
    }

    /// <summary>EA app, Battle.net and Rockstar games, from Windows' list of installed programs.</summary>
    static IEnumerable<(ScannedGame, string?)> UninstallEntries()
    {
        var list = new List<(ScannedGame, string?)>();
        var roots = new[]
        {
            (Registry.LocalMachine, @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"),
            (Registry.LocalMachine, @"SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall"),
            (Registry.CurrentUser, @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"),
        };
        foreach (var (hive, path) in roots)
        {
            try
            {
                using var key = hive.OpenSubKey(path);
                if (key == null) continue;
                foreach (string sub in key.GetSubKeyNames())
                {
                    using var k = key.OpenSubKey(sub);
                    if (k == null) continue;
                    string name = k.GetValue("DisplayName") as string ?? "";
                    string loc = (k.GetValue("InstallLocation") as string ?? "").Trim('"');
                    string pub = k.GetValue("Publisher") as string ?? "";
                    string uninst = k.GetValue("UninstallString") as string ?? "";
                    if (name.Length == 0 || loc.Length == 0 || NotAGame.IsMatch(name)) continue;
                    string store =
                        uninst.Contains("EADesktop", StringComparison.OrdinalIgnoreCase) || uninst.Contains("EA Desktop", StringComparison.OrdinalIgnoreCase) ||
                        uninst.Contains("Origin", StringComparison.OrdinalIgnoreCase) || pub.Contains("Electronic Arts", StringComparison.OrdinalIgnoreCase) ? "EA"
                        : uninst.Contains("Battle.net", StringComparison.OrdinalIgnoreCase) || pub.Contains("Blizzard", StringComparison.OrdinalIgnoreCase) ? "Battle.net"
                        : pub.Contains("Rockstar", StringComparison.OrdinalIgnoreCase) || uninst.Contains("Rockstar", StringComparison.OrdinalIgnoreCase) ? "Rockstar"
                        : "";
                    if (store.Length == 0) continue;
                    list.Add((new ScannedGame { Id = $"{store.ToLowerInvariant().Replace(".", "")}-{Hash(loc)}", Store = store, Name = name, InstallDir = loc }, null));
                }
            }
            catch { }
        }
        return list;
    }

    static IEnumerable<(ScannedGame, string?)> Xbox()
    {
        foreach (string drive in GameDiscoveryService.SafeDrives())
        {
            string root = Path.Combine(drive, "XboxGames");
            string[] dirs;
            try { dirs = Directory.Exists(root) ? Directory.GetDirectories(root) : Array.Empty<string>(); } catch { continue; }
            foreach (string d in dirs)
            {
                string content = Path.Combine(d, "Content");
                yield return (new ScannedGame
                {
                    Id = "xbox-" + Hash(d), Store = "Xbox", Name = PrettyName(Path.GetFileName(d)),
                    InstallDir = Directory.Exists(content) ? content : d,
                }, null);
            }
        }
    }

    /// <summary>Every sub-folder of the usual game folders and the folders the user added.</summary>
    static IEnumerable<(ScannedGame, string?)> Folders(IEnumerable<string> extra)
    {
        var roots = new List<string>();
        foreach (string drive in GameDiscoveryService.SafeDrives())
            foreach (string sub in new[] { "Games", "GOG Games", "Epic Games", @"Program Files\Epic Games", @"Program Files (x86)\GOG Galaxy\Games", @"Program Files\EA Games", "EA Games" })
            {
                string p = Path.Combine(drive, sub);
                if (Directory.Exists(p)) roots.Add(p);
            }
        roots.AddRange(extra.Where(Directory.Exists));
        foreach (string root in roots.Distinct(StringComparer.OrdinalIgnoreCase))
        {
            string[] dirs;
            try { dirs = Directory.GetDirectories(root); } catch { continue; }
            foreach (string d in dirs)
                foreach (var (dir, exe) in GameFolders(d, 0))
                    yield return (new ScannedGame { Id = "folder-" + Hash(dir), Store = "Folder", Name = PrettyName(Path.GetFileName(dir)), InstallDir = dir }, exe);
        }
    }

    /// <summary>
    /// A folder of games ("Games\Emulation", "Games\Extra") is opened up: each of its sub-folders with a game in it
    /// becomes a game of its own, up to two levels down. Anything else is one game. (GitHub issue #3)
    /// </summary>
    static IEnumerable<(string dir, string? exe)> GameFolders(string dir, int level, string? exe = null)
    {
        var subs = level < 2 ? CollectionGames(dir) : null;
        if (subs == null) { yield return (dir, exe); yield break; }
        foreach (var (sub, subExe) in subs)
            foreach (var x in GameFolders(sub, level + 1, subExe)) yield return x;
    }

    /// <summary>Folder names that are parts of one game, never a game of their own.</summary>
    static readonly HashSet<string> BuildDirs = new(StringComparer.OrdinalIgnoreCase)
    {
        "bin", "bin32", "bin64", "binaries", "x64", "x86", "win32", "win64", "amd64", "game", "app", "release", "retail", "ship", "shipping",
        "engine", "data", "dx11", "dx12", "vulkan", "launcher",
    };

    /// <summary>Sub-folders that hold a different game each; or null when the folder is one game.</summary>
    static List<(string dir, string exe)>? CollectionGames(string dir)
    {
        try
        {
            // a game keeps its exe (or Unreal's starter exe) at the top, or has Unreal's layout
            if (Directory.EnumerateFiles(dir, "*.exe").Any()) return null;
            if (Directory.Exists(Path.Combine(dir, "Engine")) || Directory.EnumerateFiles(dir, "*.uproject").Any()) return null;
            var games = new List<(string, string)>();
            var exeNames = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            foreach (string sub in Directory.EnumerateDirectories(dir))
            {
                string n = Path.GetFileName(sub);
                if (BuildDirs.Contains(n)) return null;   // x64\ and x86\ builds of one game
                if (SkipDirs.Contains(n)) continue;
                string? exe = FindMainExe(sub, null);
                if (exe == null) continue;
                games.Add((sub, exe));
                exeNames.Add(Path.GetFileName(exe));
            }
            return games.Count >= 2 && exeNames.Count >= 2 ? games : null;
        }
        catch { return null; }
    }

    static string Hash(string s)
    {
        using var sha = System.Security.Cryptography.SHA1.Create();
        return Convert.ToHexString(sha.ComputeHash(Encoding.UTF8.GetBytes(s.ToLowerInvariant().TrimEnd('\\'))))[..10].ToLowerInvariant();
    }

    // ------------------------------------------------------------------ main exe

    static readonly Regex HelperExe = new(
        @"glidepath|unins|setup|redist|vc_?redist|dxsetup|dxwebsetup|crash|report|bugsplat|launcher|easyanticheat|battleye|beservice|start_protected|prereq|dotnet|cef|helper|update|install|7z|ffmpeg|steamerror|quicksfv|oalinst|touchup|cleanup|activation|register|config|settings|editor|server|uploader|overlay|vrserver|python|node|java|unitycrashhandler|ue4prereq|ue5prereq|pbsvc|bootstrap|curl|vconsole|benchmark|handler|reporter|dumper|unrealcefsubprocess",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);
    static readonly HashSet<string> SkipDirs = new(StringComparer.OrdinalIgnoreCase)
    {
        "_CommonRedist", "CommonRedist", "Redist", "Redistributables", "DirectX", "DotNet", "vcredist", "Support", "__Installer",
        "Installer", "EasyAntiCheat", "BattlEye", "ThirdParty", "Extras", "Content", "Paks", "Movies", "Saved", "Logs", "Docs",
        "Manual", "Soundtrack", "OST", "Mods", "_Data", "crash_reporter", "CrashReporter", "CrashHandler", "Tools", "SDK",
    };

    public static string? FindMainExe(string installDir, string? hintExe)
    {
        var exes = new List<FileInfo>();
        var queue = new Queue<(string dir, int depth)>();
        queue.Enqueue((installDir, 0));
        int visited = 0;
        while (queue.Count > 0 && visited < 4000)
        {
            var (dir, depth) = queue.Dequeue();
            visited++;
            try
            {
                foreach (string f in Directory.EnumerateFiles(dir, "*.exe"))
                    exes.Add(new FileInfo(f));
                if (depth >= 5) continue;
                foreach (string sub in Directory.EnumerateDirectories(dir))
                {
                    string n = Path.GetFileName(sub);
                    if (SkipDirs.Contains(n)) continue;
                    queue.Enqueue((sub, depth + 1));
                }
            }
            catch { }
        }
        var shipping = exes.Where(e => Regex.IsMatch(e.Name, @"-Win(64|GDK)-Shipping\.exe$", RegexOptions.IgnoreCase))
                           .OrderByDescending(e => e.Length).FirstOrDefault();
        if (shipping != null) return shipping.FullName;
        if (hintExe != null && File.Exists(hintExe) && !HelperExe.IsMatch(Path.GetFileName(hintExe))) return Path.GetFullPath(hintExe);
        return exes.Where(e => !HelperExe.IsMatch(e.Name) && e.Length > 1_500_000)
                   .OrderByDescending(e => e.Length).FirstOrDefault()?.FullName;
    }

    // ------------------------------------------------------------------ what the exe is

    void Classify(ScannedGame g)
    {
        var fi = new FileInfo(g.ExePath);
        if (!_cache.TryGetValue(g.ExePath, out var facts) || facts.Rules != ExeFacts.CurrentRules ||
            facts.Size != fi.Length || facts.Ticks != fi.LastWriteTimeUtc.Ticks)
        {
            facts = ReadFacts(fi);
            _cache[g.ExePath] = facts;
        }
        g.Engine = facts.Engine;
        g.Api = facts.Api;
        bool winmm = facts.Imports.Contains("winmm.dll"), version = facts.Imports.Contains("version.dll"),
             dinput8 = facts.Imports.Contains("dinput8.dll"), dxgi = facts.Imports.Contains("dxgi.dll");
        g.ProxyDll = winmm ? "winmm.dll" : version ? "version.dll" : dinput8 ? "dinput8.dll" : dxgi ? "dxgi.dll" : "winmm.dll";
        g.ProxyImported = winmm || version || dinput8 || dxgi;
        g.AntiCheat = FindAntiCheat(g.InstallDir, Path.GetDirectoryName(g.ExePath)!);
    }

    readonly ConcurrentDictionary<string, bool> _inspected = new(StringComparer.OrdinalIgnoreCase);

    /// <summary>The same look at a game the player added by hand. Call it before Scan, which saves what was read.</summary>
    public ScannedGame? Inspect(string exePath)
    {
        try
        {
            string dir = Path.GetDirectoryName(exePath)!;
            // <Game>\<Project>\Binaries\Win64: the game's own folder is three up
            var di = new DirectoryInfo(dir);
            string root = di.Parent?.Name.Equals("Binaries", StringComparison.OrdinalIgnoreCase) == true && di.Parent.Parent?.Parent is { Parent: not null } up ? up.FullName : dir;
            var g = new ScannedGame { ExePath = exePath, InstallDir = root };
            Classify(g);
            _inspected[exePath] = true;
            return g;
        }
        catch { return null; }
    }

    static readonly string[] GraphicsDlls = { "d3d12.dll", "d3d11.dll", "d3d9.dll", "vulkan-1.dll", "opengl32.dll", "dxgi.dll" };

    static ExeFacts ReadFacts(FileInfo fi)
    {
        var facts = new ExeFacts { Rules = ExeFacts.CurrentRules, Size = fi.Length, Ticks = fi.LastWriteTimeUtc.Ticks };
        facts.Imports = PeImports.Read(fi.FullName);
        string dir = fi.DirectoryName!;
        // many engines draw from their own DLL beside the exe (Control's d3d_*.dll, Dying Light's engine_*.dll):
        // count what those DLLs load too
        var gfx = new HashSet<string>(facts.Imports, StringComparer.OrdinalIgnoreCase);
        if (!gfx.Overlaps(GraphicsDlls))
            foreach (string imp in facts.Imports)
            {
                string local = Path.Combine(dir, imp);
                if (File.Exists(local)) gfx.UnionWith(PeImports.Read(local));
            }
        bool shipping = fi.Name.Contains("-Shipping", StringComparison.OrdinalIgnoreCase);
        bool ueLayout = shipping || EngineTweaksService.FindUeRootAndProject(dir) != null;
        bool unity = File.Exists(Path.Combine(dir, "UnityPlayer.dll"));
        bool re = Directory.EnumerateFiles(dir, "re_chunk_000.pak*").Any();
        bool d3d12Import = gfx.Contains("d3d12.dll"), d3d11Import = gfx.Contains("d3d11.dll");
        bool vulkanImport = gfx.Contains("vulkan-1.dll"), d3d9Import = gfx.Contains("d3d9.dll"), glImport = gfx.Contains("opengl32.dll");
        bool dx12Name = Regex.IsMatch(fi.Name, @"dx12|d3d12", RegexOptions.IgnoreCase);
        bool agility = File.Exists(Path.Combine(dir, "D3D12", "D3D12Core.dll"));

        // read the exe once for the strings we still need
        var want = new List<byte[]>();
        byte[] nanite = Encoding.Unicode.GetBytes("r.Nanite");
        byte[][] d3d12Strings =
        {
            Encoding.ASCII.GetBytes("D3D12CreateDevice"), Encoding.ASCII.GetBytes("d3d12.dll"),
            Encoding.Unicode.GetBytes("d3d12.dll"), Encoding.Unicode.GetBytes("D3D12.dll"),
        };
        if (ueLayout) want.Add(nanite);
        if (!d3d12Import && !agility && !unity) want.AddRange(d3d12Strings);
        var hits = want.Count > 0 ? Contains(fi.FullName, want) : new HashSet<int>();
        bool d3d12String = want.Select((w, i) => (w, i)).Any(x => !ReferenceEquals(x.w, nanite) && hits.Contains(x.i));

        if (ueLayout)
        {
            facts.Engine = hits.Contains(want.IndexOf(nanite)) ? "UE5" : "UE4";
            facts.Api = facts.Engine == "UE5" ? "D3D12" : d3d12Import || d3d12String ? "D3D11or12" : "D3D11";
        }
        else if (unity)
        {
            facts.Engine = "Unity";
            facts.Api = "D3D11or12";
        }
        else
        {
            facts.Engine = re ? "RE Engine" : "Other";
            facts.Api = d3d12Import || agility || d3d12String || dx12Name ? "D3D12" : d3d11Import ? "D3D11" : vulkanImport ? "Vulkan"
                      : d3d9Import ? "D3D9" : glImport ? "OpenGL" : "Unknown";
        }
        return facts;
    }

    /// <summary>Which of the byte patterns appear in the file (read once, in 8 MB pieces).</summary>
    static HashSet<int> Contains(string path, List<byte[]> patterns)
    {
        var found = new HashSet<int>();
        int overlap = patterns.Max(p => p.Length);
        byte[] buf = new byte[8 * 1024 * 1024 + overlap];
        try
        {
            using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, 1 << 16, FileOptions.SequentialScan);
            int carry = 0, read;
            while ((read = fs.Read(buf, carry, buf.Length - carry)) > 0)
            {
                var span = new ReadOnlySpan<byte>(buf, 0, carry + read);
                for (int i = 0; i < patterns.Count; i++)
                    if (!found.Contains(i) && span.IndexOf(patterns[i]) >= 0) found.Add(i);
                if (found.Count == patterns.Count) break;
                carry = Math.Min(overlap, span.Length);
                Buffer.BlockCopy(buf, span.Length - carry, buf, 0, carry);
            }
        }
        catch { }
        return found;
    }

    // files and folders each anti-cheat puts in a game's folder; a name ending in * matches the start
    static readonly (string Name, string Product)[] AntiCheatFiles =
    {
        ("EasyAntiCheat*", "Easy Anti-Cheat"), ("start_protected_game.exe", "Easy Anti-Cheat"),
        ("BattlEye*", "BattlEye"), ("BEService*", "BattlEye"), ("BEClient*", "BattlEye"),
        ("EAAntiCheat*", "EA AntiCheat"),
        ("randgrid.sys", "Ricochet"),
        ("AntiCheatExpert*", "Anti-Cheat Expert"), ("SGuard64.exe", "Anti-Cheat Expert"), ("SGuardSvc64.exe", "Anti-Cheat Expert"),
        ("XIGNCODE*", "XIGNCODE3"), ("x3.xem", "XIGNCODE3"),
        ("GameGuard*", "nProtect GameGuard"), ("GameMon.des", "nProtect GameGuard"), ("GameMon64.des", "nProtect GameGuard"),
        ("NeacClient.exe", "NetEase Anti-Cheat"), ("NeacSafe*", "NetEase Anti-Cheat"),
        ("mhyprot*", "HoYoverse anti-cheat"), ("HoYoKProtect.sys", "HoYoverse anti-cheat"),
        ("denuvo-anti-cheat*", "Denuvo Anti-Cheat"), ("EQU8*", "EQU8"), ("vgk.sys", "Riot Vanguard"),
        ("PnkBstr*", "PunkBuster"), ("pbsvc.exe", "PunkBuster"),
    };

    /// <summary>The anti-cheat in this game, by the files it leaves: in the game's folder, two folders below it, and beside the exe.</summary>
    static string FindAntiCheat(string installDir, string exeDir)
    {
        var opt = new EnumerationOptions { RecurseSubdirectories = true, MaxRecursionDepth = 2, IgnoreInaccessible = true };
        foreach (string d in new[] { installDir, exeDir }.Distinct(StringComparer.OrdinalIgnoreCase))
        {
            try
            {
                foreach (string e in Directory.EnumerateFileSystemEntries(d, "*", opt).Take(50_000))
                {
                    string n = Path.GetFileName(e);
                    foreach (var (name, product) in AntiCheatFiles)
                        if (name[^1] == '*' ? n.StartsWith(name[..^1], StringComparison.OrdinalIgnoreCase) : n.Equals(name, StringComparison.OrdinalIgnoreCase))
                            return product;
                }
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }
        return "";
    }
}

/// <summary>Reads the DLL names an exe imports, normal and delay-loaded, from its PE headers.</summary>
public static class PeImports
{
    public static List<string> Read(string path)
    {
        var names = new List<string>();
        try
        {
            using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
            using var br = new BinaryReader(fs);
            fs.Position = 0x3C;
            int pe = br.ReadInt32();
            fs.Position = pe;
            if (br.ReadUInt32() != 0x4550) return names;
            fs.Position = pe + 6;
            int sections = br.ReadUInt16();
            fs.Position = pe + 20;
            int optSize = br.ReadUInt16();
            int opt = pe + 24;
            fs.Position = opt;
            bool pe64 = br.ReadUInt16() == 0x20B;
            int dataDirs = opt + (pe64 ? 112 : 96);
            fs.Position = dataDirs + 8; uint importRva = br.ReadUInt32();
            fs.Position = dataDirs + 13 * 8; uint delayRva = br.ReadUInt32();
            var secs = new List<(uint va, uint vsize, uint raw, uint rawSize)>();
            fs.Position = opt + optSize;
            for (int i = 0; i < sections; i++)
            {
                byte[] s = br.ReadBytes(40);
                secs.Add((BitConverter.ToUInt32(s, 12), BitConverter.ToUInt32(s, 8), BitConverter.ToUInt32(s, 20), BitConverter.ToUInt32(s, 16)));
            }
            long Off(uint rva)
            {
                foreach (var s in secs)
                    if (rva >= s.va && rva < s.va + Math.Max(s.vsize, s.rawSize)) return rva - s.va + s.raw;
                return -1;
            }
            string Name(uint rva)
            {
                long o = Off(rva);
                if (o < 0) return "";
                fs.Position = o;
                var sb = new StringBuilder();
                for (int i = 0; i < 128; i++) { int c = fs.ReadByte(); if (c <= 0) break; sb.Append((char)c); }
                return sb.ToString().ToLowerInvariant();
            }
            foreach (var (rva, size, nameIndex) in new[] { (importRva, 20, 3), (delayRva, 32, 1) })
            {
                long o = rva == 0 ? -1 : Off(rva);
                if (o < 0) continue;
                for (int i = 0; i < 2048; i++)
                {
                    fs.Position = o + i * size;
                    byte[] e = br.ReadBytes(size);
                    if (e.Length < size || e.All(b => b == 0)) break;
                    string n = Name(BitConverter.ToUInt32(e, nameIndex * 4));
                    if (n.Length > 0) names.Add(n);
                }
            }
        }
        catch { }
        return names.Distinct().ToList();
    }
}
