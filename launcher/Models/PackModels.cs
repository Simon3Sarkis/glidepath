using System.Text.Json.Serialization;

namespace GlidepathManager.Models;

// GLIDEPATH 0.7.0: game packs. A pack is one game's tested setup: its glidepath.ini, an optional
// shader recipe, optional extras (files such as Wukong's C# fixes) and the results it gave on the
// tester's PC. Built-in packs live in profiles\<Game>\pack.json; packs shared by players are
// .gppack files (a zip with pack.json at the top) imported into %LOCALAPPDATA%\GlidepathManager\packs.

public class GamePack
{
    [JsonPropertyName("format")] public int Format { get; set; } = 1;
    [JsonPropertyName("gameId")] public string GameId { get; set; } = "";
    [JsonPropertyName("gameName")] public string GameName { get; set; } = "";
    [JsonPropertyName("exeName")] public string ExeName { get; set; } = "";
    /// <summary>Size of the game's exe when the pack was made (tells game versions apart); null = any version.</summary>
    [JsonPropertyName("exeSize")] public ulong? ExeSize { get; set; }
    [JsonPropertyName("title")] public string Title { get; set; } = "";
    [JsonPropertyName("author")] public string Author { get; set; } = "";
    [JsonPropertyName("created")] public string Created { get; set; } = "";
    [JsonPropertyName("glidepathVersion")] public string GlidepathVersion { get; set; } = "";
    /// <summary>The glidepath.ini to use, relative to the pack folder.</summary>
    [JsonPropertyName("settings")] public string? Settings { get; set; }
    /// <summary>A shader recipe (GPRCP001), relative to the pack folder.</summary>
    [JsonPropertyName("recipe")] public string? Recipe { get; set; }
    /// <summary>A ray tracing recipe (GPRTRC01, no shader code in it), relative to the pack folder.</summary>
    [JsonPropertyName("rtRecipe")] public string? RtRecipe { get; set; }
    [JsonPropertyName("extras")] public List<PackExtra> Extras { get; set; } = new();
    [JsonPropertyName("data")] public List<PackData> Data { get; set; } = new();
    [JsonPropertyName("testedOn")] public PackMachine? TestedOn { get; set; }
    [JsonPropertyName("results")] public List<PackResult> Results { get; set; } = new();
    [JsonPropertyName("notes")] public string Notes { get; set; } = "";

    [JsonIgnore] public string Dir { get; set; } = "";
    [JsonIgnore] public bool BuiltIn { get; set; }
    [JsonIgnore] public string Label => BuiltIn ? $"{Title} (comes with Glidepath)" : string.IsNullOrWhiteSpace(Author) ? Title : $"{Title} · by {Author}";
    public override string ToString() => Label;
}

/// <summary>
/// Files a pack can add to the game folder. Only built-in packs carry the files themselves (Files);
/// a shared pack names a built-in extra by its id and the app uses its own copy.
/// </summary>
public class PackExtra
{
    [JsonPropertyName("id")] public string Id { get; set; } = "";
    [JsonPropertyName("label")] public string Label { get; set; } = "";
    [JsonPropertyName("info")] public string Info { get; set; } = "";
    /// <summary>Folder (relative to the pack) whose contents are copied into the game's exe folder.</summary>
    [JsonPropertyName("files")] public string? Files { get; set; }
    [JsonPropertyName("recommended")] public bool Recommended { get; set; }
    /// <summary>A file (relative to the exe folder) whose presence means this extra is installed.</summary>
    [JsonPropertyName("detect")] public string? Detect { get; set; }
    /// <summary>Files (relative to the exe folder) left alone when they already exist: the player's own settings.</summary>
    [JsonPropertyName("keep")] public List<string> Keep { get; set; } = new();
    /// <summary>Empty folders the extra needs (relative to the exe folder); zip updates don't carry empty folders.</summary>
    [JsonPropertyName("dirs")] public List<string> Dirs { get; set; } = new();
    /// <summary>Text files a player's pack may carry for this extra (lists learned while playing).</summary>
    [JsonPropertyName("share")] public List<PackShare> Share { get; set; } = new();
}

public class PackShare
{
    [JsonPropertyName("path")] public string Path { get; set; } = "";
    /// <summary>true: add the pack's lines to the player's own list instead of replacing it.</summary>
    [JsonPropertyName("merge")] public bool Merge { get; set; }
}

public class PackData
{
    [JsonPropertyName("file")] public string File { get; set; } = "";
    [JsonPropertyName("target")] public string Target { get; set; } = "";
    [JsonPropertyName("merge")] public bool Merge { get; set; }
    [JsonPropertyName("extra")] public string? Extra { get; set; }
}

public class PackMachine
{
    [JsonPropertyName("cpu")] public string Cpu { get; set; } = "";
    [JsonPropertyName("gpu")] public string Gpu { get; set; } = "";
    [JsonPropertyName("driver")] public string Driver { get; set; } = "";
    [JsonPropertyName("ramGB")] public int? RamGB { get; set; }
    [JsonPropertyName("resolution")] public string Resolution { get; set; } = "";
}

public class PackResult
{
    [JsonPropertyName("label")] public string Label { get; set; } = "";
    [JsonPropertyName("avgFps")] public double? AvgFps { get; set; }
    [JsonPropertyName("low1Fps")] public double? Low1Fps { get; set; }
    [JsonPropertyName("low01Fps")] public double? Low01Fps { get; set; }
    [JsonPropertyName("worstMs")] public double? WorstMs { get; set; }
    [JsonPropertyName("stutters")] public int? Stutters { get; set; }
    [JsonPropertyName("seconds")] public double? Seconds { get; set; }
    [JsonPropertyName("date")] public string Date { get; set; } = "";
    [JsonPropertyName("notes")] public string Notes { get; set; } = "";
}

/// <summary>What a pack install put in a game folder, so uninstall can take it out again.</summary>
public class PackInstallRecord
{
    public string Title { get; set; } = "";
    public DateTime InstalledUtc { get; set; }
    public List<string> Extras { get; set; } = new();
    public List<string> Files { get; set; } = new();     // created by the install (relative to the exe folder)
    public List<string> Dirs { get; set; } = new();      // created by the install, deepest first when removed
    public List<string> Backups { get; set; } = new();   // files that existed: saved as <file>.before-pack
}
