using System.ComponentModel;
using System.Runtime.CompilerServices;
using System.Text.Json.Serialization;
using System.Windows.Media;

namespace GlidepathManager.Models;

public abstract class Observable : INotifyPropertyChanged
{
    public event PropertyChangedEventHandler? PropertyChanged;
    protected void OnChanged([CallerMemberName] string? p = null) => PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(p));
    protected bool Set<T>(ref T field, T value, [CallerMemberName] string? p = null)
    {
        if (EqualityComparer<T>.Default.Equals(field, value)) return false;
        field = value;
        OnChanged(p);
        return true;
    }
}

public class RegistryRoot
{
    [JsonPropertyName("version")] public string Version { get; set; } = "0.5.7";
    [JsonPropertyName("games")] public List<ProfileSpec> Games { get; set; } = new();
}

public class ProfileVariant
{
    [JsonPropertyName("label")] public string Label { get; set; } = "";
    [JsonPropertyName("file")] public string File { get; set; } = "";
}

public class ProfileSpec
{
    [JsonPropertyName("id")] public string Id { get; set; } = "";
    [JsonPropertyName("name")] public string Name { get; set; } = "";
    [JsonPropertyName("engine")] public string Engine { get; set; } = "DX12";
    [JsonPropertyName("exeName")] public string ExeName { get; set; } = "";
    [JsonPropertyName("relativeBinDir")] public string RelativeBinDir { get; set; } = "";
    [JsonPropertyName("folderHints")] public List<string> FolderHints { get; set; } = new();
    [JsonPropertyName("proxyDll")] public string ProxyDll { get; set; } = "winmm.dll";
    [JsonPropertyName("defaultProfile")] public string DefaultProfile { get; set; } = "";
    [JsonPropertyName("recipesFile")] public string? RecipesFile { get; set; }
    [JsonPropertyName("githubRepo")] public string? GithubRepo { get; set; }
    [JsonPropertyName("notes")] public string Notes { get; set; } = "";
    /// <summary>What the player has to do for the fixes to work (a game that starts in DirectX 11 by itself), shown on the Overview.</summary>
    [JsonPropertyName("start")] public string? Start { get; set; }
    [JsonPropertyName("steamAppId")] public int? SteamAppId { get; set; }
    /// <summary>The game's pack folder under profiles\ (pack.json, settings, recipe, extras).</summary>
    [JsonPropertyName("pack")] public string? Pack { get; set; }
}

public class CustomGameRecord
{
    public string Id { get; set; } = "";
    public string Name { get; set; } = "";
    public string Engine { get; set; } = "UE5";
    public string ExePath { get; set; } = "";
    public string ProxyDll { get; set; } = "winmm.dll";
}

public class WarmRecord
{
    public string DriverVersion { get; set; } = "";
    public string GpuName { get; set; } = "";
    public int PipelinesBuilt { get; set; }
    public int PipelinesTotal { get; set; }
    public long PipelinesFileSize { get; set; }
    public DateTime WarmedAtUtc { get; set; }
}

public class HardwareInfo
{
    public string CpuName { get; set; } = "Unknown CPU";
    public int LogicalProcessors { get; set; }
    public bool IsDualCcdX3D { get; set; }
    public uint BigL3MB { get; set; }
    public uint SmallL3MB { get; set; }
    public string GpuName { get; set; } = "";
    public string DriverVersion { get; set; } = "unknown";
    public bool IsNvidia => GpuName.Contains("NVIDIA", StringComparison.OrdinalIgnoreCase) || GpuName.Contains("GeForce", StringComparison.OrdinalIgnoreCase);
    /// <summary>The driver as its maker names it: NVIDIA's number is the last five digits of Windows' one (32.0.16.1088 = 610.88).</summary>
    public string DriverName() => DriverName(DriverVersion, GpuName);
    public static string DriverName(string windows, string gpu)
    {
        if (!gpu.Contains("NVIDIA", StringComparison.OrdinalIgnoreCase) && !gpu.Contains("GeForce", StringComparison.OrdinalIgnoreCase)) return windows;
        var p = windows.Split('.');
        // the third part is 10 to 16 so far; AMD has 21030 there and Intel 101 (the number from before the card was changed)
        if (p.Length != 4 || !int.TryParse(p[2], out int c) || !int.TryParse(p[3], out int d) || d > 9999 || c is < 10 or > 19) return windows;
        return $"{c % 10 * 100 + d / 100}.{d % 100:00}";
    }
    public ulong VramMB { get; set; }
    public ulong RamMB { get; set; }
}

public enum InstallState { NotInstalled, UpToDate, UpdateAvailable }
public enum ShaderState { NotRecorded, Ready, NeedsPreparing }

public class GameEntry : Observable
{
    public string Id { get; set; } = "";
    public string Name { get; set; } = "";
    public string Engine { get; set; } = "DX12";
    public bool IsCustom { get; set; }
    public string ExeName { get; set; } = "";
    public string BinDir { get; set; } = "";
    public string ExePath => string.IsNullOrEmpty(BinDir) ? "" : System.IO.Path.Combine(BinDir, ExeName);
    public string ProxyDll { get; set; } = "winmm.dll";
    public ProfileSpec? Spec { get; set; }
    public int? SteamAppId { get; set; }

    /// <summary>Found by the store/folder scan rather than a ready-made profile or a manual add.</summary>
    public bool IsScanned { get; set; }
    public string Store { get; set; } = "";
    /// <summary>D3D12 | D3D11or12 | D3D11 | Vulkan | Unknown</summary>
    public string Api { get; set; } = "Unknown";
    public string AntiCheat { get; set; } = "";
    /// <summary>False when the exe imports neither winmm.dll nor version.dll, so the game may never load Glidepath.</summary>
    public bool ProxyImported { get; set; } = true;

    bool _isHidden;
    public bool IsHidden { get => _isHidden; set { if (Set(ref _isHidden, value)) OnChanged(nameof(HideMenuText)); } }
    public string HideMenuText => IsHidden ? "Show in library" : "Hide from library";

    public bool HasProfile => Spec != null;
    /// <summary>DirectX 12 gets everything, DirectX 11 (0.6.2) the cap, stats and benchmarks; unknown counts as maybe.</summary>
    public bool CanUseGlidepath => Api is "D3D12" or "D3D11or12" or "D3D11" or "Unknown";
    public bool HasAntiCheat => AntiCheat.Length > 0;
    /// <summary>Known to run in DirectX 12 (shown in the library list).</summary>
    public bool IsDx12 => Api is "D3D12" or "D3D11or12";

    public string ApiText => Api switch
    {
        "D3D12" => "DirectX 12",
        "D3D11or12" => "DirectX 11 or 12",
        "D3D11" => "DirectX 11",
        "Vulkan" => "Vulkan",
        "D3D9" => "DirectX 9",
        "OpenGL" => "OpenGL",
        _ => "Graphics API unknown",
    };

    /// <summary>Second line on the cover card.</summary>
    public string CardSubText => Spec != null || IsCustom ? EngineText
        : Engine is "UE5" or "UE4" ? EngineText
        : Engine == "Other" ? ApiText
        : $"{EngineText} · {ApiText}";

    bool _isInstalled;
    public bool IsInstalled { get => _isInstalled; set { if (Set(ref _isInstalled, value)) Status(); } }
    string _installedVersion = "";
    public string InstalledVersion { get => _installedVersion; set { if (Set(ref _installedVersion, value)) Status(); } }
    string _latestVersion = "0.5.7";
    public string LatestVersion { get => _latestVersion; set { if (Set(ref _latestVersion, value)) Status(); } }

    bool _hasPipelinesFile;
    public bool HasPipelinesFile { get => _hasPipelinesFile; set { if (Set(ref _hasPipelinesFile, value)) Status(); } }
    long _pipelinesBytes;
    public long PipelinesBytes { get => _pipelinesBytes; set { if (Set(ref _pipelinesBytes, value)) OnChanged(nameof(PipelinesSizeText)); } }
    bool _hasRecipesInstalled;
    public bool HasRecipesInstalled { get => _hasRecipesInstalled; set { if (Set(ref _hasRecipesInstalled, value)) OnChanged(nameof(RecipesText)); } }
    bool _hasRecipesAvailable;
    public bool HasRecipesAvailable { get => _hasRecipesAvailable; set { if (Set(ref _hasRecipesAvailable, value)) OnChanged(nameof(RecipesText)); } }
    string _cacheDetail = "";
    /// <summary>Why the shaders need preparing (or that they are ready), in plain words.</summary>
    public string CacheDetail { get => _cacheDetail; set { if (Set(ref _cacheDetail, value)) Status(); } }
    bool _needsRebake;
    public bool NeedsRebake { get => _needsRebake; set { if (Set(ref _needsRebake, value)) Status(); } }
    bool _selectedForBatch;
    public bool SelectedForBatch { get => _selectedForBatch; set => Set(ref _selectedForBatch, value); }

    public List<string> Conflicts { get; set; } = new();
    public WarmRecord? LastWarm { get; set; }

    ImageSource? _cover;
    public ImageSource? Cover { get => _cover; set { if (Set(ref _cover, value)) OnChanged(nameof(HasCover)); } }
    public bool HasCover => _cover != null;
    ImageSource? _hero;
    public ImageSource? Hero { get => _hero; set => Set(ref _hero, value); }
    bool _coverLoading;
    public bool CoverLoading { get => _coverLoading; set => Set(ref _coverLoading, value); }

    public string Initials
    {
        get
        {
            var words = Name.Split(new[] { ' ', ':', '-', '_' }, StringSplitOptions.RemoveEmptyEntries)
                            .Where(w => char.IsLetterOrDigit(w[0])).ToList();
            if (words.Count == 0) return "?";
            return string.Concat(words.Take(2).Select(w => char.ToUpperInvariant(w[0])));
        }
    }

    // GLIDEPATH 0.7.9: "Update games" leaves a locked game alone (VersionKeepService)
    bool _isLocked;
    public bool IsLocked { get => _isLocked; set { if (Set(ref _isLocked, value)) { Status(); OnChanged(nameof(LockMenuText)); } } }
    public string LockMenuText => IsLocked ? "Allow updates" : "Keep this version";
    /// <summary>The version "Go back" would bring back; null = nothing to go back to.</summary>
    public string? PreviousVersion { get; set; }
    /// <summary>An older version that isn't locked: what "Update games" offers to update.</summary>
    public bool WantsUpdate => (CanUpdate && !IsLocked) || DllRemoved;   // locked or not, a game an antivirus took it out of has none now
    /// <summary>"Update games" can do something here: an older version, or one an antivirus took away or blocked.</summary>
    public bool CanUpdate => Install == InstallState.UpdateAvailable || DllRemoved;

    bool _dllRemoved;
    /// <summary>Glidepath was in this game and its DLL is gone: most likely an antivirus took it.</summary>
    public bool DllRemoved { get => _dllRemoved; set { if (Set(ref _dllRemoved, value)) Status(); } }

    public InstallState Install => !IsInstalled ? InstallState.NotInstalled
        : string.IsNullOrEmpty(InstalledVersion) || VersionCompare(InstalledVersion, LatestVersion) >= 0 ? InstallState.UpToDate
        : InstallState.UpdateAvailable;

    public string StatusText => Install switch
    {
        InstallState.NotInstalled => !CanUseGlidepath ? $"{ApiText} only" : DllRemoved ? "File removed" : "Not installed",
        _ when IsLocked => string.IsNullOrEmpty(InstalledVersion) ? "Locked" : $"Locked · v{InstalledVersion}",
        InstallState.UpdateAvailable => $"Update available",
        _ => string.IsNullOrEmpty(InstalledVersion) ? "Installed" : $"Installed · v{InstalledVersion}",
    };

    public string StatusLong => Install switch
    {
        InstallState.NotInstalled => DllRemoved ? "Glidepath's file is gone from this game." : "Glidepath is not installed in this game.",
        InstallState.UpdateAvailable when IsLocked => $"Glidepath v{InstalledVersion} is installed and locked. v{LatestVersion} is available.",
        _ when IsLocked => $"Glidepath v{InstalledVersion} is installed and locked.",
        InstallState.UpdateAvailable => $"Glidepath v{InstalledVersion} is installed. v{LatestVersion} is available.",
        _ => string.IsNullOrEmpty(InstalledVersion) ? "Glidepath is installed." : $"Glidepath v{InstalledVersion} is installed and up to date.",
    };

    bool _recordingOutdated;
    /// <summary>The recorded shaders are from another version of the game: Glidepath starts a new recording at its next start.</summary>
    public bool RecordingOutdated { get => _recordingOutdated; set { if (Set(ref _recordingOutdated, value)) Status(); } }
    public ShaderState Shaders => !HasPipelinesFile || RecordingOutdated ? ShaderState.NotRecorded : NeedsRebake ? ShaderState.NeedsPreparing : ShaderState.Ready;

    public string ShaderText => Shaders switch
    {
        ShaderState.NotRecorded => "No shaders recorded yet",
        ShaderState.NeedsPreparing => "Shaders need preparing",
        _ => "Shaders prepared",
    };

    public string PipelinesSizeText => HasPipelinesFile ? $"{PipelinesBytes / (1024.0 * 1024.0):F0} MB" : "None yet";

    public string RecipesText => HasRecipesInstalled ? "Installed"
        : HasRecipesAvailable ? "Available (installed with Glidepath)"
        : "None yet (see Shader recipe below)";

    public string EngineText => Engine switch
    {
        "UE4" => "Unreal Engine 4",
        "UE5" => "Unreal Engine 5",
        "RE Engine" => "RE Engine",
        "DX12" => "DirectX 12",
        "Unity" => "Unity",
        "Other" => "Other engine",
        _ => Engine,
    };

    void Status()
    {
        OnChanged(nameof(Install)); OnChanged(nameof(StatusText)); OnChanged(nameof(StatusLong));
        OnChanged(nameof(Shaders)); OnChanged(nameof(ShaderText));
    }

    public static int VersionCompare(string a, string b)
    {
        Version.TryParse(a, out var va);
        Version.TryParse(b, out var vb);
        if (va == null || vb == null) return string.Compare(a, b, StringComparison.Ordinal);
        return va.CompareTo(vb);
    }
}

/// <summary>A setting row in the editor: the definition plus the value being edited.</summary>
public class SettingRow : Observable
{
    public SettingDef Def { get; }
    public string Original { get; private set; }
    public bool PresentInFile { get; private set; }

    public SettingRow(SettingDef def, string? fileValue)
    {
        Def = def;
        PresentInFile = fileValue != null;
        Original = Normalize(fileValue ?? def.Default);
        _value = Original;
    }

    public string Label => Loc.T(Def.Label);
    public string Info => Loc.T(Def.Info);
    /// <summary>GLIDEPATH 0.7.2: one plain line under the title, always visible.</summary>
    public string Hint => Loc.T(Def.Hint);
    public bool HasHint => Def.Hint.Length > 0;
    /// <summary>A key setting: highlighted, listed first in its group.</summary>
    public bool Essential => Def.Essential;
    public bool IsToggle => Def.Kind == SettingKind.Toggle;
    public bool IsChoice => Def.Kind == SettingKind.Choice;
    public bool IsNumber => Def.Kind == SettingKind.Number;
    public bool IsText => Def.Kind == SettingKind.Text;
    public SettingOption[] Options => Def.Options ?? Array.Empty<SettingOption>();
    public string Unit => Loc.T(Def.Unit);
    public bool Experimental => Def.Experimental;
    public string IniName => $"[{Def.Section}] {Def.Key}";
    public string InfoFooter =>
        Loc.F("{0} · default: {1}", IniName, DefaultLabel) + " · " + Loc.T(Def.LiveReload ? "applies while playing" : "applies at next launch");

    string DefaultLabel => Def.Kind switch
    {
        SettingKind.Toggle => Loc.T(Def.Default == "1" ? "on" : "off"),
        SettingKind.Choice => Options.FirstOrDefault(o => o.Value.Equals(Def.Default, StringComparison.OrdinalIgnoreCase))?.Shown ?? Def.Default,
        _ => string.IsNullOrEmpty(Def.Default) ? Loc.T("empty") : Def.Default,
    };

    string _value;
    public string Value
    {
        get => _value;
        set
        {
            if (Set(ref _value, Normalize(value)))
            {
                OnChanged(nameof(IsOn)); OnChanged(nameof(SelectedOption)); OnChanged(nameof(IsDirty)); OnChanged(nameof(NumberError));
            }
        }
    }

    public bool IsOn
    {
        get => _value == "1";
        set => Value = value ? "1" : "0";
    }

    public SettingOption? SelectedOption
    {
        get => Options.FirstOrDefault(o => o.Value.Equals(_value, StringComparison.OrdinalIgnoreCase))
               ?? (Options.Length > 0 && _value.Length == 0 ? Options[0] : null);
        set { if (value != null) Value = value.Value; }
    }

    public string NumberError
    {
        get
        {
            if (!IsNumber) return "";
            if (!int.TryParse(_value, out int n)) return "Enter a whole number";
            if (Def.MinOn > 0 && n != 0 && (n < Def.MinOn || n > Def.Max)) return $"Allowed: 0, or {Def.MinOn}–{Def.Max}";
            if (n < Def.Min || n > Def.Max) return $"Allowed: {Def.Min}–{Def.Max}";
            return "";
        }
    }

    public bool IsValid => NumberError.Length == 0;
    public bool IsDirty => !string.Equals(_value, Original, StringComparison.OrdinalIgnoreCase);

    public void Reload(string? fileValue)
    {
        PresentInFile = fileValue != null;
        Original = Normalize(fileValue ?? Def.Default);
        _value = Original;
        OnChanged(nameof(Value)); OnChanged(nameof(IsOn)); OnChanged(nameof(SelectedOption)); OnChanged(nameof(IsDirty)); OnChanged(nameof(NumberError));
    }

    string Normalize(string v)
    {
        v = (v ?? "").Trim();
        int semi = v.IndexOf(';');
        if (semi >= 0) v = v[..semi].Trim();
        if (Def.Kind == SettingKind.Toggle)
            return v == "1" || v.Equals("true", StringComparison.OrdinalIgnoreCase) || v.Equals("on", StringComparison.OrdinalIgnoreCase) ? "1"
                 : int.TryParse(v, out int n) && n != 0 ? "1" : "0";
        if (Def.Kind == SettingKind.Choice && Def.Key.Equals("CacheCores", StringComparison.OrdinalIgnoreCase))
            return v.Equals("auto", StringComparison.OrdinalIgnoreCase) ? "auto"
                 : v.Equals("pin", StringComparison.OrdinalIgnoreCase) ? "pin" : v.Equals("split", StringComparison.OrdinalIgnoreCase) ? "split"   // set by hand in the ini: kept
                 : v == "1" || v.Equals("on", StringComparison.OrdinalIgnoreCase) || v.Equals("true", StringComparison.OrdinalIgnoreCase) ? "1" : "0";
        return v;
    }
}

public class SettingGroupView : Observable
{
    public SettingGroup Group { get; }
    public List<SettingRow> Rows { get; }
    /// <summary>The fine-tuning settings: behind a heading that starts closed, open when one of them has an unsaved change.</summary>
    public List<SettingRow> FineRows { get; }
    public SettingGroupView(SettingGroup g, List<SettingRow> rows, List<SettingRow> fine) { Group = g; Rows = rows; FineRows = fine; }
    public bool HasFine => FineRows.Count > 0;
    public bool FineOpen => FineRows.Any(r => r.IsDirty);
    public string FineHeader => Loc.F("Fine-tuning ({0})", FineRows.Count);
    public string Title => Loc.T(Group.Title);
    public string Glyph => Group.Glyph;
    public string Summary => Loc.T(Group.Summary);
}

public class StatsWindow
{
    public int WindowIndex { get; set; }
    public string Period => $"{(WindowIndex - 1) * 30 / 60}:{(WindowIndex - 1) * 30 % 60:00} – {WindowIndex * 30 / 60}:{WindowIndex * 30 % 60:00}";
    public int Frames { get; set; }
    public double AvgMs { get; set; }
    public double Fps => AvgMs > 0 ? 1000.0 / AvgMs : 0;
    public double WorstMs { get; set; }
    public int Hitches { get; set; }
    public int Creates { get; set; }
    public double CreateMs { get; set; }
    public double ResidencyWaitMs { get; set; }
    public int Pipelines { get; set; }
    public int VramMB { get; set; }
    public int VramBudgetMB { get; set; }
    public string VramText => VramBudgetMB > 0 ? $"{VramMB / 1024.0:F1} / {VramBudgetMB / 1024.0:F1} GB" : $"{VramMB} MB";
}

/// <summary>A CAUSE line ([Diagnostics] Diagnose): what one stutter was, named while the game ran.</summary>
public class CauseEvent
{
    public double FrameMs { get; set; }
    public double AtSec { get; set; }
    public string Kind { get; set; } = "";      // loading, asset, shader, shaderbg, screen, memory, driver, unknown
    public string Confidence { get; set; } = "";
    public string Subject { get; set; } = "";
    public string Detail { get; set; } = "";
    public bool FirstTime => Detail.StartsWith("built for the first time");
}

public class HitchEvent
{
    public double FrameMs { get; set; }
    public int Creates { get; set; }
    public int Committed { get; set; }
    public int Suballocated { get; set; }
    public int Placed { get; set; }
    public double CreateMs { get; set; }
    public double ResidencyWaitMs { get; set; }
    public int Pipelines { get; set; }
    public double PipelinesMs { get; set; }
    public string TopThreads { get; set; } = "";
    public double EndTimeSec { get; set; }
    public double CreateMB { get; set; }
    public double KmtWaitMs { get; set; }
    public bool FixOn { get; set; } = true;
    public string When => $"{(int)EndTimeSec / 60}:{(int)EndTimeSec % 60:00}";

    /// <summary>The most likely cause, in plain words, from what the frame spent its time on.</summary>
    public string Cause
    {
        get
        {
            if (PipelinesMs >= Math.Max(10, ResidencyWaitMs) && PipelinesMs > CreateMs) return Loc.T("Shader building");
            if (ResidencyWaitMs >= 10 || CreateMs >= 10) return Loc.T("Graphics memory requests");
            if (Creates > 50) return Loc.T("Graphics memory requests");
            return Loc.T("Other (game's own work)");
        }
    }
}

public class LogSummary
{
    public bool HasLog { get; set; }
    public string LogPath { get; set; } = "";
    public DateTime LogTime { get; set; }
    public string VersionLine { get; set; } = "";
    public string ParsedVersion { get; set; } = "";
    public string GpuLine { get; set; } = "";
    public string CacheCoresLine { get; set; } = "";
    public string ShadersLine { get; set; } = "";
    public string AheadLine { get; set; } = "";
    public string SubSummaryLine { get; set; } = "";
    public double OverallAvgMs { get; set; }
    public double OverallWorstMs { get; set; }
    public int TotalHitches { get; set; }
    public int TotalFrames { get; set; }
    public int ShadersAsked { get; set; }
    public int ShadersServed { get; set; }
    public int ShadersCompiled { get; set; }
    public int ShadersNewToFile { get; set; }
    /// <summary>Every hitch in the log, in order (TopHitches keeps only the worst).</summary>
    public List<HitchEvent> AllHitches { get; set; } = new();
    public List<CauseEvent> Causes { get; set; } = new();
    /// <summary>"SUB left with the game" counts: kind → number of requests the pool didn't take.</summary>
    public Dictionary<string, int> LeftWithGame { get; set; } = new(StringComparer.OrdinalIgnoreCase);
    /// <summary>Requests that fell back to the driver because a pool hit its size limit.</summary>
    public int FellBackAtCap { get; set; }
    /// <summary>True when the game asked for D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT (0x800 / 0x1800) resources.</summary>
    public bool HasNotResidentFlags { get; set; }
    /// <summary>True when the log shows Unreal Engine thread names (RenderThread, RHIThread, GameThread).</summary>
    public bool SawUeThreads { get; set; }
    /// <summary>Average stand-in shader compile wait (ms) and skipped draw count when [Shaders] Async = 1.</summary>
    public int StandInsAvgMs { get; set; }
    public int StandInsDrawsSkipped { get; set; }
    public int MaxSystemRamSpillMB { get; set; }
    public int MaxVramMB { get; set; }
    public int VramBudgetMB { get; set; }
    public string DisplayLine { get; set; } = "";
    public bool PreloadDone { get; set; }
    public int Marks { get; set; }
    public int CrashCount { get; set; }
    public List<string> CrashFiles { get; set; } = new();
    public List<StatsWindow> StatsWindows { get; set; } = new();
    public List<HitchEvent> TopHitches { get; set; } = new();
    public double SessionSeconds => StatsWindows.Count * 30;
}

public class AppSettings
{
    public string SteamGridDbKey { get; set; } = "";
    public string Theme { get; set; } = "System";   // System | Light | Dark
    /// <summary>GLIDEPATH 0.7.2: app language code (Loc.Languages), "auto" = the Windows display language.</summary>
    public string Language { get; set; } = "auto";
    public List<string> ExtraLibraryFolders { get; set; } = new();
    /// <summary>Game ids the user hid from the library.</summary>
    public List<string> HiddenGames { get; set; } = new();
    /// <summary>dx12 | all | installed | hidden</summary>
    public string LibraryFilter { get; set; } = "dx12";
    public bool CheckForUpdates { get; set; } = true;
    /// <summary>Graphics driver seen at the last start, to offer preparing shaders after an update.</summary>
    public string LastDriverVersion { get; set; } = "";
    /// <summary>The Settings, Sessions, Shaders and Game info tabs of a game's page are shown.</summary>
    public bool ShowAdvanced { get; set; }
    /// <summary>Name put on game packs the player exports (empty = none).</summary>
    public string PackAuthor { get; set; } = "";
}
