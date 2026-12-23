using System.IO;
using System.IO.Compression;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

/// <summary>
/// GLIDEPATH 0.7.0: game packs (see Models\PackModels.cs). Lists the built-in and imported packs of a game,
/// installs one, takes its extras out again, imports a player's .gppack and exports the player's own setup as one.
/// A shared pack can only carry settings, a recipe and text lists: never DLLs or programs. Extras (mods) come
/// from the packs that ship with Glidepath.
/// </summary>
public class PackService
{
    public const string FileFilter = "Glidepath game pack (*.gppack)|*.gppack|All files|*.*";
    const long MaxPackBytes = 256L << 20;
    static readonly string[] SharedTextExt = { ".txt", ".ini", ".json", ".csv" };
    // the only sections that travel in a pack. Left out: test tools (Diagnostics, Benchmark, Input), and addresses in the
    // game's program and console commands ([UE.Symbols], [UE.Console], [UE.Commands])
    static readonly string[] SharedSections = { "Glidepath", "Fix", "Shaders", "Streaming", "Preload", "FrameRate", "Reflex", "Overlay", "Prefetch",
                                                "Advanced", "UE", "UE.SystemSettings", "UE.Live", "UE.Live.Set", "Witcher3", "Mono", "Environment" };
    static readonly Regex UpFolders = new(@"^\.\.([\\/]\.\.){0,3}$", RegexOptions.Compiled);   // "..\..": Saved beside the game (Lies of P)

    readonly AppPaths _paths;
    readonly string _importDir;
    readonly string _recordsPath;
    static readonly JsonSerializerOptions Json = new() { WriteIndented = true, PropertyNameCaseInsensitive = true };

    public PackService(AppPaths paths)
    {
        _paths = paths;
        _importDir = Path.Combine(paths.AppDataDir, "packs");
        _recordsPath = Path.Combine(paths.AppDataDir, "pack_installs.json");
    }

    // ------------------------------------------------------------------ listing

    public GamePack? BuiltIn(GameEntry g)
    {
        if (string.IsNullOrEmpty(g.Spec?.Pack)) return null;
        string dir = Path.Combine(_paths.ProfilesDir, g.Spec.Pack);
        var p = Load(dir);
        if (p != null) p.BuiltIn = true;
        return p;
    }

    /// <summary>The built-in pack first, then the imported ones (newest first).</summary>
    public List<GamePack> PacksFor(GameEntry g)
    {
        var list = new List<GamePack>();
        var b = BuiltIn(g);
        if (b != null) list.Add(b);
        string dir = Path.Combine(_importDir, SafeName(g.Id));
        if (Directory.Exists(dir))
            list.AddRange(Directory.GetDirectories(dir).OrderByDescending(Directory.GetLastWriteTimeUtc)
                                   .Select(Load).Where(p => p != null).Select(p => p!));
        return list;
    }

    static GamePack? Load(string dir)
    {
        string f = Path.Combine(dir, "pack.json");
        if (!File.Exists(f)) return null;
        try
        {
            var p = JsonSerializer.Deserialize<GamePack>(File.ReadAllText(f), Json);
            if (p == null) return null;
            p.Dir = dir;
            return p;
        }
        catch { return null; }
    }

    public void DeleteImported(GamePack p)
    {
        if (p.BuiltIn || !IsUnder(p.Dir, _importDir)) return;
        Directory.Delete(p.Dir, true);
    }

    // ------------------------------------------------------------------ checks

    /// <summary>Why this pack doesn't fit this game (null = it does).</summary>
    public static string? Mismatch(GamePack p, GameEntry g)
    {
        if (!string.Equals(p.GameId, g.Id, StringComparison.OrdinalIgnoreCase) &&
            !string.Equals(p.ExeName, g.ExeName, StringComparison.OrdinalIgnoreCase))
            return $"This pack is for {(string.IsNullOrEmpty(p.GameName) ? p.GameId : p.GameName)}, not {g.Name}.";
        return null;
    }

    /// <summary>true when the pack was made with another version of the game (its exe size differs).</summary>
    public static bool OtherGameVersion(GamePack p, GameEntry g)
    {
        if (p.ExeSize is not ulong want || want == 0) return false;
        ulong have = RecipeService.ExeSize(g.ExePath);
        return have != 0 && have != want;
    }

    // ------------------------------------------------------------------ install

    public record InstallResult(List<string> Done, List<string> Warnings);

    /// <summary>
    /// Puts the pack's settings (old glidepath.ini kept as glidepath.ini.before-pack), its recipe and the chosen
    /// extras into the game folder. The Glidepath DLL must already be installed.
    /// </summary>
    /// <param name="keepSettings">The player set this game up before installing: their glidepath.ini stays as it is.</param>
    /// <param name="newSettings">glidepath.ini was only just made, so there is nothing of the player's to keep a copy of.</param>
    public InstallResult Install(GameEntry g, GamePack pack, ICollection<string> extraIds, bool keepSettings = false, bool newSettings = false)
    {
        var done = new List<string>();
        var warn = new List<string>();
        var builtIn = pack.BuiltIn ? pack : BuiltIn(g);

        // settings
        if (!string.IsNullOrEmpty(pack.Settings) && !keepSettings)
        {
            string src = Inside(pack.Dir, pack.Settings);
            if (!File.Exists(src)) throw new FileNotFoundException($"The pack's settings file {pack.Settings} is missing.");
            string ini = IniService.IniPath(g);
            if (!newSettings) IniService.KeepBeforeSetup(ini);
            string text = File.ReadAllText(src);
            if (pack.BuiltIn) File.Copy(src, ini, true);   // ships with Glidepath: installed as written (the caller then sizes its video memory for this card)
            else IniService.WriteText(ini, SanitizeIni(text));
            done.Add("settings");
        }

        // recipe
        if (!string.IsNullOrEmpty(pack.Recipe))
        {
            string src = Inside(pack.Dir, pack.Recipe);
            var info = File.Exists(src) ? RecipeService.Read(src) : null;
            ulong exe = RecipeService.ExeSize(g.ExePath);
            if (info == null) warn.Add("The pack's shader recipe is missing or damaged, so it wasn't used.");
            // Glidepath's own setup: nothing the player can do about it, and the setup works without the recipe
            else if (exe != 0 && info.ExeSize != exe) { if (!pack.BuiltIn) warn.Add("The pack's shader recipe was made for another version of the game, so it wasn't used."); }
            else
            {
                File.Copy(src, Path.Combine(g.BinDir, "glidepath_recipes.bin"), true);
                g.HasRecipesInstalled = true;
                done.Add($"shader recipe ({info.Pipelines:N0} pipelines)");
            }
        }

        // ray tracing recipe
        if (!string.IsNullOrEmpty(pack.RtRecipe))
        {
            string src = Inside(pack.Dir, pack.RtRecipe);
            var info = File.Exists(src) ? RecipeService.ReadRt(src) : null;
            ulong exe = RecipeService.ExeSize(g.ExePath);
            if (info == null || info.Recording) warn.Add("The pack's ray tracing recipe is missing or damaged, so it wasn't used.");
            else if (exe != 0 && info.ExeSize != exe) { if (!pack.BuiltIn) warn.Add("The pack's ray tracing recipe was made for another version of the game, so it wasn't used."); }
            else
            {
                File.Copy(src, Path.Combine(g.BinDir, "glidepath_rtrecipe.bin"), true);
                done.Add($"ray tracing recipe ({info.Objects:N0} shader setups)");
            }
        }

        // extras (always the built-in copy of their files)
        var rec = LoadRecords().TryGetValue(g.Id, out var r) ? r : new PackInstallRecord();
        rec.Title = pack.Title;
        rec.InstalledUtc = DateTime.UtcNow;
        try { AddExtras(g, pack, builtIn, extraIds, rec, done, warn); }
        finally
        {
            // also when copying stopped halfway: what did get in has to be known to be taken out again
            if (rec.Files.Count + rec.Dirs.Count + rec.Backups.Count > 0 || rec.Extras.Count > 0) SaveRecord(g.Id, rec);
        }
        return new InstallResult(done, warn);
    }

    void AddExtras(GameEntry g, GamePack pack, GamePack? builtIn, ICollection<string> extraIds, PackInstallRecord rec, List<string> done, List<string> warn)
    {
        var installedExtras = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (string id in extraIds)
        {
            var ex = builtIn?.Extras.FirstOrDefault(x => x.Id.Equals(id, StringComparison.OrdinalIgnoreCase));
            if (ex == null || string.IsNullOrEmpty(ex.Files)) { warn.Add($"The extra '{id}' doesn't come with this version of Glidepath."); continue; }
            string? problem = CopyExtra(g, builtIn!, ex, rec);
            if (problem != null) { warn.Add(problem); continue; }
            installedExtras.Add(ex.Id);
            if (!rec.Extras.Contains(ex.Id, StringComparer.OrdinalIgnoreCase)) rec.Extras.Add(ex.Id);
            done.Add(ex.Label);
        }

        // data lists (only into files a built-in extra declares as shareable, and only when that extra is present)
        int lists = 0;
        foreach (var d in pack.Data)
        {
            var ex = builtIn?.Extras.FirstOrDefault(x => x.Id.Equals(d.Extra ?? "", StringComparison.OrdinalIgnoreCase));
            var share = ex?.Share.FirstOrDefault(s => SamePath(s.Path, d.Target));
            if (ex == null || share == null) { warn.Add($"Skipped {d.Target}: not a file this pack type can change."); continue; }
            if (!installedExtras.Contains(ex.Id) && !ExtraPresent(g, ex)) continue;
            string src = Inside(pack.Dir, d.File);
            if (!File.Exists(src)) continue;
            string dst = Inside(g.BinDir, d.Target);
            if (share.Merge && File.Exists(dst)) MergeLines(dst, src);
            else
            {
                if (File.Exists(dst) && !pack.BuiltIn) Backup(g, dst, rec);
                Directory.CreateDirectory(Path.GetDirectoryName(dst)!);
                File.Copy(src, dst, true);
            }
            lists++;
        }
        if (lists > 0) done.Add(lists == 1 ? "1 list from the tester's play" : $"{lists} lists from the tester's play");
    }

    public bool ExtraPresent(GameEntry g, PackExtra ex) =>
        !string.IsNullOrEmpty(ex.Detect) && File.Exists(Path.Combine(g.BinDir, ex.Detect));

    string? CopyExtra(GameEntry g, GamePack builtIn, PackExtra ex, PackInstallRecord rec)
    {
        string srcRoot = Inside(builtIn.Dir, ex.Files!);
        if (!Directory.Exists(srcRoot)) return $"The files for '{ex.Label}' are missing from Glidepath's profiles folder.";
        var files = Directory.GetFiles(srcRoot, "*", SearchOption.AllDirectories);

        // a DLL of the same name from another mod: stop before copying anything
        foreach (string f in files)
        {
            string rel = Path.GetRelativePath(srcRoot, f);
            string dst = Path.Combine(g.BinDir, rel);
            if (rel.Equals(g.ProxyDll, StringComparison.OrdinalIgnoreCase))
                return $"'{ex.Label}' needs {rel}, which Glidepath itself uses in this game.";
            bool ours = rec.Files.Contains(rel, StringComparer.OrdinalIgnoreCase);   // an earlier version of this pack put it there
            if (IsCode(rel) && File.Exists(dst) && !ours && !SameBytes(f, dst) && !rel.Contains(Path.DirectorySeparatorChar))
                return $"{rel} in the game's folder belongs to another mod, so '{ex.Label}' wasn't installed. Remove or rename that file first.";
        }

        foreach (string d in Directory.GetDirectories(srcRoot, "*", SearchOption.AllDirectories).OrderBy(d => d.Length))
        {
            string rel = Path.GetRelativePath(srcRoot, d);
            string dst = Path.Combine(g.BinDir, rel);
            if (!Directory.Exists(dst)) { Directory.CreateDirectory(dst); AddOnce(rec.Dirs, rel); }
        }
        foreach (string rel0 in ex.Dirs.Where(SafeRelative).OrderBy(d => d.Length))
        {
            string rel = rel0.Replace('/', Path.DirectorySeparatorChar).TrimEnd(Path.DirectorySeparatorChar);
            string dst = Path.Combine(g.BinDir, rel);
            if (!Directory.Exists(dst)) { Directory.CreateDirectory(dst); AddOnce(rec.Dirs, rel); }
        }
        foreach (string f in files)
        {
            string rel = Path.GetRelativePath(srcRoot, f);
            string dst = Path.Combine(g.BinDir, rel);
            bool exists = File.Exists(dst);
            if (exists && ex.Keep.Any(k => SamePath(k, rel))) continue;                  // the player's own settings
            var share = ex.Share.FirstOrDefault(s => SamePath(s.Path, rel));
            if (exists && share?.Merge == true) { MergeLines(dst, f); continue; }        // add to what they learned
            if (exists && SameBytes(f, dst)) continue;
            if (exists) Backup(g, dst, rec);
            else AddOnce(rec.Files, rel);
            File.Copy(f, dst, true);
        }
        return null;
    }

    void Backup(GameEntry g, string dst, PackInstallRecord rec)
    {
        string rel = Path.GetRelativePath(g.BinDir, dst);
        if (rec.Files.Contains(rel, StringComparer.OrdinalIgnoreCase) || rec.Backups.Contains(rel, StringComparer.OrdinalIgnoreCase)) return;
        File.Copy(dst, dst + ".before-pack", true);
        rec.Backups.Add(rel);
    }

    /// <summary>Adds the lines of src that dst doesn't have yet (compared by their text before the first tab).</summary>
    static void MergeLines(string dst, string src)
    {
        var have = File.ReadAllLines(dst).ToList();
        var keys = new HashSet<string>(have.Select(Key), StringComparer.Ordinal);
        int added = 0;
        foreach (string l in File.ReadAllLines(src))
        {
            if (l.Trim().Length == 0 || !keys.Add(Key(l))) continue;
            have.Add(l);
            added++;
        }
        if (added > 0) File.WriteAllLines(dst, have, new UTF8Encoding(false));
        static string Key(string l) { int t = l.IndexOf('\t'); return (t < 0 ? l : l[..t]).Trim(); }
    }

    /// <summary>Takes out what pack installs added to this game: the files they added, the folders they created once those are empty, and puts back files they replaced. Anything the player put in those folders stays.</summary>
    public int RemoveExtras(GameEntry g)
    {
        var all = LoadRecords();
        if (!all.TryGetValue(g.Id, out var rec)) return 0;
        int n = 0;
        foreach (string rel in rec.Files)
        {
            string p = Inside(g.BinDir, rel);
            if (File.Exists(p)) { File.Delete(p); n++; }
        }
        foreach (string rel in rec.Backups)
        {
            string p = Inside(g.BinDir, rel);
            if (File.Exists(p + ".before-pack")) { File.Copy(p + ".before-pack", p, true); File.Delete(p + ".before-pack"); n++; }
        }
        foreach (string rel in rec.Dirs.OrderByDescending(d => d.Length))
        {
            string p = Inside(g.BinDir, rel);
            if (!Directory.Exists(p)) continue;
            // the pack's own files are gone already; what is left is the player's (their own mods, settings) and stays.
            // Only the .log files the pack's loaders wrote go, then the folder if that left it empty.
            try { foreach (string log in Directory.GetFiles(p, "*.log", SearchOption.TopDirectoryOnly)) File.Delete(log); } catch (IOException) { } catch (UnauthorizedAccessException) { }
            try { if (!Directory.EnumerateFileSystemEntries(p).Any()) { Directory.Delete(p, false); n++; } } catch (IOException) { } catch (UnauthorizedAccessException) { }
        }
        all.Remove(g.Id);
        WriteRecords(all);
        return n;
    }

    public PackInstallRecord? Record(GameEntry g)
    {
        try { return LoadRecords().TryGetValue(g.Id, out var r) ? r : null; }
        catch (IOException) { return null; }
    }

    Dictionary<string, PackInstallRecord> LoadRecords()
    {
        if (File.Exists(_recordsPath))
        {
            string text = File.ReadAllText(_recordsPath);   // can't be read right now: an error, not "no packs installed"
            try
            {
                if (JsonSerializer.Deserialize<Dictionary<string, PackInstallRecord>>(text, Json) is { } all)
                    return new Dictionary<string, PackInstallRecord>(all, StringComparer.OrdinalIgnoreCase);
            }
            catch (JsonException) { }
            // damaged: kept aside instead of being overwritten by the next save
            try { File.Copy(_recordsPath, _recordsPath + ".damaged", false); } catch (IOException) { }
        }
        return new Dictionary<string, PackInstallRecord>(StringComparer.OrdinalIgnoreCase);
    }

    void SaveRecord(string gameId, PackInstallRecord rec)
    {
        var all = LoadRecords();
        all[gameId] = rec;
        WriteRecords(all);
    }

    void WriteRecords(Dictionary<string, PackInstallRecord> all) => IniService.WriteText(_recordsPath, JsonSerializer.Serialize(all, Json));

    // ------------------------------------------------------------------ import

    /// <summary>
    /// Checks a .gppack and copies it into the app's packs folder. Throws with a plain explanation when the
    /// file isn't a pack, is for another game, or holds anything but settings, a recipe and text lists.
    /// </summary>
    public GamePack Import(string zipPath, GameEntry g)
    {
        string tmp = Path.Combine(Path.GetTempPath(), "glidepath-pack-" + Guid.NewGuid().ToString("N"));
        try
        {
            Directory.CreateDirectory(tmp);
            using (var zip = ZipFile.OpenRead(zipPath))
            {
                long total = 0;
                if (zip.Entries.Count > 500) throw new InvalidDataException("It has too many files to be a game pack.");
                foreach (var e in zip.Entries)
                {
                    if (e.FullName.EndsWith('/')) continue;
                    string rel = e.FullName.Replace('\\', '/');
                    if (rel.StartsWith('/') || rel.Contains(':') || rel.Split('/').Any(s => s == ".." || s == "."))
                        throw new InvalidDataException($"It holds a file with an unsafe name ({e.FullName}).");
                    string ext = Path.GetExtension(rel).ToLowerInvariant();
                    if (ext != ".bin" && !SharedTextExt.Contains(ext))
                        throw new InvalidDataException($"It holds {Path.GetFileName(rel)}. Shared packs may only hold settings, a shader recipe and text lists, never programs or DLLs.");
                    total += e.Length;
                    if (total > MaxPackBytes) throw new InvalidDataException("It is too large to be a game pack.");
                    string dst = Path.GetFullPath(Path.Combine(tmp, rel));
                    if (!IsUnder(dst, tmp)) throw new InvalidDataException($"It holds a file with an unsafe name ({e.FullName}).");
                    Directory.CreateDirectory(Path.GetDirectoryName(dst)!);
                    e.ExtractToFile(dst, true);
                }
            }

            var p = Load(tmp) ?? throw new InvalidDataException("It has no pack.json, so it isn't a Glidepath game pack.");
            if (p.Format != 1) throw new InvalidDataException("It was made by a newer Glidepath. Update Glidepath Manager to use it.");
            string? mismatch = Mismatch(p, g);
            if (mismatch != null) throw new InvalidDataException(mismatch);
            if (!string.IsNullOrEmpty(p.Settings) && !File.Exists(Inside(tmp, p.Settings)))
                throw new InvalidDataException($"Its settings file ({p.Settings}) is missing.");
            foreach (string bin in Directory.GetFiles(tmp, "*.bin", SearchOption.AllDirectories))
            {
                bool isRecipe = !string.IsNullOrEmpty(p.Recipe) && SamePath(Path.GetRelativePath(tmp, bin), p.Recipe);
                bool isRtRecipe = !string.IsNullOrEmpty(p.RtRecipe) && SamePath(Path.GetRelativePath(tmp, bin), p.RtRecipe);
                if (!(isRecipe && HasMagic(bin, "GPRCP001")) && !(isRtRecipe && HasMagic(bin, "GPRTRC01")))
                    throw new InvalidDataException($"{Path.GetFileName(bin)} isn't a Glidepath shader recipe.");
            }
            foreach (var d in p.Data)
            {
                if (!SharedTextExt.Contains(Path.GetExtension(d.Target).ToLowerInvariant()) || !SafeRelative(d.Target) || !SafeRelative(d.File))
                    throw new InvalidDataException($"It wants to write {d.Target}, which a pack may not change.");
            }
            p.Extras.ForEach(x => x.Files = null);   // a shared pack never brings files of its own for extras

            string dir = Path.Combine(_importDir, SafeName(g.Id), SafeName($"{p.Title}-{p.Author}-{p.Created}"));
            if (Directory.Exists(dir)) Directory.Delete(dir, true);
            foreach (string f in Directory.GetFiles(tmp, "*", SearchOption.AllDirectories))
            {
                string dst = Path.Combine(dir, Path.GetRelativePath(tmp, f));
                Directory.CreateDirectory(Path.GetDirectoryName(dst)!);
                File.Copy(f, dst, true);
            }
            if (!string.IsNullOrEmpty(p.Settings))
            {
                string settings = Inside(dir, p.Settings);
                File.WriteAllText(settings, SanitizeIni(File.ReadAllText(settings)), new UTF8Encoding(false));
            }
            File.WriteAllText(Path.Combine(dir, "pack.json"), JsonSerializer.Serialize(p, Json));
            p.Dir = dir;
            return p;
        }
        finally
        {
            if (Directory.Exists(tmp)) try { Directory.Delete(tmp, true); } catch { }
        }
    }

    // ------------------------------------------------------------------ export

    public class ExportOptions
    {
        public string Title { get; set; } = "";
        public string Author { get; set; } = "";
        public string Notes { get; set; } = "";
        public string Resolution { get; set; } = "";
        public bool Recipe { get; set; } = true;
        public bool Lists { get; set; } = true;
        public bool Results { get; set; } = true;
        public bool Machine { get; set; } = true;
    }

    /// <summary>What an export of this game would hold right now (for the export dialog).</summary>
    public record ExportPreview(bool HasSettings, string? RecipeSource, int RecipePipelines, List<string> Lists, List<string> Extras, PackResult? Result);

    public ExportPreview Preview(GameEntry g, int stutterMs)
    {
        string? recipeSrc = null; int pipes = 0;
        ulong exe = RecipeService.ExeSize(g.ExePath);
        var rec = RecipeService.Read(Path.Combine(g.BinDir, "glidepath_pipelines.bin"));
        var have = RecipeService.Read(Path.Combine(g.BinDir, "glidepath_recipes.bin"));
        if (rec != null && rec.Pipelines > 0 && (exe == 0 || rec.ExeSize == exe)) { recipeSrc = "recording"; pipes = rec.Pipelines; }
        else if (have != null && have.Pipelines > 0 && (exe == 0 || have.ExeSize == exe)) { recipeSrc = "recipe"; pipes = have.Pipelines; }

        var lists = new List<string>();
        var extras = new List<string>();
        var b = BuiltIn(g);
        foreach (var ex in b?.Extras ?? new List<PackExtra>())
        {
            if (!ExtraPresent(g, ex)) continue;
            extras.Add(ex.Id);
            lists.AddRange(ex.Share.Where(s => File.Exists(Path.Combine(g.BinDir, s.Path))).Select(s => s.Path));
        }
        return new ExportPreview(File.Exists(IniService.IniPath(g)), recipeSrc, pipes, lists, extras, LatestResult(g, stutterMs));
    }

    /// <summary>The newest benchmark run (F7 in the game), or else the newest play session of 2 minutes or more.</summary>
    public static PackResult? LatestResult(GameEntry g, int stutterMs)
    {
        try
        {
            var bench = BenchmarkService.List(g).LastOrDefault();
            if (bench != null) return ToResult(SessionService.Compute(SessionService.Load(bench), stutterMs), $"Benchmark run", bench.Start);
            foreach (var s in SessionService.List(g).OrderByDescending(s => s.Start))
            {
                var st = SessionService.Compute(SessionService.Load(s), stutterMs);
                if (st.Seconds >= 120) return ToResult(st, $"Play session ({st.Seconds / 60:F0} min)", s.Start);
            }
        }
        catch { }
        return null;
    }

    static PackResult ToResult(FrameStats st, string label, DateTime when) => new()
    {
        Label = label,
        AvgFps = Math.Round(st.AvgFps, 1),
        Low1Fps = Math.Round(st.Low1Fps, 1),
        Low01Fps = Math.Round(st.Low01Fps, 1),
        WorstMs = Math.Round(st.WorstMs, 1),
        Stutters = st.Stutters,
        Seconds = Math.Round(st.Seconds),
        Date = when.ToString("yyyy-MM-dd"),
    };

    public void Export(GameEntry g, ExportOptions o, HardwareInfo hw, int stutterMs, string zipPath)
    {
        var pv = Preview(g, stutterMs);
        if (!pv.HasSettings) throw new InvalidOperationException("This game has no Glidepath settings yet: install Glidepath first.");
        string stem = SafeName(g.Spec?.Pack ?? g.Name);
        var pack = new GamePack
        {
            GameId = g.Id,
            GameName = g.Name,
            ExeName = g.ExeName,
            ExeSize = RecipeService.ExeSize(g.ExePath) is ulong s && s > 0 ? s : null,
            Title = string.IsNullOrWhiteSpace(o.Title) ? "My setup" : o.Title.Trim(),
            Author = o.Author.Trim(),
            Created = DateTime.Now.ToString("yyyy-MM-dd"),
            GlidepathVersion = UpdateService.CurrentVersion,
            Settings = stem + ".ini",
            Notes = o.Notes.Trim(),
        };
        if (o.Machine)
            pack.TestedOn = new PackMachine
            {
                Cpu = hw.CpuName.Trim(), Gpu = hw.GpuName, Driver = hw.DriverName(),
                RamGB = hw.RamMB > 0 ? (int)Math.Round(hw.RamMB / 1024.0) : null, Resolution = o.Resolution.Trim(),
            };
        if (o.Results && pv.Result != null) pack.Results.Add(pv.Result);

        string tmp = Path.Combine(Path.GetTempPath(), "glidepath-export-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(tmp);
        try
        {
            File.WriteAllText(Path.Combine(tmp, pack.Settings), SanitizeIni(File.ReadAllText(IniService.IniPath(g))), new UTF8Encoding(false));
            if (o.Recipe && pv.RecipeSource != null)
            {
                pack.Recipe = stem + ".recipes.bin";
                string dst = Path.Combine(tmp, pack.Recipe);
                if (pv.RecipeSource == "recording") RecipeService.Make(Path.Combine(g.BinDir, "glidepath_pipelines.bin"), dst);
                else File.Copy(Path.Combine(g.BinDir, "glidepath_recipes.bin"), dst);
            }
            if (o.Recipe)
            {
                // ray tracing: from this PC's recording, else the recipe that's installed (only for this version of the game)
                ulong exe = RecipeService.ExeSize(g.ExePath);
                string rtRec = Path.Combine(g.BinDir, "glidepath_rtpipelines.bin"), rtRcp = Path.Combine(g.BinDir, "glidepath_rtrecipe.bin");
                var ri = RecipeService.ReadRt(rtRec);
                var rr = RecipeService.ReadRt(rtRcp);
                string rtDst = Path.Combine(tmp, stem + ".rtrecipe.bin");
                if (ri != null && ri.Recording && ri.Objects > 0 && (exe == 0 || ri.ExeSize == exe)) { RecipeService.MakeRt(rtRec, rtDst); pack.RtRecipe = stem + ".rtrecipe.bin"; }
                else if (rr != null && !rr.Recording && rr.Objects > 0 && (exe == 0 || rr.ExeSize == exe)) { File.Copy(rtRcp, rtDst); pack.RtRecipe = stem + ".rtrecipe.bin"; }
            }
            var b = BuiltIn(g);
            foreach (string id in pv.Extras)
            {
                var ex = b!.Extras.First(x => x.Id == id);
                pack.Extras.Add(new PackExtra { Id = ex.Id, Label = ex.Label, Recommended = true });
                if (!o.Lists) continue;
                foreach (var sh in ex.Share.Where(sh => File.Exists(Path.Combine(g.BinDir, sh.Path))))
                {
                    string name = "data/" + Path.GetFileName(sh.Path);
                    Directory.CreateDirectory(Path.Combine(tmp, "data"));
                    File.Copy(Path.Combine(g.BinDir, sh.Path), Path.Combine(tmp, name), true);
                    pack.Data.Add(new PackData { File = name, Target = sh.Path.Replace('\\', '/'), Merge = sh.Merge, Extra = ex.Id });
                }
            }
            File.WriteAllText(Path.Combine(tmp, "pack.json"), JsonSerializer.Serialize(pack, Json));
            if (File.Exists(zipPath)) File.Delete(zipPath);
            ZipFile.CreateFromDirectory(tmp, zipPath, CompressionLevel.Optimal, includeBaseDirectory: false);
        }
        finally { try { Directory.Delete(tmp, true); } catch { } }
    }

    // ------------------------------------------------------------------ helpers

    /// <summary>
    /// A glidepath.ini fit to share: only known settings travel (see SharedSections), and never a value that names a
    /// folder on someone's PC or a file outside the game's folder.
    /// </summary>
    public static string SanitizeIni(string text)
    {
        string nl = text.Contains("\r\n") ? "\r\n" : "\n";
        var outLines = new List<string>();
        bool drop = false;
        string sec = "";
        foreach (string line in text.Replace("\r\n", "\n").Split('\n'))
        {
            string t = line.Trim();
            if (t.StartsWith('[') && t.EndsWith(']'))
            {
                sec = t[1..^1].Trim();
                drop = !SharedSections.Contains(sec, StringComparer.OrdinalIgnoreCase);
                if (drop) { while (outLines.Count > 0 && outLines[^1].TrimStart().StartsWith(';')) outLines.RemoveAt(outLines.Count - 1); }
            }
            if (drop) continue;
            int eq = t.IndexOf('=');
            if (eq > 0 && t[0] != ';' && Regex.IsMatch(t[(eq + 1)..], @"[A-Za-z]:[\\/]|\\\\|%[A-Za-z]+%")) continue;
            if (eq > 0 && t[0] != ';' && !MayShare(sec, t[..eq].Trim(), t[(eq + 1)..].Trim())) continue;
            outLines.Add(line);
        }
        while (outLines.Count > 0 && outLines[^1].Trim().Length == 0) outLines.RemoveAt(outLines.Count - 1);
        return string.Join(nl, outLines) + nl;
    }

    static bool MayShare(string sec, string key, string value)
    {
        bool Sec(string s) => sec.Equals(s, StringComparison.OrdinalIgnoreCase);
        // variables for the whole game process: only the memory library's own switches
        if (Sec("Environment")) return key.Equals("Enabled", StringComparison.OrdinalIgnoreCase) || (key.StartsWith("MIMALLOC_", StringComparison.OrdinalIgnoreCase) && int.TryParse(value, out _));
        if (Sec("UE") && key.Equals("ConfigFolder", StringComparison.OrdinalIgnoreCase)) return !value.Contains("..") || UpFolders.IsMatch(value);
        return !Regex.IsMatch(value, @"(^|[\\/])\.\.([\\/]|$)");
    }

    static bool IsCode(string rel) => rel.EndsWith(".dll", StringComparison.OrdinalIgnoreCase) || rel.EndsWith(".exe", StringComparison.OrdinalIgnoreCase)
                                      || rel.EndsWith(".asi", StringComparison.OrdinalIgnoreCase);

    static bool SameBytes(string a, string b)
    {
        try
        {
            var fa = new FileInfo(a); var fb = new FileInfo(b);
            return fa.Length == fb.Length && File.ReadAllBytes(a).AsSpan().SequenceEqual(File.ReadAllBytes(b));
        }
        catch { return false; }
    }

    static bool HasMagic(string path, string magic)
    {
        try
        {
            using var fs = File.OpenRead(path);
            var buf = new byte[magic.Length];
            return fs.Read(buf, 0, buf.Length) == buf.Length && Encoding.ASCII.GetString(buf) == magic;
        }
        catch { return false; }
    }

    static bool SamePath(string a, string b) =>
        string.Equals(a.Replace('\\', '/').Trim('/'), b.Replace('\\', '/').Trim('/'), StringComparison.OrdinalIgnoreCase);

    static bool SafeRelative(string rel)
    {
        string r = rel.Replace('\\', '/');
        return r.Length > 0 && !r.StartsWith('/') && !r.Contains(':') && !r.Split('/').Any(s => s == ".." || s == ".");
    }

    static string Inside(string root, string rel)
    {
        if (!SafeRelative(rel)) throw new InvalidDataException($"Unsafe path in pack: {rel}");
        string full = Path.GetFullPath(Path.Combine(root, rel.Replace('/', Path.DirectorySeparatorChar)));
        if (!IsUnder(full, root)) throw new InvalidDataException($"Unsafe path in pack: {rel}");
        return full;
    }

    static bool IsUnder(string path, string root)
    {
        string r = Path.GetFullPath(root).TrimEnd(Path.DirectorySeparatorChar) + Path.DirectorySeparatorChar;
        return Path.GetFullPath(path).StartsWith(r, StringComparison.OrdinalIgnoreCase);
    }

    static void AddOnce(List<string> list, string item) { if (!list.Contains(item, StringComparer.OrdinalIgnoreCase)) list.Add(item); }

    public static string SafeName(string s)
    {
        var sb = new StringBuilder();
        foreach (char c in s.Trim()) sb.Append(Path.GetInvalidFileNameChars().Contains(c) || c == ' ' ? '-' : c);
        string r = Regex.Replace(sb.ToString(), "-{2,}", "-").Trim('-', '.');
        return r.Length == 0 ? "pack" : r.Length > 80 ? r[..80] : r;
    }
}
