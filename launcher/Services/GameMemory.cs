using System.IO;
using System.Text.Json;

namespace GlidepathManager.Services;

/// <summary>
/// What this app remembers about a game's folder, because the folder itself can't say it any more:
///   - it put Glidepath there. When the DLL is missing, something else took it: an antivirus often decides minutes after
///     the install, before the game was started once.
///   - when a session last built every recorded shader, and on which driver. The logs only reach back two starts, and a start
///     with Glidepath switched off, or one of a minute, says nothing about the shaders.
/// </summary>
public sealed class GameMemory
{
    public sealed class Entry
    {
        public bool Installed { get; set; }
        public string BuiltDriver { get; set; } = "";
        public string BuiltCard { get; set; } = "";
        public DateTime BuiltUtc { get; set; }
    }

    static readonly object Gate = new();
    static readonly Dictionary<string, Dictionary<string, Entry>> Files = new(StringComparer.OrdinalIgnoreCase);   // read once per file
    readonly string _file;

    public GameMemory(AppPaths paths) => _file = paths.GameMemoryPath;

    static string Key(string binDir) => Path.TrimEndingDirectorySeparator(binDir);

    Dictionary<string, Entry> All()
    {
        if (Files.TryGetValue(_file, out var known)) return known;
        var all = new Dictionary<string, Entry>(StringComparer.OrdinalIgnoreCase);
        try
        {
            if (File.Exists(_file))
                foreach (var (dir, entry) in JsonSerializer.Deserialize<Dictionary<string, Entry>>(File.ReadAllText(_file)) ?? new())
                    if (entry != null) all[dir] = entry;
        }
        catch { }   // damaged: it fills up again
        return Files[_file] = all;
    }

    void Save(Dictionary<string, Entry> all)
    {
        try { File.WriteAllText(_file, JsonSerializer.Serialize(all, new JsonSerializerOptions { WriteIndented = true })); }
        catch { }   // only messages depend on it
    }

    /// <summary>
    /// Glidepath was put in this folder, or ran here, and its settings are still there (uninstalling takes them away): a DLL
    /// under one of its names that can't be read is its own then, blocked by an antivirus.
    /// </summary>
    public bool WasHere(string binDir) =>
        File.Exists(Path.Combine(binDir, "glidepath.ini")) && (File.Exists(Path.Combine(binDir, "glidepath.log")) || WasInstalled(binDir));

    public bool WasInstalled(string binDir) { lock (Gate) return All().TryGetValue(Key(binDir), out var e) && e.Installed; }

    public void SetInstalled(string binDir, bool installed)
    {
        lock (Gate)
        {
            var all = All();
            if (!all.TryGetValue(Key(binDir), out var e)) { if (!installed) return; all[Key(binDir)] = e = new Entry(); }
            if (e.Installed == installed) return;
            e.Installed = installed;
            Save(all);
        }
    }

    /// <summary>The last session that built every recorded shader: its driver, its card, and when it ended; null = none seen.</summary>
    public (string Driver, string Card, DateTime EndUtc)? Built(string binDir)
    {
        lock (Gate) return All().TryGetValue(Key(binDir), out var e) && e.BuiltUtc != default ? (e.BuiltDriver, e.BuiltCard, e.BuiltUtc) : null;
    }

    public void SetBuilt(string binDir, string driver, string card, DateTime endUtc)
    {
        lock (Gate)
        {
            var all = All();
            if (!all.TryGetValue(Key(binDir), out var e)) all[Key(binDir)] = e = new Entry();
            if (endUtc <= e.BuiltUtc) return;
            (e.BuiltDriver, e.BuiltCard, e.BuiltUtc) = (driver, card, endUtc);
            Save(all);
        }
    }
}
