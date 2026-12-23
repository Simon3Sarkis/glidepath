using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.CompilerServices;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Media;
using System.Windows.Threading;
using GlidepathManager.Models;
using GlidepathManager.Services;
using Microsoft.Win32;

namespace GlidepathManager;

public partial class MainWindow : Window, INotifyPropertyChanged
{
    private readonly AppPaths _paths = new();
    private readonly GameDiscoveryService _discovery;
    private readonly IniService _ini;
    private readonly PrecompileService _precompile;
    private readonly AppSettingsService _settings;
    private readonly CoverService _covers;
    private readonly UpdateService _updates;
    private ReleaseInfo? _release;
    private bool _scanning;

    private RegistryRoot _registry = new();
    private HardwareInfo _hw = new();
    private Dictionary<string, WarmRecord> _warm = new(StringComparer.OrdinalIgnoreCase);
    private List<GameEntry> _games = new();
    private GameEntry? _game;
    private List<SettingRow> _rows = new();
    // Streaming and memory clean-up card (Unreal Engine games)
    private bool _engineLoading;
    private bool _engineOrigEnabled;
    private List<string> _engineOrigLines = new();
    private string _engineOrigFolder = "";
    private CancellationTokenSource? _prepareCts;
    private readonly DispatcherTimer _toastTimer = new() { Interval = TimeSpan.FromSeconds(5) };

    public event PropertyChangedEventHandler? PropertyChanged;
    void OnChanged([CallerMemberName] string? p = null) => PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(p));

    double _cardWidth = 180, _coverHeight = 258;
    public double CardWidth { get => _cardWidth; set { _cardWidth = value; OnChanged(); } }
    public double CoverHeight { get => _coverHeight; set { _coverHeight = value; OnChanged(); } }

    public MainWindow()
    {
        InitializeComponent();
        Loc.Attach(this);
        DataContext = this;
        _settings = ((App)Application.Current).Settings;
        _discovery = new GameDiscoveryService(_paths);
        _ini = new IniService(_paths);
        _precompile = new PrecompileService(_paths);
        _covers = new CoverService(_paths, () => _settings.Current.SteamGridDbKey);
        _updates = new UpdateService(_paths);
        foreach (var chip in new[] { FilterDx12, FilterInstalled, FilterHidden })
            chip.IsChecked = (string)chip.Tag == _settings.Current.LibraryFilter;
        if (FilterBar.Children.OfType<RadioButton>().All(c => c.IsChecked != true)) FilterDx12.IsChecked = true;
        _toastTimer.Tick += (_, _) => { _toastTimer.Stop(); Toast.Visibility = Visibility.Collapsed; };
        Loaded += async (_, _) => await StartAsync();
        Closing += MainWindow_Closing;
        Activated += Window_Activated;
    }

    // ------------------------------------------------------------------ startup / library

    async Task StartAsync()
    {
        _registry = _discovery.LoadRegistry();
        _warm = _precompile.LoadWarmRecords();
        _hw = await HardwareService.DetectAsync(_paths.PrecompileExe);
        TxtHardware.Text = Loc.T(HardwareLine());
        _precompile.CleanStage();
        await RescanAsync();
        CheckDriverChange();
        _started = true;

        string[] args = Environment.GetCommandLineArgs();
        int u = Array.IndexOf(args, "--updated-from");
        if (u >= 0)
        {
            int older = _games.Count(g => g.WantsUpdate);   // locked games are meant to stay
            if (older == 0) ShowToast($"Updated to Glidepath {UpdateService.CurrentVersion}.");
            else
            {
                // stays up until dismissed: the games still run the older Glidepath
                _release = null;
                TxtUpdateTitle.Text = Loc.T($"Updated to Glidepath {UpdateService.CurrentVersion}");
                TxtUpdateBody.Text = older == 1
                    ? Loc.T("1 game still uses the older version. Update it now; your settings in each game are kept.")
                    : Loc.F("{0} games still use the older version. Update them now; your settings in each game are kept.", older);
                BtnUpdateNow.Content = Loc.T(older == 1 ? "Update 1 game" : $"Update {older} games");
                BtnUpdateNow.IsEnabled = BtnUpdateLater.IsEnabled = true;
                ProgUpdate.Visibility = Visibility.Collapsed;
                UpdateBanner.Visibility = Visibility.Visible;
            }
        }
        else if (_settings.Current.CheckForUpdates)
            await CheckForUpdateAsync(quiet: true);
    }

    string HardwareLine()
    {
        var parts = new List<string>();
        if (!string.IsNullOrEmpty(_hw.GpuName))
            parts.Add($"{_hw.GpuName}" + (_hw.VramMB > 0 ? $" ({_hw.VramMB / 1024.0:F0} GB)" : "") +
                      (_hw.DriverVersion != "unknown" ? " · " + Loc.F("driver {0}", _hw.DriverName()) : ""));
        parts.Add(_hw.IsDualCcdX3D ? Loc.F("{0} (extra V-Cache on one die)", _hw.CpuName) : _hw.CpuName);
        return string.Join("   ·   ", parts);
    }

    /// <summary>
    /// The graphics card and driver, read again: a driver can be installed while this window is open. True when the driver or card
    /// is another one now; every game's shader state is then looked at again.
    /// </summary>
    async Task<bool> RefreshHardwareAsync()
    {
        if (_hwReading) return false;
        _hwReading = true;
        try
        {
            var now = await HardwareService.DetectAsync(_paths.PrecompileExe);
            _hwReadAt = DateTime.UtcNow;
            if (now.DriverVersion == "unknown" || (now.DriverVersion == _hw.DriverVersion && now.GpuName == _hw.GpuName)) return false;   // no answer while a driver is being installed
            _hw = now;
            TxtHardware.Text = Loc.T(HardwareLine());
            var warm = new Dictionary<string, WarmRecord>(_warm, StringComparer.OrdinalIgnoreCase);
            var games = _games.ToList();
            await Task.Run(() => { foreach (var g in games) _discovery.RefreshGameStatus(g, now, warm); });
            return true;
        }
        catch { return false; }
        finally { _hwReading = false; }
    }
    bool _hwReading;
    DateTime _hwReadAt = DateTime.UtcNow;

    /// <summary>Back in this window: what the last session left behind, and a graphics driver installed meanwhile.</summary>
    async void Window_Activated(object? sender, EventArgs e)
    {
        if (!_started) return;
        BackFromGame();
        if (_prepareCts == null && DateTime.UtcNow - _hwReadAt > TimeSpan.FromSeconds(30) && await RefreshHardwareAsync())
        {
            CheckDriverChange();
            if (_game != null) RefreshShaderTab();
        }
    }
    bool _started;
    (DateTime, DateTime, bool) _pageStamp;
    System.Windows.Threading.DispatcherTimer? _gameEnds;

    void BackFromGame()
    {
        _gameEnds?.Stop();
        if (!IsActive || _game is not { } g || GamePage.Visibility != Visibility.Visible) return;
        var stamp = SessionStamp(g);
        if (stamp == _pageStamp) return;
        if (StutterTestService.IsRunning(g))
        {
            // its window is gone, but the game needs a moment to end (or it goes on behind this window): look again
            if (_gameEnds == null)
            {
                _gameEnds = new() { Interval = TimeSpan.FromSeconds(2) };
                _gameEnds.Tick += (_, _) => BackFromGame();
            }
            _gameEnds.Start();
            return;
        }
        _pageStamp = stamp;
        _discovery.RefreshGameStatus(g, _hw, _warm);
        CheckCrashAfterOptimize(g);
        TxtGameSub.Text = $"{Loc.T(g.CardSubText)}   ·   {Loc.T(g.StatusLong)}";
        RefreshSafeBanner();
        RefreshMainButtons();
        RefreshSession();
        RefreshShaderTab();
        RefreshLibraryHeader();
    }

    /// <summary>Changes when the game was played, or its Glidepath files changed, since the page was filled.</summary>
    static (DateTime, DateTime, bool) SessionStamp(GameEntry g) =>
        (File.GetLastWriteTimeUtc(Path.Combine(g.BinDir, "glidepath.log")), File.GetLastWriteTimeUtc(SafeModeService.StatePath(g)),
         VersionKeepService.CurrentDll(g) != null);

    async Task RescanAsync()
    {
        TxtLibrarySub.Text = Loc.T("Looking for games…");
        if (_started && _prepareCts == null) await RefreshHardwareAsync();
        var extra = _settings.Current.ExtraLibraryFolders.ToList();
        _scanning = true;
        var scanProgress = new Progress<string>(t => TxtLibrarySub.Text = Loc.T(t));
        var warmCopy = new Dictionary<string, WarmRecord>(_warm, StringComparer.OrdinalIgnoreCase);   // the scan runs while shader preparing may add to _warm
        try { _games = await Task.Run(() => _discovery.DiscoverGames(_registry, _hw, warmCopy, extra, scanProgress)); }
        finally { _scanning = false; }
        // the game that is open now, which may not be the one from before the search
        string? keep = GamePage.Visibility == Visibility.Visible ? _game?.Id : null;
        bool unsaved = keep != null && (_rows.Any(r => r.IsDirty) || EngineDirty);
        int at = keep == null ? -1 : _games.FindIndex(g => g.Id == keep);
        if (unsaved && at >= 0) _games[at] = _game!;   // its page stays as it is, with what was typed
        var hidden = new HashSet<string>(_settings.Current.HiddenGames, StringComparer.OrdinalIgnoreCase);
        foreach (var g in _games) g.IsHidden = hidden.Contains(g.Id);
        ApplyFilter();
        RefreshLibraryHeader();
        GridBatch.ItemsSource = null;
        var withShaders = _games.Where(CanPrepare).ToList();
        foreach (var g in withShaders) g.SelectedForBatch = g.NeedsRebake;
        GridBatch.ItemsSource = withShaders;
        TxtBatchEmpty.Visibility = withShaders.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
        if (at >= 0 && !unsaved) ShowGame(_games[at], askToSave: false);
        foreach (var g in _games.Where(IsDx12Visible)) _ = _covers.LoadAsync(g);
    }

    static bool IsDx12Visible(GameEntry g) => g.IsDx12 || g.IsInstalled || g.HasProfile || g.IsCustom;   // what the player added is always shown

    void RefreshLibraryHeader()
    {
        int installed = _games.Count(g => g.IsInstalled);
        int updates = _games.Count(g => g.WantsUpdate);
        int totalDx12 = _games.Count(IsDx12Visible);
        int dx12 = _games.Count(g => !g.IsHidden && IsDx12Visible(g));
        TxtLibrarySub.Text = Loc.T(totalDx12 == 0 ? "No DirectX 12 games found."
            : (dx12 == 1 ? $"1 DirectX 12 game · Glidepath installed in {installed}" : $"{dx12} DirectX 12 games · Glidepath installed in {installed}"));
        FilterDx12.Content = Loc.T($"DirectX 12 ({dx12})");
        FilterInstalled.Content = Loc.T($"Glidepath installed ({_games.Count(g => g.IsInstalled && !g.IsHidden)})");
        int hiddenCount = _games.Count(g => g.IsHidden && IsDx12Visible(g));
        FilterHidden.Content = Loc.T($"Hidden ({hiddenCount})");
        FilterHidden.Visibility = hiddenCount > 0 || FilterHidden.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
        BtnUpdateAll.Visibility = updates > 0 ? Visibility.Visible : Visibility.Collapsed;
        TxtUpdateAll.Text = Loc.T(updates == 1 ? "Update 1 game" : $"Update {updates} games");
        EmptyLibrary.Visibility = totalDx12 == 0 ? Visibility.Visible : Visibility.Collapsed;
    }

    void ApplyFilter()
    {
        string q = TxtSearch.Text.Trim();
        SearchHint.Visibility = q.Length == 0 ? Visibility.Visible : Visibility.Collapsed;
        string filter = FilterBar.Children.OfType<RadioButton>().FirstOrDefault(c => c.IsChecked == true)?.Tag as string ?? "dx12";
        IEnumerable<GameEntry> shown = filter switch
        {
            "hidden" => _games.Where(g => g.IsHidden && IsDx12Visible(g)),
            "installed" => _games.Where(g => !g.IsHidden && g.IsInstalled),
            _ => _games.Where(g => !g.IsHidden && IsDx12Visible(g)),
        };
        // ready-made setups and installed games first, then the rest by name
        shown = shown.OrderByDescending(g => g.IsInstalled || g.HasProfile).ThenBy(g => g.Name, StringComparer.CurrentCultureIgnoreCase);
        var list = q.Length == 0 ? shown.ToList()
            : shown.Where(g => g.Name.Contains(q, StringComparison.CurrentCultureIgnoreCase) ||
                               g.EngineText.Contains(q, StringComparison.CurrentCultureIgnoreCase) ||
                               g.Store.Contains(q, StringComparison.CurrentCultureIgnoreCase)).ToList();
        GameGrid.ItemsSource = list;
        int totalDx12 = _games.Count(IsDx12Visible);
        if (totalDx12 > 0 && list.Count == 0 && q.Length > 0)
        {
            EmptyLibrary.Visibility = Visibility.Visible;
            TxtEmptyTitle.Text = Loc.T($"No games match “{q}”");
        }
        else
        {
            EmptyLibrary.Visibility = !_scanning && list.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
            TxtEmptyTitle.Text = Loc.T(totalDx12 == 0 ? "No DirectX 12 games found" : "No games in this list");
        }
    }

    void TxtSearch_TextChanged(object sender, TextChangedEventArgs e) => ApplyFilter();

    void Filter_Checked(object sender, RoutedEventArgs e)
    {
        if (!IsLoaded || sender is not RadioButton { Tag: string tag }) return;
        _settings.Current.LibraryFilter = tag;
        try { _settings.Save(); } catch { }
        ApplyFilter();
        RefreshLibraryHeader();
    }

    void CardMenuHide_Click(object sender, RoutedEventArgs e)
    {
        if (Tagged(sender) is { } g) ToggleHidden(g);
    }

    void ToggleHidden(GameEntry g)
    {
        g.IsHidden = !g.IsHidden;
        _settings.Current.HiddenGames.RemoveAll(id => string.Equals(id, g.Id, StringComparison.OrdinalIgnoreCase));
        if (g.IsHidden) _settings.Current.HiddenGames.Add(g.Id);
        try { _settings.Save(); } catch { }
        ApplyFilter();
        RefreshLibraryHeader();
        ShowToast(g.IsHidden ? $"{g.Name} hidden. Find it under “Hidden”." : $"{g.Name} is back in the library.");
    }
    async void Rescan_Click(object sender, RoutedEventArgs e)
    {
        if (GamePage.Visibility == Visibility.Visible && !ConfirmLeave()) return;   // the page is filled again from the file
        await RescanAsync();
        CheckDriverChange();
        ShowToast("Looked for games again.");
    }

    // ------------------------------------------------------------------ navigation

    enum Page { Library, Game, Shaders, Check }

    void ShowPage(Page p)
    {
        LibraryPage.Visibility = p == Page.Library ? Visibility.Visible : Visibility.Collapsed;
        GamePage.Visibility = p == Page.Game ? Visibility.Visible : Visibility.Collapsed;
        ShadersPage.Visibility = p == Page.Shaders ? Visibility.Visible : Visibility.Collapsed;
        CheckPage.Visibility = p == Page.Check ? Visibility.Visible : Visibility.Collapsed;
        BtnBack.Visibility = p == Page.Game ? Visibility.Visible : Visibility.Collapsed;
        TxtSearch.Parent.SetValue(VisibilityProperty, p == Page.Library ? Visibility.Visible : Visibility.Hidden);
        Title = p == Page.Game && _game != null ? $"{_game.Name} – Glidepath" : "Glidepath";
        UpdateLayoutForSize();
    }

    void NavLibrary_Checked(object sender, RoutedEventArgs e)
    {
        if (!IsLoaded) return;
        if (GamePage.Visibility == Visibility.Visible && !ConfirmLeave()) { NavShaders.IsChecked = false; return; }
        ShowPage(Page.Library);
    }

    void NavShaders_Checked(object sender, RoutedEventArgs e)
    {
        if (GamePage.Visibility == Visibility.Visible && !ConfirmLeave()) { NavLibrary.IsChecked = true; return; }
        ShowPage(Page.Shaders);
    }

    void NavCheck_Checked(object sender, RoutedEventArgs e)
    {
        if (GamePage.Visibility == Visibility.Visible && !ConfirmLeave()) { NavLibrary.IsChecked = true; return; }
        ShowPage(Page.Check);
        RunChecks();
    }

    void RunCheck_Click(object sender, RoutedEventArgs e) { RunChecks(); ShowToast("Checked again."); }

    async void RunChecks()
    {
        var hw = _hw;
        var games = _games.ToList();
        ListChecks.ItemsSource = await Task.Run(() => SystemCheckService.Run(hw, games));
    }

    void OpenCheck_Click(object sender, RoutedEventArgs e)
    {
        if ((sender as FrameworkElement)?.Tag is not string target) return;
        try { Process.Start(new ProcessStartInfo(target) { UseShellExecute = true }); }
        catch (Exception ex) { ShowError("Couldn't open it: " + ex.Message); }
    }

    void Back_Click(object sender, RoutedEventArgs e)
    {
        if (!ConfirmLeave()) return;
        NavLibrary.IsChecked = true;
        ShowPage(Page.Library);
    }

    void GameCard_Click(object sender, RoutedEventArgs e)
    {
        if ((sender as FrameworkElement)?.Tag is GameEntry g) ShowGame(g, askToSave: true);
    }

    /// <summary>Unsaved changes: ask. False = stay where we are.</summary>
    bool ConfirmLeave()
    {
        if (!_rows.Any(r => r.IsDirty) && !EngineDirty) return true;
        var answer = Loc.Box(this, $"Save your changes to {_game?.Name}'s settings?", "Unsaved changes",
                                     MessageBoxButton.YesNoCancel, MessageBoxImage.Question);
        if (answer == MessageBoxResult.Cancel) return false;
        if (answer == MessageBoxResult.Yes) return SaveSettings();
        foreach (var r in _rows) r.Value = r.Original;
        RevertEngineCard();
        return true;
    }

    void MainWindow_Closing(object? sender, CancelEventArgs e)
    {
        if (!ConfirmLeave()) e.Cancel = true;
        else _prepareCts?.Cancel();
    }

    // ------------------------------------------------------------------ game page

    void ShowGame(GameEntry g, bool askToSave)
    {
        if (askToSave && _game != g && !ConfirmLeave()) return;
        if (_game != g)
        {
            OptimizeCard.Visibility = Visibility.Collapsed; _optimizeBackup = null;
            _advancedNow = false;
        }
        bool otherGame = _game != g;
        _game = g;
        _discovery.RefreshGameStatus(g, _hw, _warm);
        _pageStamp = SessionStamp(g);

        TxtGameTitle.Text = Loc.T(g.Name);
        TxtGameSub.Text = $"{Loc.T(g.CardSubText)}   ·   {Loc.T(g.StatusLong)}";
        HeroInitials.Text = Loc.T(g.Initials);
        UpdateArt();
        g.PropertyChanged -= Game_PropertyChanged;
        g.PropertyChanged += Game_PropertyChanged;

        RefreshVersionButtons();
        MenuUninstall.IsEnabled = g.IsInstalled || g.DllRemoved;
        MenuRemoveGame.Header = Loc.T(g.IsCustom ? "Remove from library" : g.HideMenuText);
        ConflictList.ItemsSource = Warnings(g);
        CheckCrashAfterOptimize(g);
        NotInstalledNote.Visibility = g.IsInstalled ? Visibility.Collapsed : Visibility.Visible;

        // GLIDEPATH 0.7.6: the first one is the game's essentials (a game without a tested setup: shader caching only).
        // Switching everything off is the Overview's switch.
        _variants = g.Spec is { DefaultProfile.Length: > 0 } spec
            ? new List<ProfileVariant> { new() { Label = "Tested setup (recommended)", File = spec.DefaultProfile } }
            : new List<ProfileVariant>
            {
                new() { Label = "Essentials (recommended)", File = CleanupService.EssentialsFile },
                new() { Label = "Unreal Engine game (more fixes)", File = "Generic-UE5.ini" },
                new() { Label = "Other DirectX 12 game (more fixes)", File = "Generic-DX12.ini" },
            };
        _defaultVariant = _variants[0];
        RefreshSetupCard();
        RefreshStutterTestCard();

        LoadSettings();
        RefreshSafeBanner();
        ApplyAdvanced();
        if (otherGame) ShowOverviewSession(null, null, false, 0);
        RefreshSession();
        RefreshShaderTab();
        _tunePreview = null;
        RefreshBench();
        FillDetails();

        if (GamePage.Visibility != Visibility.Visible) GameTabs.SelectedIndex = 0;
        GameScroll.ScrollToTop();
        NavLibrary.IsChecked = true;
        ShowPage(Page.Game);
    }

    static List<string> Warnings(GameEntry g)
    {
        var list = new List<string>();
        if (!g.CanUseGlidepath)
            list.Add($"This game uses {g.ApiText}. Glidepath works in DirectX 11 and 12 games, so it won't do anything here.");
        else if (g.Api == "D3D11")
            list.Add("This game uses DirectX 11. Glidepath's stutter fixes are for DirectX 12, so here it gives the frame rate cap, frame times and benchmarks, the stats panel and the short frame queue.");
        else if (g.Api == "D3D11or12")
            list.Add("This game can run in DirectX 11 or 12. Glidepath's stutter fixes work only when it runs in DirectX 12 (check the game's graphics settings or launch options); in DirectX 11 you get the frame rate cap, stats and benchmarks.");
        if (g.HasAntiCheat)
            list.Add($"This game uses {g.AntiCheat}. Anti-cheat may stop Glidepath from loading, and adding files to an online game can get your account banned. Only use it where the game allows mods, such as offline modes.");
        if ((g.IsScanned || g.IsCustom) && !g.ProxyImported)
            list.Add($"This game's program doesn't load winmm.dll, version.dll, dinput8.dll or dxgi.dll, the names Glidepath can use. It may never start Glidepath. Check for a glidepath.log in the game folder after playing.");
        if (!IniService.PathWorks(g.BinDir))
            list.Add("The game's folder has letters in its name that Windows' older file functions can't read, and Glidepath's DLL uses those. It may not find its settings there. Move the game to a folder with plain letters if Glidepath does nothing.");
        list.AddRange(g.Conflicts);
        return list;
    }

    void Game_PropertyChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (sender == _game && (e.PropertyName == nameof(GameEntry.Cover) || e.PropertyName == nameof(GameEntry.Hero))) UpdateArt();
    }

    void UpdateArt()
    {
        if (_game == null) return;
        HeroCoverBrush.ImageSource = _game.Cover;
        HeroBrush.ImageSource = _game.Hero ?? _game.Cover;
        HeroArt.Effect = _game.Hero == null && _game.Cover != null ? new System.Windows.Media.Effects.BlurEffect { Radius = 40 } : null;
        HeroBrush.AlignmentY = _game.Hero != null ? AlignmentY.Top : AlignmentY.Center;
    }

    void FillDetails()
    {
        var g = _game!;
        DetailsGrid.Children.Clear();
        DetailsGrid.RowDefinitions.Clear();
        var rows = new List<(string, string)>
        {
            ("Game folder", g.BinDir),
            ("Game program", g.ExeName),
            ("Glidepath file", Loc.F("{0} (the game loads it as a Windows DLL of that name)", g.ProxyDll)),
            ("Engine", g.EngineText),
            ("Graphics", g.ApiText),
            ("Found in", string.IsNullOrEmpty(g.Store) ? Loc.T(g.IsCustom ? "Added by you" : "Game folder") : g.Store),
            ("Anti-cheat", g.HasAntiCheat ? g.AntiCheat : Loc.T("None found")),
            ("Installed version", string.IsNullOrEmpty(g.InstalledVersion) ? Loc.T(g.IsInstalled ? "unknown" : "not installed") : "v" + g.InstalledVersion),
            ("Newest version", "v" + g.LatestVersion),
            ("Steam app ID", g.SteamAppId?.ToString() ?? Loc.T("not a Steam game (or not found)")),
        };
        if (!string.IsNullOrEmpty(g.Spec?.Notes)) rows.Add(("Notes", Loc.T(g.Spec!.Notes)));
        if (!string.IsNullOrEmpty(g.Spec?.GithubRepo)) rows.Add(("Project page", $"https://github.com/{g.Spec!.GithubRepo}"));
        for (int i = 0; i < rows.Count; i++)
        {
            DetailsGrid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            var label = new TextBlock { Text = Loc.T(rows[i].Item1), Style = (Style)FindResource("CaptionText"), Margin = new Thickness(0, 6, 16, 6) };
            var value = new TextBox
            {
                Text = rows[i].Item2, IsReadOnly = true, BorderThickness = new Thickness(0), Background = Brushes.Transparent,
                TextWrapping = TextWrapping.Wrap, Padding = new Thickness(0), Margin = new Thickness(0, 6, 0, 6), FontSize = 14,
            };
            value.SetResourceReference(ForegroundProperty, "TextFillColorPrimaryBrush");
            Grid.SetRow(label, i); Grid.SetRow(value, i); Grid.SetColumn(value, 1);
            DetailsGrid.Children.Add(label); DetailsGrid.Children.Add(value);
        }
    }

    // ------------------------------------------------------------------ settings editor

    void LoadSettings()
    {
        var g = _game!;
        string iniPath = IniService.IniPath(g);
        string source = File.Exists(iniPath) ? iniPath : _ini.TemplateFor(g, SelectedSetupFile);
        var values = IniService.Read(source);
        foreach (var r in _rows) r.PropertyChanged -= Row_PropertyChanged;
        bool isUe = g.Engine.StartsWith("UE");
        _rows = SettingCatalog.All
            .Where(d => isUe || !d.Section.Equals("UE", StringComparison.OrdinalIgnoreCase))
            .Select(d => new SettingRow(d, values.TryGetValue($"{d.Section}:{d.Key}", out var v) ? v : null))
            .ToList();
        foreach (var r in _rows) r.PropertyChanged += Row_PropertyChanged;
        LoadEngineCard(values, source);
        BuildSettingGroups();
        UpdateSaveBar();
    }

    // ------------------------------------------------------------------ streaming and memory clean-up

    sealed record EnginePresetItem(string Id, string Label, IReadOnlyList<string>? Lines)
    {
        public override string ToString() => Label;
    }

    void LoadEngineCard(Dictionary<string, string> values, string source)
    {
        var g = _game!;
        bool isUe = g.Engine.StartsWith("UE") || EngineTweaksService.FindUeRootAndProject(g.BinDir) != null;
        EngineCard.Visibility = isUe ? Visibility.Visible : Visibility.Collapsed;
        if (!isUe) return;

        _engineLoading = true;
        _engineOrigEnabled = values.TryGetValue("UE:Enabled", out var en) && en.Trim() != "0";   // 0.7.6: off unless the ini turns it on
        _engineOrigLines = EngineTweaksService.ReadSection(source, EngineTweaksService.Section);
        _engineOrigFolder = values.TryGetValue("UE:ConfigFolder", out var cf) ? cf.Trim() : "";

        var rec = EngineTweaksService.RecommendedFor(_hw);
        string Mark(EnginePreset p) => p == rec ? $"{p.Label} · recommended for this PC" : p.Label;
        var items = new List<EnginePresetItem> { new("off", "Off (don't change Engine.ini)", null) };
        // a game with its own tested block keeps it as a choice
        string tpl = _ini.TemplateFor(g, SelectedVariant?.File);
        var gameLines = g.HasProfile ? EngineTweaksService.ReadSection(tpl, EngineTweaksService.Section) : new List<string>();
        if (gameLines.Count > 0)
        {
            items.Add(new("game", $"{g.Name}'s own settings (from its setup)", gameLines));
            // a card with less memory than the setup was made for: the same settings without the bigger pools
            var fit = EngineTweaksService.FitToCard(gameLines, _hw);
            if (!EngineTweaksService.SameSettings(fit, gameLines)) items.Add(new("gamefit", $"{g.Name}'s own settings, sized for this PC", fit));
        }
        items.Add(new(rec.Id, Mark(rec), rec.Lines));
        var other = rec == EngineTweaksService.HighEnd ? EngineTweaksService.AnyPc : EngineTweaksService.HighEnd;
        items.Add(new(other.Id, Mark(other), other.Lines));

        EnginePresetItem current;
        if (!_engineOrigEnabled || _engineOrigLines.Count == 0) current = items[0];
        else current = items.FirstOrDefault(i => i.Lines != null && EngineTweaksService.SameSettings(i.Lines, _engineOrigLines))
                       ?? AddCustom(items);
        CmbEnginePreset.ItemsSource = items;
        CmbEnginePreset.SelectedItem = current;
        TxtEngineLines.Text = string.Join(Environment.NewLine, _engineOrigLines.Count > 0 ? _engineOrigLines : (IEnumerable<string>)rec.Lines);
        TxtEngineBad.Visibility = Visibility.Collapsed;
        _engineLoading = false;
        ShowEnginePresetInfo();
    }

    static EnginePresetItem AddCustom(List<EnginePresetItem> items)
    {
        var c = items.FirstOrDefault(i => i.Id == "custom");
        if (c == null) { c = new("custom", "Custom (edited by you)", null); items.Add(c); }
        return c;
    }

    void ShowEnginePresetInfo()
    {
        if (_game == null || CmbEnginePreset.SelectedItem is not EnginePresetItem item) return;
        TxtEnginePresetInfo.Text = Loc.T(item.Id switch
        {
            "off" => "Glidepath leaves the game's Engine.ini as it is.",
            "game" => "The engine settings tested for this game.",
            "gamefit" => "The engine settings tested for this game, without the bigger memory pools: this graphics card has less memory than they need.",
            "custom" => "Your own list of engine settings (below).",
            "highend" => EngineTweaksService.HighEnd.Summary,
            _ => EngineTweaksService.AnyPc.Summary,
        });
        if (item.Id == "highend" && !EngineTweaksService.IsHighEndPc(_hw))
            TxtEnginePresetInfo.Text += $" This PC has {_hw.VramMB / 1024.0:F0} GB of video memory and {_hw.RamMB / 1024.0:F0} GB of RAM, so “Any PC” is the safer choice.";
        var (folder, shown, found) = EngineTweaksService.FindConfigFolder(_game);
        string useFolder = _engineOrigFolder.Length > 0 ? _engineOrigFolder : folder;
        TxtEngineFolder.Text = Loc.T(item.Id == "off" ? ""
            : _engineOrigFolder.Length > 0 ? $"Game's settings folder: {useFolder} (from glidepath.ini)"
            : found ? $"Game's settings folder: {shown}"
            : $"The game hasn't saved settings yet. Glidepath will use {shown}; if the settings don't take, start the game once and save here again.");
    }

    void EnginePreset_Changed(object sender, SelectionChangedEventArgs e)
    {
        if (_engineLoading || CmbEnginePreset.SelectedItem is not EnginePresetItem item) return;
        if (item.Lines != null)
        {
            _engineLoading = true;
            TxtEngineLines.Text = string.Join(Environment.NewLine, item.Lines);
            TxtEngineBad.Visibility = Visibility.Collapsed;
            _engineLoading = false;
        }
        ShowEnginePresetInfo();
        UpdateSaveBar();
    }

    void EngineLines_Changed(object sender, TextChangedEventArgs e)
    {
        if (_engineLoading || !IsLoaded) return;
        var lines = EngineTweaksService.ParseText(TxtEngineLines.Text, out var bad);
        TxtEngineBad.Text = Loc.T(bad.Count == 0 ? "" : $"Not a setting (left out): {string.Join(", ", bad.Take(3))}{(bad.Count > 3 ? " …" : "")}");
        TxtEngineBad.Visibility = bad.Count == 0 ? Visibility.Collapsed : Visibility.Visible;
        var items = (List<EnginePresetItem>)CmbEnginePreset.ItemsSource;
        var match = items.FirstOrDefault(i => i.Lines != null && EngineTweaksService.SameSettings(i.Lines, lines));
        _engineLoading = true;
        if (match != null) CmbEnginePreset.SelectedItem = match;
        else
        {
            var custom = AddCustom(items);
            CmbEnginePreset.ItemsSource = null;
            CmbEnginePreset.ItemsSource = items;
            CmbEnginePreset.SelectedItem = custom;
        }
        _engineLoading = false;
        ShowEnginePresetInfo();
        UpdateSaveBar();
    }

    /// <summary>Puts these engine settings in the card: as the choice they belong to, or as a custom set.</summary>
    void SelectEngineLines(IReadOnlyList<string> lines)
    {
        if (CmbEnginePreset.ItemsSource is not List<EnginePresetItem> items) return;
        _engineLoading = true;
        var pick = items.FirstOrDefault(i => i.Lines != null && EngineTweaksService.SameSettings(i.Lines, lines)) ?? AddCustom(items);
        CmbEnginePreset.ItemsSource = null;
        CmbEnginePreset.ItemsSource = items;
        CmbEnginePreset.SelectedItem = pick;
        TxtEngineLines.Text = string.Join(Environment.NewLine, lines);
        TxtEngineBad.Visibility = Visibility.Collapsed;
        _engineLoading = false;
        ShowEnginePresetInfo();
        UpdateSaveBar();
    }

    (bool enabled, List<string> lines) EngineCurrent()
    {
        bool enabled = CmbEnginePreset.SelectedItem is EnginePresetItem { Id: not "off" };
        return (enabled, EngineTweaksService.ParseText(TxtEngineLines.Text, out _));
    }

    bool EngineDirty
    {
        get
        {
            if (_game == null || EngineCard.Visibility != Visibility.Visible || CmbEnginePreset.SelectedItem == null) return false;
            var (enabled, lines) = EngineCurrent();
            if (enabled != _engineOrigEnabled) return true;
            return enabled && !EngineTweaksService.SameSettings(lines, _engineOrigLines);
        }
    }

    void SaveEngineCard()
    {
        if (!EngineDirty) return;
        var (enabled, lines) = EngineCurrent();
        var changes = new List<(string, string, string)> { ("UE", "Enabled", enabled ? "1" : "0") };
        if (enabled && _engineOrigFolder.Length == 0)
            changes.Add(("UE", "ConfigFolder", EngineTweaksService.FindConfigFolder(_game!).folder));
        _ini.Write(_game!, changes, SelectedSetupFile);
        if (enabled)
            _ini.ReplaceSection(_game!, EngineTweaksService.Section,
                new[] { "; Set in Glidepath Manager (Streaming and memory clean-up). One Unreal console variable per line;",
                        "; the game writes them into its Engine.ini each time it starts." }.Concat(lines));
    }

    void BuildSettingGroups()
    {
        // key settings first; the fine-tuning ones are behind their own heading, closed
        SettingGroupView Make(string id)
        {
            var group = SettingCatalog.Groups.First(x => x.Id == id);
            var rows = _rows.Where(r => r.Def.Group == id).OrderBy(r => r.Def.Essential ? 0 : 1).ToList();
            return new SettingGroupView(group, rows.Where(r => !r.Def.Advanced).ToList(), rows.Where(r => r.Def.Advanced).ToList());
        }
        var left = new[] { Make(SettingCatalog.GMemory), Make(SettingCatalog.GPerf) }.Where(v => v.Rows.Count + v.FineRows.Count > 0).ToList();
        var right = new[] { Make(SettingCatalog.GShaders), Make(SettingCatalog.GOverlay), Make(SettingCatalog.GTrouble) }.Where(v => v.Rows.Count + v.FineRows.Count > 0).ToList();
        SettingsLeft.ItemsSource = left;
        SettingsRight.ItemsSource = right;
    }

    void Row_PropertyChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (e.PropertyName is nameof(SettingRow.IsDirty) or nameof(SettingRow.NumberError)) UpdateSaveBar();
    }

    void UpdateSaveBar()
    {
        int dirty = _rows.Count(r => r.IsDirty) + (EngineDirty ? 1 : 0);
        bool valid = _rows.All(r => r.IsValid);
        SaveBar.Visibility = dirty > 0 ? Visibility.Visible : Visibility.Collapsed;
        TxtSaveBar.Text = Loc.T(dirty == 1 ? "1 unsaved change" : $"{dirty} unsaved changes");
        bool liveOnly = !EngineDirty && _rows.Where(r => r.IsDirty).All(r => r.Def.LiveReload);
        TxtSaveBarSub.Text = Loc.T(!valid ? "Fix the highlighted value before saving."
            : _game?.IsInstalled != true ? "Saved into the game's folder; used once Glidepath is installed."
            : liveOnly ? "These apply right away, even while the game is running."
            : "Applies the next time you start the game.");
        BtnSave.IsEnabled = valid;
    }

    void Save_Click(object sender, RoutedEventArgs e) { if (SaveSettings()) ShowToast("Settings saved."); }

    bool SaveSettings()
    {
        if (_game == null) return true;
        if (!_rows.All(r => r.IsValid)) { ShowToast("Fix the highlighted value first.", error: true); return false; }
        try
        {
            var changes = _rows.Where(r => r.IsDirty).Select(r => (r.Def.Section, r.Def.Key, r.Value)).ToList();
            if (changes.Count > 0) _ini.Write(_game, changes, SelectedSetupFile);
            SaveEngineCard();
            var values = IniService.Read(IniService.IniPath(_game));
            foreach (var r in _rows) r.Reload(values.TryGetValue($"{r.Def.Section}:{r.Def.Key}", out var v) ? v : null);
            LoadEngineCard(values, IniService.IniPath(_game));
            UpdateSaveBar();
            RefreshSafeBanner();   // changed settings end safe mode
            RefreshOverview();
            return true;
        }
        catch (UnauthorizedAccessException)
        {
            ShowError("Couldn't save: Windows didn't allow writing to the game's folder. Try running Glidepath as administrator.");
            return false;
        }
        catch (Exception ex) { ShowError("Couldn't save the settings: " + ex.Message); return false; }
    }

    void Discard_Click(object sender, RoutedEventArgs e)
    {
        foreach (var r in _rows) r.Value = r.Original;
        RevertEngineCard();
        BuildSettingGroups();
        UpdateSaveBar();
    }

    void RevertEngineCard()
    {
        if (_game == null || EngineCard.Visibility != Visibility.Visible) return;
        string iniPath = IniService.IniPath(_game);
        string source = File.Exists(iniPath) ? iniPath : _ini.TemplateFor(_game, SelectedSetupFile);
        LoadEngineCard(IniService.Read(source), source);
    }

    /// <summary>
    /// A setup is made for this Glidepath: a game that still has an older one gets the new DLL with it (an old DLL may not know the
    /// settings, or crash on them: CONTROL Resonant did). The old one is saved for "Go back". False = locked, and the player said no.
    /// </summary>
    bool BringUpToDate(GameEntry g)
    {
        if (g.Install != InstallState.UpdateAvailable) return true;
        if (g.IsLocked && !ConfirmUnlock(g)) return false;
        _ini.InstallOrUpdate(g, null, overwriteIni: false, evenIfLocked: true);
        return true;
    }

    /// <summary>The player locked this game's Glidepath, and that DLL isn't there any more (an antivirus took it).</summary>
    static bool LockedButGone(GameEntry g) => VersionKeepService.IsLocked(g) && VersionKeepService.CurrentDll(g) == null;

    bool ConfirmOtherVersion(GameEntry g)
    {
        string was = VersionKeepService.LockedVersion(g);
        return was.Length == 0 || was == g.LatestVersion ||
               Loc.Box(this, Loc.F("{0} was locked to Glidepath {1}, because it runs well with it. That file is gone; this app has version {2}.\n\nInstall {2} instead?", g.Name, was, g.LatestVersion),
                       "Keep this version", MessageBoxButton.YesNo, MessageBoxImage.Question) == MessageBoxResult.Yes;
    }

    /// <summary>The game is locked to the version it has: only with the player's yes.</summary>
    bool ConfirmUnlock(GameEntry g) =>
        Loc.Box(this, Loc.F("{0} is locked to the Glidepath version it has now, because it runs well.\n\nReplace it with v{1} anyway? The version it has now is saved, so you can go back.", g.Name, g.LatestVersion),
                "Keep this version", MessageBoxButton.YesNo, MessageBoxImage.Question) == MessageBoxResult.Yes;

    void UseSetup_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        if (SelectedPack != null) { InstallPack(keepSettings: false); return; }
        if (!_game.IsInstalled) { Install_Click(sender, e); return; }
        if (SelectedVariant is not ProfileVariant v) return;
        string src = _ini.TemplateFor(_game, v.File);
        if (!File.Exists(src)) { ShowError($"The setup file {v.File} is missing from the profiles folder."); return; }
        if (!ConfirmLeave()) return;   // unsaved changes would be gone, and missing from the copy that is kept
        if (File.Exists(IniService.IniPath(_game)) &&
            Loc.Box(this, Loc.F("Replace {0}'s settings with “{1}”?\n\nYour current settings are kept, so you can put them back from the ⋯ menu.", _game.Name, Loc.T(v.Label)),
                            "Use this setup", MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        try
        {
            if (!BringUpToDate(_game)) return;
            string ini = IniService.IniPath(_game);
            IniService.KeepBeforeSetup(ini);
            File.Copy(src, ini, true);
            bool sized = OptimizerService.FitNewSettings(_ini, _game, _hw) > 0;
            ShowGame(_game, askToSave: false);
            RefreshLibraryHeader();
            ShowToast(sized ? Loc.F("Now using “{0}”, with its memory use sized for your graphics card ({1} GB).", Loc.T(v.Label), $"{_hw.VramMB / 1024.0:F0}")
                    : Loc.F("Now using “{0}”.", Loc.T(v.Label)));
        }
        catch (Exception ex) { ShowError("Couldn't change the setup: ", ex); }
    }

    // ------------------------------------------------------------------ (!) explanations

    void Info_Click(object sender, RoutedEventArgs e)
    {
        if (sender is not Button b) return;
        if (b.Tag is SettingRow r) { InfoTitle.Text = Loc.T(r.Label); InfoBody.Text = Loc.T(r.Info); InfoFooter.Text = Loc.T(r.InfoFooter); }
        else if (b.Tag is string s)
        {
            var parts = s.Split('|');
            InfoTitle.Text = Loc.T(parts[0]);
            InfoBody.Text = Loc.T(parts.Length > 1 ? parts[1] : "");
            InfoFooter.Text = Loc.T(parts.Length > 2 ? parts[2] : "");
        }
        else return;
        InfoFooter.Visibility = InfoFooter.Text.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        if (b.ToolTip is ToolTip tt) tt.IsOpen = false;
        InfoPopup.PlacementTarget = b;
        InfoPopup.IsOpen = true;
    }

    // ------------------------------------------------------------------ install / uninstall / play

    /// <summary>Before a first install, whichever button starts it: a game with anti-cheat, or one Glidepath does nothing in.</summary>
    bool ConfirmRisk(GameEntry g)
    {
        if (g.IsInstalled || (g.CanUseGlidepath && !g.HasAntiCheat)) return true;
        string why = !g.CanUseGlidepath ? $"{g.Name} uses {g.ApiText}, so Glidepath won't do anything in it."
                                        : $"{g.Name} uses {g.AntiCheat}. Using mods online can get your account banned.";
        return Loc.Box(this, why + "\n\nInstall Glidepath anyway?", "Install Glidepath", MessageBoxButton.OKCancel, MessageBoxImage.Warning) == MessageBoxResult.OK;
    }

    void Install_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        // the chosen setup is a pack: install the whole of it (its fixes and recipes too), not a ready-made setup in its place
        if (!_game.IsInstalled && SelectedPack != null) { InstallPack(keepSettings: true); return; }
        if (!ConfirmRisk(_game)) return;
        if ((_rows.Any(r => r.IsDirty) || EngineDirty) && !SaveSettings()) return;
        try
        {
            bool wasInstalled = _game.IsInstalled;
            if (_game.IsLocked && _ini.WouldReplace(_game) && !ConfirmUnlock(_game)) return;
            bool lockedGone = LockedButGone(_game);
            if (lockedGone && !ConfirmOtherVersion(_game)) return;
            string? setup = SelectedVariant?.File;
            _ini.InstallOrUpdate(_game, setup, overwriteIni: !File.Exists(IniService.IniPath(_game)), evenIfLocked: true);
            if (lockedGone) VersionKeepService.SetLocked(_game, true);   // locked still, now to this version
            // a first install: the setup's memory use sized for this card; what the player set before installing stays
            bool sized = !wasInstalled && OptimizerService.FitNewSettings(_ini, _game, _hw, _ini.TemplateFor(_game, setup)) > 0;
            ShowGame(_game, askToSave: false);
            RefreshLibraryHeader();
            ShowToast(wasInstalled ? $"Glidepath updated in {_game.Name}. Your settings were kept."
                    : sized ? Loc.F("Glidepath installed in {0}, with its memory use sized for your graphics card ({1} GB). Start the game to use it.", _game.Name, $"{_hw.VramMB / 1024.0:F0}")
                    : $"Glidepath installed in {_game.Name}. Start the game to use it.");
        }
        catch (UnauthorizedAccessException)
        {
            ShowError("Windows didn't allow copying into the game's folder. Close the game if it's running, or run Glidepath as administrator.");
        }
        catch (IOException ex) when (ex.HResult == unchecked((int)0x80070020))
        {
            ShowError("The game is running, so its files are in use. Close the game and try again.");
        }
        catch (Exception ex) { ShowError(ex.Message); }
    }

    async void UpdateAll_Click(object sender, RoutedEventArgs e)
    {
        // GLIDEPATH 0.7.9: the player picks the games; locked ones start unticked
        var w = new UpdateGamesWindow(_games.Where(g => g.CanUpdate)) { Owner = this };
        if (w.ShowDialog() != true) return;
        // putting it back into a game is an install: the same question as there (anti-cheat)
        var list = w.Chosen.Where(g => !g.DllRemoved || ConfirmRisk(g)).ToList();
        if (list.Count == 0) return;
        var errors = new List<string>();
        BtnUpdateAll.IsEnabled = false;
        try
        {
            for (int i = 0; i < list.Count; i++)
            {
                var g = list[i];
                TxtLibrarySub.Text = Loc.F("Updating {0} ({1} of {2})…", g.Name, i + 1, list.Count);
                try { await Task.Run(() => _ini.InstallOrUpdate(g, null, overwriteIni: false, evenIfLocked: true)); }   // ticked by hand when locked
                catch (Exception ex)
                {
                    errors.Add($"{g.Name}: {Loc.T(ex.Message)}");
                    if (AntivirusService.Blocked(ex)) break;   // it would say the same about every game
                }
            }
        }
        finally { BtnUpdateAll.IsEnabled = true; }
        await RescanAsync();
        if (errors.Count == 0) ShowToast(list.Count == 1 ? "1 game updated. Settings were kept." : $"{list.Count} games updated. Settings were kept.");
        else ShowError("Some games couldn't be updated:\n\n" + string.Join("\n", errors));
    }

    // ------------------------------------------------------------------ keep a version, go back (0.7.9)

    void RefreshVersionButtons()
    {
        if (_game == null) return;
        bool dll = _game.IsInstalled || _game.IsLocked;   // a locked DLL without its glidepath.ini can still be unlocked
        BtnLock.Visibility = dll && Advanced ? Visibility.Visible : Visibility.Collapsed;
        MenuLock.Visibility = dll ? Visibility.Visible : Visibility.Collapsed;
        MenuLock.IsChecked = _game.IsLocked;
        MenuGoBack.Visibility = _game.PreviousVersion != null ? Visibility.Visible : Visibility.Collapsed;
        IcoLock.Text = _game.IsLocked ? "\uE72E" : "\uE785";
        TxtLock.Text = Loc.T(_game.IsLocked ? "Locked" : "Keep this version");
        BtnLock.ToolTip = Loc.T(_game.IsLocked
            ? "“Update games” leaves this game alone. Click to allow updates again."
            : "Locks the Glidepath version this game has now, so “Update games” leaves it alone. Use it when the game runs well.");
        BtnGoBack.Visibility = _game.PreviousVersion != null && Advanced ? Visibility.Visible : Visibility.Collapsed;
        TxtGoBack.Text = Loc.T(string.IsNullOrEmpty(_game.PreviousVersion) || _game.PreviousVersion == _game.InstalledVersion
            ? "Go back to the previous version" : $"Go back to v{_game.PreviousVersion}");
    }

    void Lock_Click(object sender, RoutedEventArgs e) { if (_game != null) ToggleLock(_game); }
    void CardMenuLock_Click(object sender, RoutedEventArgs e) { if (Tagged(sender) is { } g) ToggleLock(g); }

    void ToggleLock(GameEntry g)
    {
        try
        {
            VersionKeepService.SetLocked(g, !g.IsLocked);
            g.IsLocked = !g.IsLocked;
        }
        catch (Exception ex) { ShowError(ex.Message); return; }
        if (_game == g)
        {
            RefreshVersionButtons();
            RefreshMainButtons();
            TxtGameSub.Text = $"{Loc.T(g.CardSubText)}   ·   {Loc.T(g.StatusLong)}";
        }
        RefreshLibraryHeader();
        ShowToast(g.IsLocked ? Loc.F("{0} keeps its Glidepath version.", g.Name) : Loc.F("{0} can be updated again.", g.Name));
    }

    void GoBack_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        if (VersionKeepService.Previous(_game) is not { } p) { ShowGame(_game, askToSave: true); return; }
        if (!ConfirmLeave()) return;
        if (Loc.Box(this, Loc.F("Bring back the Glidepath version {0} had before its last update?\n\nVersion: v{1}, saved {2}. The settings it had then come back too; today's are kept as glidepath.ini.before-go-back. The game is then locked, so “Update games” leaves it alone.",
                                _game.Name, p.Version, Loc.Date(p.Saved)),
                    "Go back to the previous version", MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        try
        {
            VersionKeepService.GoBack(_game);
            foreach (var r in _rows) r.Value = r.Original;
            ShowGame(_game, askToSave: false);
            RefreshLibraryHeader();
            ShowToast(Loc.F("{0} is back on its earlier Glidepath version, and locked.", _game.Name));
        }
        catch (IOException ex) when (ex.HResult == unchecked((int)0x80070020))
        {
            ShowError("The game is running, so its files are in use. Close the game and try again.");
        }
        catch (Exception ex) { ShowError(ex.Message); }
    }

    void Uninstall_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        string kept = _game.HasPipelinesFile ? $"\n\nRemembered shaders ({_game.PipelinesSizeText}) are kept, so they're ready if you install it again." : "";
        if (Loc.Box(this, $"Remove Glidepath from {_game.Name}?\n\nThis deletes its DLL, settings and logs from the game's folder.{kept}",
                            "Uninstall Glidepath", MessageBoxButton.OKCancel, MessageBoxImage.Warning) != MessageBoxResult.OK) return;
        try
        {
            CleanupService.RemoveEngineLines(_game);   // 0.7.6: before glidepath.ini (which names the lines) goes
            _ini.Uninstall(_game, deletePipelinesCache: false);
            var packRec = Packs.Record(_game);
            if (packRec != null && (packRec.Files.Count + packRec.Dirs.Count + packRec.Backups.Count) > 0 &&
                Loc.Box(this, $"Also remove the fixes the game pack added ({string.Join(", ", packRec.Extras)})?", "Uninstall Glidepath",
                                MessageBoxButton.YesNo, MessageBoxImage.Question) == MessageBoxResult.Yes)
                Packs.RemoveExtras(_game);
            foreach (var r in _rows) r.Value = r.Original;
            ShowGame(_game, askToSave: false);
            RefreshLibraryHeader();
            ShowToast($"Glidepath removed from {_game.Name}.");
        }
        catch (Exception ex) { ShowError("Couldn't uninstall: " + ex.Message + "\n\nIf the game is running, close it first."); }
    }

    // GLIDEPATH 0.7.6: everything Glidepath added to the game goes, the DLL stays (with everything off)
    void ClearEverything_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        bool stays = VersionKeepService.CurrentDll(_game) != null;
        if (Loc.Box(this, stays
                    ? Loc.F("Clear everything Glidepath added to {0}?\n\nThis deletes its settings, remembered shaders, recipes, logs and game pack add-ons, and takes its lines out of the game's Engine.ini. Glidepath stays installed but switched off; the switch on the Overview brings the game's own setup back.", _game.Name)
                    : Loc.F("Delete everything Glidepath left in {0}'s folder?\n\nThis deletes its settings, remembered shaders, recipes, logs and game pack add-ons, and takes its lines out of the game's Engine.ini.", _game.Name),
                    "Clear everything", MessageBoxButton.OKCancel, MessageBoxImage.Warning) != MessageBoxResult.OK) return;
        try
        {
            CleanupService.ClearEverything(_game, Packs, _paths.ProfilesDir);
            foreach (var r in _rows) r.Value = r.Original;
            ShowGame(_game, askToSave: false);
            RefreshLibraryHeader();
            ShowToast(stays ? Loc.F("Cleared. Glidepath is still in {0}, switched off.", _game.Name) : Loc.F("Cleared. Nothing of Glidepath is left in {0}.", _game.Name));
        }
        catch (Exception ex) { ShowError(Loc.F("Couldn't clear everything: {0}\n\nIf the game is running, close it first.", ex.Message)); }
    }

    void Play_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        if (_prepareCts != null)
        {
            // building shaders takes nearly the whole processor: the game would stutter
            if (Loc.Box(this, "Shaders are being prepared, and that takes nearly the whole processor.\n\nStop preparing and start the game? What is finished stays finished.", "Prepare shaders now",
                        MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
            _prepareCts?.Cancel();
        }
        try
        {
            if (_game.SteamAppId is int id)
                Process.Start(new ProcessStartInfo($"steam://rungameid/{id}") { UseShellExecute = true });
            else
                Process.Start(new ProcessStartInfo(_game.ExePath) { WorkingDirectory = _game.BinDir, UseShellExecute = true });
            ShowToast($"Starting {_game.Name}…");
        }
        catch (Exception ex) { ShowError("Couldn't start the game: " + ex.Message); }
    }

    void OpenFolder_Click(object sender, RoutedEventArgs e) { if (_game != null) OpenFolder(_game); }

    static void OpenFolder(GameEntry g)
    {
        if (Directory.Exists(g.BinDir)) Process.Start(new ProcessStartInfo("explorer.exe", $"\"{g.BinDir}\"") { UseShellExecute = true });
    }

    void More_Click(object sender, RoutedEventArgs e)
    {
        MenuOldSettings.Visibility = _game != null && File.Exists(IniService.IniPath(_game) + ".before-pack") ? Visibility.Visible : Visibility.Collapsed;
        MenuExport.Visibility = _game != null && File.Exists(Path.Combine(_game.BinDir, "glidepath.log")) ? Visibility.Visible : Visibility.Collapsed;
        MoreMenu.PlacementTarget = BtnMore;
        MoreMenu.Placement = PlacementMode.Bottom;
        MoreMenu.IsOpen = true;
    }

    void OpenIni_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        string p = IniService.IniPath(_game);
        if (File.Exists(p)) Process.Start(new ProcessStartInfo("notepad.exe", $"\"{p}\"") { UseShellExecute = true });
        else ShowToast("There's no glidepath.ini yet. Install Glidepath or save a setting first.", error: true);
    }

    void OpenLog_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        string p = Path.Combine(_game.BinDir, "glidepath.log");
        if (File.Exists(p)) Process.Start(new ProcessStartInfo("notepad.exe", $"\"{p}\"") { UseShellExecute = true });
        else ShowToast("There's no log yet. Play the game once with Glidepath installed.", error: true);
    }

    void RemoveGame_Click(object sender, RoutedEventArgs e)
    {
        if (_game is { IsCustom: false } shown)   // found by the scan: hide it (it would only be found again)
        {
            bool hiding = !shown.IsHidden;
            if (hiding && !ConfirmLeave()) return;
            ToggleHidden(shown);
            if (hiding) { _rows.Clear(); _game = null; ShowPage(Page.Library); }
            else MenuRemoveGame.Header = shown.HideMenuText;
            return;
        }
        if (_game is not { IsCustom: true } g) return;
        if (Loc.Box(this, $"Remove {g.Name} from the library?\n\nNothing in the game's folder is changed.", "Remove from library",
                            MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        var list = _discovery.LoadCustomGames();
        list.RemoveAll(c => c.Id == g.Id);
        _discovery.SaveCustomGames(list);
        _rows.Clear();
        _game = null;
        ShowPage(Page.Library);
        _ = RescanAsync();
    }

    // ------------------------------------------------------------------ covers

    void ChooseCover_Click(object sender, RoutedEventArgs e) { if (_game != null) ChooseCover(_game); }
    async void RefreshCover_Click(object sender, RoutedEventArgs e) { if (_game != null) await RefreshCover(_game); }
    void CardMenuOpen_Click(object sender, RoutedEventArgs e) { if (Tagged(sender) is { } g) ShowGame(g, askToSave: true); }
    void CardMenuFolder_Click(object sender, RoutedEventArgs e) { if (Tagged(sender) is { } g) OpenFolder(g); }
    void CardMenuCover_Click(object sender, RoutedEventArgs e) { if (Tagged(sender) is { } g) ChooseCover(g); }
    async void CardMenuRefreshCover_Click(object sender, RoutedEventArgs e) { if (Tagged(sender) is { } g) await RefreshCover(g); }
    static GameEntry? Tagged(object sender) => (sender as FrameworkElement)?.Tag as GameEntry;

    void ChooseCover(GameEntry g)
    {
        var dlg = new OpenFileDialog { Title = $"Choose a cover picture for {g.Name}", Filter = "Pictures|*.jpg;*.jpeg;*.png;*.webp;*.bmp" };
        if (dlg.ShowDialog(this) != true) return;
        try { _covers.SetCustomCover(g, dlg.FileName); ShowToast("Cover changed."); }
        catch (Exception ex) { ShowError("Couldn't use that picture: " + ex.Message); }
    }

    async Task RefreshCover(GameEntry g)
    {
        _covers.ClearCustomCover(g);
        g.Cover = null; g.Hero = null;
        await _covers.LoadAsync(g, force: true);
        if (g.Cover != null) ShowToast("Cover art downloaded.");
        else ShowToast(string.IsNullOrWhiteSpace(_settings.Current.SteamGridDbKey)
            ? "No cover found. Add a SteamGridDB key in app settings, or right-click the game to choose a picture."
            : "No cover found for this game.", error: true);
    }

    // ------------------------------------------------------------------ last session

    void RefreshLog_Click(object sender, RoutedEventArgs e) { RefreshSession(); ShowToast("Log read again."); }

    async void RefreshSession()
    {
        var g = _game;
        if (g == null) return;
        int stutterMs = int.TryParse(_rows.FirstOrDefault(r => r.Def.Key == "HitchMs")?.Original, out int h) ? h : 20;

        if (_sessions.Count > 0 && !_sessions[0].FramesPath.StartsWith(g.BinDir, StringComparison.OrdinalIgnoreCase)) _sessions = new();   // not another game's list meanwhile
        // the log and the newest recorded session (frame times) are read off the window's thread: both can be large
        var (s, sessions, newest, fs) = await Task.Run(() =>
        {
            var log = LogParserService.Parse(g.BinDir);
            var list = SessionService.List(g);
            foreach (var f in list) f.Label = SessionService.Describe(f);
            SessionData? nw = null;
            FrameStats? st = null;
            if (list.Count > 0)
            {
                try { nw = LoadSession(list[0]); st = SessionService.Compute(nw, stutterMs); }
                catch { nw = null; }
                if (st != null && st.Frames < 30) { nw = null; st = null; }
            }
            return (log, list, nw, st);
        });
        if (_game != g) return;   // another game was opened meanwhile
        _sessions = sessions;

        bool hasLog = s.HasLog && s.StatsWindows.Count > 0;
        bool has = hasLog || fs != null;
        NoSession.Visibility = has ? Visibility.Collapsed : Visibility.Visible;
        SessionPanel.Visibility = has ? Visibility.Visible : Visibility.Collapsed;
        TxtSessionWhen.Text = Loc.T(fs != null ? $"From the session that started {Loc.Date(newest!.File.Start)} · {fs.Seconds / 60:F0} min measured"
            : s.HasLog ? $"From the session that ended {Loc.Date(s.LogTime)} · about {Math.Max(1, s.SessionSeconds / 60):F0} min played" : "");
        if (!has) { ShowOverviewSession(s, null, false, stutterMs); GridHitches.ItemsSource = null; GridStats.ItemsSource = null; FrameGraphView.SetData(null, stutterMs); return; }
        FillWhy(s, newest);
        ShowOverviewSession(s, fs, true, stutterMs);

        if (fs != null)
        {
            KpiFps.Text = Loc.T($"{fs.AvgFps:F0} FPS");
            KpiFpsSub.Text = Loc.T($"{1000.0 / fs.AvgFps:F1} ms per frame on average");
            KpiLow.Text = Loc.T($"{fs.Low1Fps:F0} FPS");
            KpiLowSub.Text = Loc.T($"0.1% low {fs.Low01Fps:F0} FPS");
            KpiWorst.Text = Loc.T($"{fs.WorstMs:F0} ms");
            KpiWorstSub.Text = Loc.T(fs.WorstMs < 34 ? "Hard to notice" : fs.WorstMs < 100 ? "A small hitch" : "A clear hitch") +
                               (fs.LoadingPauses == 1 ? " · " + Loc.T("1 loading pause left out")
                                : fs.LoadingPauses > 1 ? " · " + Loc.F("{0} loading pauses left out", fs.LoadingPauses) : "");
            KpiHitches.Text = Loc.T($"{fs.Stutters:N0}");
            KpiHitchesSub.Text = Loc.T($"frames over {stutterMs} ms · {fs.StuttersPerMin:F1} per minute");
        }
        else
        {
            KpiFps.Text = Loc.T(s.OverallAvgMs > 0 ? $"{1000.0 / s.OverallAvgMs:F0} FPS" : "–");
            KpiFpsSub.Text = Loc.T(s.OverallAvgMs > 0 ? $"{s.OverallAvgMs:F1} ms per frame on average" : "");
            KpiLow.Text = Loc.T("–");
            KpiLowSub.Text = Loc.T("Recorded from Glidepath 0.6 on");
            KpiWorst.Text = Loc.T($"{s.OverallWorstMs:F0} ms");
            KpiWorstSub.Text = Loc.T(s.OverallWorstMs < 34 ? "Hard to notice" : s.OverallWorstMs < 100 ? "A small hitch" : "A clear hitch (often a loading screen)");
            KpiHitches.Text = Loc.T($"{s.TotalHitches:N0}");
            double perMin = s.SessionSeconds > 0 ? s.TotalHitches / (s.SessionSeconds / 60.0) : 0;
            KpiHitchesSub.Text = Loc.T($"frames over {stutterMs} ms · {perMin:F1} per minute");
        }
        if (s.ShadersAsked > 0)
        {
            KpiShaders.Text = Loc.T($"{100.0 * s.ShadersServed / s.ShadersAsked:F0}%");
            KpiShadersSub.Text = Loc.F("{0} of {1} requests", $"{s.ShadersServed:N0}", $"{s.ShadersAsked:N0}");
        }
        else { KpiShaders.Text = Loc.T("–"); KpiShadersSub.Text = Loc.T("The game didn't ask for any"); }

        FrameGraphView.SetData(newest, stutterMs);
        FrameGraphView.Visibility = newest != null ? Visibility.Visible : Visibility.Collapsed;
        TxtGraphNote.Text = Loc.T(newest != null ? "Lower is smoother. Point at the graph to read the values."
            : "No frame times for this session. They're recorded from Glidepath 0.6 on (Record frame times, in Logging and troubleshooting).");

        GridHitches.ItemsSource = hasLog ? s.TopHitches : null;
        GridStats.ItemsSource = hasLog ? s.StatsWindows : null;
        FillCompare(stutterMs);
    }

    // ------------------------------------------------------------------ why it stuttered

    Dictionary<string, string> CurrentIniValues()
    {
        var g = _game!;
        string iniPath = IniService.IniPath(g);
        return IniService.Read(File.Exists(iniPath) ? iniPath : _ini.TemplateFor(g, SelectedSetupFile));
    }

    /// <summary>What the game's tested setup says; null when it has none.</summary>
    Dictionary<string, string>? TestedSettings(GameEntry g) => g.HasProfile ? IniService.Read(_ini.TemplateFor(g, null)) : null;

    void FillWhy(LogSummary log, SessionData? frames)
    {
        var report = StutterAnalysisService.Analyze(_game!, log, CurrentIniValues(), _hw, frames, TestedSettings(_game!));
        WhyCard.Visibility = report.HasData ? Visibility.Visible : Visibility.Collapsed;
        if (!report.HasData) { ListWhy.ItemsSource = null; return; }
        TxtWhyHeadline.Text = Loc.T(report.Headline);
        TxtWhySummary.Text = Loc.T(report.Summary);
        TxtWhySummary.Visibility = report.Summary.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        ListWhy.ItemsSource = report.Groups;
    }

    void ApplyWhy_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null || (sender as FrameworkElement)?.Tag is not StutterGroup grp || grp.Changes.Count == 0) return;
        int n = ApplyChanges(grp.Changes);
        if (n < 0) return;
        ShowToast(n == 0 ? "Those settings were already set." : (grp.Changes.Count == 1 ? "Saved. 1 setting changed; start the game again to use it." : $"Saved. {grp.Changes.Count} settings changed; start the game again to use them."));
        RefreshSession();
    }

    /// <summary>Sets the given settings and saves. Returns how many were changed, or -1 when saving failed.</summary>
    int ApplyChanges(IEnumerable<SettingChange> changes)
    {
        int n = 0;
        var noRow = new List<(string Section, string Key, string Value)>();   // keys the settings page doesn't show ([Preload], KeepWidgets ...)
        var now = CurrentIniValues();
        foreach (var c in changes)
        {
            var row = _rows.FirstOrDefault(r => r.Def.Section.Equals(c.Section, StringComparison.OrdinalIgnoreCase) && r.Def.Key.Equals(c.Key, StringComparison.OrdinalIgnoreCase));
            if (row == null)
            {
                if (!(now.TryGetValue($"{c.Section}:{c.Key}", out var cur) && cur == c.Value)) { noRow.Add((c.Section, c.Key, c.Value)); n++; }
                continue;
            }
            if (row.Value == c.Value) continue;
            row.Value = c.Value;
            n++;
        }
        BuildSettingGroups();
        if (!SaveSettings()) return -1;
        if (noRow.Count > 0)
        {
            try { _ini.Write(_game!, noRow); }
            catch { return -1; }
        }
        return n;
    }

    // ------------------------------------------------------------------ one-click optimize

    private (string Path, string? Text)? _optimizeBackup;

    void Optimize_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        var g = _game;
        if (!g.IsInstalled) { ShowToast("Install Glidepath in this game first.", error: true); return; }
        if (!IsSwitchedOn(CurrentIniValues())) { ShowToast("Glidepath is off in this game. Switch it on first.", error: true); return; }
        if (_rows.Any(r => r.IsDirty) || EngineDirty)
        {
            if (Loc.Box(this, "You have unsaved changes. Tuning saves them together with its own changes.\n\nGo on?", "Tune for my PC",
                                MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        }
        var ini = CurrentIniValues();
        var log = LogParserService.Parse(g.BinDir);
        SessionData? frames = null;
        try { var newestSession = SessionService.List(g).FirstOrDefault(); if (newestSession != null) frames = LoadSession(newestSession); } catch { }
        var report = StutterAnalysisService.Analyze(g, log, ini, _hw, frames, TestedSettings(g));
        // Memory of the card not read: the budget Windows gave the game in its last session says about as much
        if (_hw.VramMB == 0 && log.VramBudgetMB > 0) _hw.VramMB = (ulong)(log.VramBudgetMB * 1.04);
        var gameLines = g.HasProfile ? EngineTweaksService.ReadSection(_ini.TemplateFor(g, SelectedVariant?.File), EngineTweaksService.Section) : new List<string>();
        var plan = OptimizerService.Plan(g, _hw, ini, report, log, gameLines);

        string iniPath = IniService.IniPath(g);
        _optimizeBackup = (iniPath, File.Exists(iniPath) ? File.ReadAllText(iniPath) : null);
        string? beforeText = _optimizeBackup.Value.Text;

        var lines = plan.Changes.Select(c => c.Line).ToList();
        if (plan.EngineLines != null)
        {
            if (EngineCard.Visibility != Visibility.Visible)
            {
                // Detected as Unreal Engine from its session log even if its folder layout wasn't recognized earlier
                var (folder, _, _) = EngineTweaksService.FindConfigFolder(g);
                string useFolder = ini.TryGetValue("UE:ConfigFolder", out var cf) && !string.IsNullOrWhiteSpace(cf) ? cf.Trim() : folder;
                _ini.Write(g, new[] { ("UE", "Enabled", "1"), ("UE", "ConfigFolder", useFolder) });
                _ini.ReplaceSection(g, EngineTweaksService.Section, plan.EngineLines);
            }
            else SelectEngineLines(plan.EngineLines);
            lines.Add($"• {Loc.T("Streaming and memory clean-up")}: {Loc.T(plan.EngineLabel)} ({Loc.T(plan.EngineReason)})");
        }
        int n = plan.Changes.Count == 0 && !EngineDirty ? 0 : ApplyChanges(plan.Changes);
        if (n < 0) { _optimizeBackup = null; return; }

        string pc = $"{_hw.GpuName}{(_hw.VramMB > 0 ? $", {_hw.VramMB / 1024.0:F0} GB" : "")}";
        string basis = plan.UsedSession
            ? Loc.F("Based on this PC ({0}; {1} GB of memory) and the last session ({2} min, {3} hitches looked at).",
                    pc, $"{_hw.RamMB / 1024.0:F0}", $"{log.StatsWindows.Count * 0.5:F0}", log.AllHitches.Count)
            : Loc.F("Based on this PC ({0}; {1} GB of memory).", pc, $"{_hw.RamMB / 1024.0:F0}");
        bool changed = lines.Count > 0;
        TxtOptimizeTitle.Text = !changed ? Loc.T("Already tuned for this PC: nothing to change")
                              : lines.Count == 1 ? Loc.T("Tuned for this PC: 1 change saved")
                              : Loc.F("Tuned for this PC: {0} changes saved", lines.Count);
        TxtOptimizeBasis.Text = Loc.T(basis) + (changed ? " " + Loc.T("Start the game again to use them.") : "");
        TxtOptimizeChanges.Text = Loc.T(string.Join(Environment.NewLine, lines));
        TxtOptimizeChanges.Visibility = changed ? Visibility.Visible : Visibility.Collapsed;
        TxtOptimizeTips.Text = Loc.T(string.Join(Environment.NewLine, plan.Tips));
        TxtOptimizeTips.Visibility = plan.Tips.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        BtnOptimizeUndo.Visibility = changed ? Visibility.Visible : Visibility.Collapsed;
        if (!changed) _optimizeBackup = null;
        else if (beforeText != null)
        {
            // kept on disk until a long session proves the new settings, so a crash can still be undone
            try { File.WriteAllText(OptimizeBackupPath(g), beforeText, new System.Text.UTF8Encoding(false)); } catch { }
        }
        OptimizeCrashBanner.Visibility = Visibility.Collapsed;
        OptimizeCard.Visibility = Visibility.Visible;
        TabSettings.IsSelected = true;
    }

    void OptimizeUndo_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null || _optimizeBackup is not { } b) return;
        try
        {
            if (b.Text == null) { if (File.Exists(b.Path)) File.Delete(b.Path); }
            else { IniService.KeepBeforeSetup(b.Path); IniService.WriteText(b.Path, b.Text); }   // anything changed since the tuning isn't lost
        }
        catch (Exception ex) { ShowError("Couldn't undo: " + ex.Message); return; }
        _optimizeBackup = null;
        DeleteOptimizeBackup(_game);
        OptimizeCard.Visibility = Visibility.Collapsed;
        LoadSettings();
        RefreshSafeBanner();
        RefreshOverview();
        ShowToast("The settings are back to how they were.");
    }

    // ---- crash after Optimize: the settings from before are kept beside glidepath.ini

    static string OptimizeBackupPath(GameEntry g) => IniService.IniPath(g) + ".before-optimize";

    static void DeleteOptimizeBackup(GameEntry g)
    {
        try { File.Delete(OptimizeBackupPath(g)); } catch { }
    }

    /// <summary>
    /// After Optimize: a GPU crash report written since then offers the old settings back. Otherwise the
    /// first session of 2 minutes or more after it is compared with the last one before it (1% and 0.1%
    /// lows, stutters per minute), with Undo and Keep. Without a session from before to compare with, a
    /// session of 5 minutes or more without a crash shows the new settings work, and the backup is dropped.
    /// </summary>
    void CheckCrashAfterOptimize(GameEntry g)
    {
        OptimizeCrashBanner.Visibility = Visibility.Collapsed;
        string backup = OptimizeBackupPath(g);
        if (!g.IsInstalled || !File.Exists(backup)) return;
        try
        {
            DateTime since = File.GetLastWriteTime(backup);
            var ini = IniService.Read(IniService.IniPath(g));
            int stutterMs = ini.TryGetValue("Advanced:HitchMs", out var hv) && int.TryParse(hv, out int hm) && hm > 0 ? hm : 20;
            var sessions = SessionService.List(g);
            var after = sessions.Where(f => f.Start > since).OrderBy(f => f.Start)
                .Select(f => { try { return (f, st: SessionService.Compute(LoadSession(f), stutterMs)); } catch { return (f, st: (FrameStats?)null); } })
                .FirstOrDefault(x => x.st != null && x.st.Seconds >= 120);
            DateTime crashUntil = after.f?.Start ?? DateTime.MaxValue;   // a crash after a good session isn't Optimize's
            var crash = new DirectoryInfo(g.BinDir).EnumerateFiles("glidepath_crash_*.log")
                .Where(f => f.LastWriteTime > since && f.LastWriteTime < crashUntil.AddMinutes(1)).OrderByDescending(f => f.LastWriteTime).FirstOrDefault();
            if (crash != null)
            {
                SetOptimizeBanner(critical: true, "The game crashed after tuning",
                    $"The graphics card stopped responding on {Loc.Date(crash.LastWriteTime)}, after Tune for my PC changed the settings. " +
                    "The new settings may be the cause. Put back the settings from before, or keep these if the crash had another cause.",
                    "Put the old settings back");
                return;
            }
            if (after.st == null) return;
            var beforeFile = sessions.Where(f => f.Start < since).OrderByDescending(f => f.Start).FirstOrDefault();
            FrameStats? before = null;
            if (beforeFile != null) try { before = SessionService.Compute(LoadSession(beforeFile), stutterMs); } catch { }
            if (before == null || before.Seconds < 60)
            {
                string log = Path.Combine(g.BinDir, "glidepath.log");
                if (File.Exists(log) && File.GetLastWriteTime(log) > since && LogParserService.Parse(g.BinDir).StatsWindows.Count >= 10)
                    DeleteOptimizeBackup(g);
                return;
            }
            var a = before; var b = after.st;
            var rows = SessionService.Compare(a, b);
            int score = rows[1].Better + rows[2].Better + rows[3].Better;   // 1% low, 0.1% low, stutters per minute
            string title = score >= 1 ? "Smoother since tuning" : score <= -1 ? "Less smooth since tuning" : "About the same since tuning";
            string body = $"Your last session before tuning ({Loc.Date(beforeFile!.Start, true)}) against the first one after ({Loc.Date(after.f!.Start, true)}): " +
                          $"1% low {a.Low1Fps:F0} → {b.Low1Fps:F0} fps, 0.1% low {a.Low01Fps:F0} → {b.Low01Fps:F0} fps, " +
                          $"stutters {a.StuttersPerMin:F1} → {b.StuttersPerMin:F1} per minute, average {a.AvgFps:F0} → {b.AvgFps:F0} fps. " +
                          (score <= -1 ? "If you played similar parts of the game both times, undo the tuning. " : "") +
                          "Different parts of a game can run differently, so the compare on the Sessions tab tells you more.";
            SetOptimizeBanner(critical: score <= -1 && rows[3].Better < 0, title, body, "Undo the tuning", good: score >= 1);
        }
        catch { }
    }

    void SetOptimizeBanner(bool critical, string title, string body, string restoreText, bool good = false)
    {
        TxtOptimizeCrashTitle.Text = Loc.T(title);
        TxtOptimizeCrashBody.Text = Loc.T(body);
        BtnOptimizeRestore.Content = restoreText;
        BtnOptimizeKeep.Content = Loc.T("Keep these settings");
        string bg = critical ? "SystemFillColorCriticalBackgroundBrush" : good ? "SystemFillColorSuccessBackgroundBrush" : "SystemFillColorAttentionBackgroundBrush";
        string fg = critical ? "SystemFillColorCriticalBrush" : good ? "SystemFillColorSuccessBrush" : "SystemFillColorAttentionBrush";
        OptimizeCrashBanner.SetResourceReference(Border.BackgroundProperty, bg);
        OptimizeBannerIcon.SetResourceReference(TextBlock.ForegroundProperty, fg);
        OptimizeBannerIcon.Text = Loc.T(critical ? "" : "");
        BtnOptimizeRestore.Style = critical || !good ? (Style)FindResource("AccentButtonStyle") : null;
        BtnOptimizeKeep.Style = good ? (Style)FindResource("AccentButtonStyle") : null;
        OptimizeCrashBanner.Visibility = Visibility.Visible;
    }

    void OptimizeCrashRestore_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        string backup = OptimizeBackupPath(_game);
        try { IniService.KeepBeforeSetup(IniService.IniPath(_game)); File.Copy(backup, IniService.IniPath(_game), true); }   // changes since the tuning are kept beside it
        catch (Exception ex) { ShowError("Couldn't put the old settings back: " + ex.Message); return; }
        DeleteOptimizeBackup(_game);
        _optimizeBackup = null;
        OptimizeCrashBanner.Visibility = Visibility.Collapsed;
        OptimizeCard.Visibility = Visibility.Collapsed;
        LoadSettings();
        RefreshSafeBanner();
        RefreshSession();
        RefreshOverview();
        ShowToast("The settings from before tuning are back.");
    }

    void OptimizeCrashKeep_Click(object sender, RoutedEventArgs e)
    {
        if (_game != null) DeleteOptimizeBackup(_game);
        OptimizeCrashBanner.Visibility = Visibility.Collapsed;
    }

    void OptimizeClose_Click(object sender, RoutedEventArgs e) { OptimizeCard.Visibility = Visibility.Collapsed; _optimizeBackup = null; }

    // ------------------------------------------------------------------ sessions: compare and report

    private List<SessionFile> _sessions = new();
    private readonly Dictionary<string, (long bytes, SessionData data)> _sessionCache = new(StringComparer.OrdinalIgnoreCase);
    private bool _compareLoading;

    SessionData LoadSession(SessionFile f)   // also called from background tasks
    {
        lock (_sessionCache) if (_sessionCache.TryGetValue(f.FramesPath, out var c) && c.bytes == f.Bytes) return c.data;
        var d = SessionService.Load(f);
        lock (_sessionCache) _sessionCache[f.FramesPath] = (f.Bytes, d);
        return d;
    }

    int StutterLimit() => int.TryParse(_rows.FirstOrDefault(r => r.Def.Key == "HitchMs")?.Original, out int h) ? h : 20;

    void FillCompare(int stutterMs)
    {
        _compareLoading = true;
        CmbSessionA.ItemsSource = _sessions.ToList();
        CmbSessionB.ItemsSource = _sessions.ToList();
        CmbSessionA.SelectedIndex = _sessions.Count > 1 ? 1 : -1;
        CmbSessionB.SelectedIndex = _sessions.Count > 0 ? 0 : -1;
        _compareLoading = false;
        CompareCard.Visibility = _sessions.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        RunCompare(stutterMs);
    }

    void CompareSession_Changed(object sender, SelectionChangedEventArgs e) { if (!_compareLoading) RunCompare(StutterLimit()); }

    void RunCompare(int stutterMs)
    {
        ListCompare.ItemsSource = null; ListDiff.ItemsSource = null;
        TxtDiffTitle.Visibility = Visibility.Collapsed;
        FixAbPanel.Visibility = Visibility.Collapsed;
        TxtCompareVerdict.Text = Loc.T(_sessions.Count < 2 ? "Play another session to compare it with this one." : "");

        if (CmbSessionA.SelectedItem is SessionFile fa && CmbSessionB.SelectedItem is SessionFile fb)
        {
            if (fa == fb) TxtCompareVerdict.Text = Loc.T("Pick two different sessions.");
            else
            {
                try
                {
                    var a = SessionService.Compute(LoadSession(fa), stutterMs);
                    var b = SessionService.Compute(LoadSession(fb), stutterMs);
                    var rows = SessionService.Compare(a, b);
                    ListCompare.ItemsSource = rows;
                    TxtCompareVerdict.Text = Loc.T(Verdict(rows, false));
                    var diff = SessionService.SettingsDiff(fa.IniPath, fb.IniPath);
                    TxtDiffTitle.Visibility = Visibility.Visible;
                    ListDiff.ItemsSource = diff.Count > 0 ? diff : new List<string> { "None: both sessions started with the same settings (in-game key presses aside)." };
                }
                catch (Exception ex) { TxtCompareVerdict.Text = Loc.T("Couldn't read a session: " + ex.Message); }
            }
        }

        // inside the newest session: traversal fix on vs off (switched with the in-game key)
        if (CmbSessionB.SelectedItem is SessionFile fs)
        {
            try
            {
                var d = LoadSession(fs);
                if (d.HasFixOff)
                {
                    var on = SessionService.Compute(d, stutterMs, i => (d.Flags[i] & 1) != 0);
                    var off = SessionService.Compute(d, stutterMs, i => (d.Flags[i] & 1) == 0);
                    FixAbPanel.Visibility = Visibility.Visible;
                    if (on.Seconds < 20 || off.Seconds < 20)
                    {
                        ListFixAb.ItemsSource = null;
                        TxtFixAbVerdict.Text = Loc.T($"The fix was on for {on.Seconds:F0} s and off for {off.Seconds:F0} s in session B. Play at least 20 s each way for a comparison.");
                    }
                    else
                    {
                        var rows = SessionService.Compare(off, on);
                        ListFixAb.ItemsSource = rows;
                        TxtFixAbVerdict.Text = Loc.T("First column: fix off · second: fix on. " + Verdict(rows, true));
                    }
                }
            }
            catch { }
        }
    }

    /// <summary>One whole sentence per outcome (whole sentences translate; pieces don't).</summary>
    static string Verdict(List<CompareRow> rows, bool fixOnOff)
    {
        int better = rows.Count(r => r.Better > 0), worse = rows.Count(r => r.Better < 0);
        var lows = rows.Where(r => r.Metric.Contains("low") || r.Metric.StartsWith("Stutters")).ToList();
        bool smoother = lows.Count(r => r.Better > 0) > lows.Count(r => r.Better < 0);
        bool rougher = lows.Count(r => r.Better < 0) > lows.Count(r => r.Better > 0);
        int k = better == 0 && worse == 0 ? 0 : smoother && worse == 0 ? 1 : smoother ? 2 : rougher ? 3 : 4;
        return fixOnOff
            ? k switch
            {
                0 => "With the fix on, it ran about the same.",
                1 => "With the fix on, it ran smoother.",
                2 => "With the fix on, it ran smoother overall, with some numbers worse.",
                3 => "With the fix on, it ran less smoothly.",
                _ => "With the fix on: mixed results.",
            }
            : k switch
            {
                0 => "Session B ran about the same.",
                1 => "Session B ran smoother.",
                2 => "Session B ran smoother overall, with some numbers worse.",
                3 => "Session B ran less smoothly.",
                _ => "Session B: mixed results.",
            };
    }

    void ExportReport_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        var dlg = new SaveFileDialog
        {
            Title = "Save a report for a bug report",
            Filter = "Zip file|*.zip",
            FileName = $"Glidepath report - {string.Concat(_game.Name.Split(Path.GetInvalidFileNameChars()))} - {DateTime.Now:yyyy-MM-dd HHmm}.zip",
            InitialDirectory = Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments),
        };
        if (dlg.ShowDialog(this) != true) return;
        try
        {
            SessionService.ExportReport(_game, _hw, dlg.FileName, ReportSummary());
            ShowToast("Report saved. Attach it to your bug report or GitHub issue.");
            Process.Start(new ProcessStartInfo("explorer.exe", $"/select,\"{dlg.FileName}\"") { UseShellExecute = true });
        }
        catch (Exception ex) { ShowError("Couldn't save the report: " + ex.Message); }
    }

    string ReportSummary()
    {
        var g = _game!;
        var sb = new System.Text.StringBuilder();
        sb.AppendLine($"Glidepath report - Glidepath Manager {UpdateService.CurrentVersion}, made {DateTime.Now:yyyy-MM-dd HH:mm}");
        sb.AppendLine();
        sb.AppendLine($"Game:        {g.Name} ({g.Store}{(g.SteamAppId is int id ? $", Steam app {id}" : "")})");
        sb.AppendLine($"Program:     {g.ExeName}");
        sb.AppendLine($"Engine:      {g.EngineText} · {g.ApiText}{(g.HasAntiCheat ? " · anti-cheat: " + g.AntiCheat : "")}");
        sb.AppendLine($"Glidepath:   {(g.IsInstalled ? "v" + g.InstalledVersion + " as " + g.ProxyDll : "not installed")}");
        sb.AppendLine($"GPU:         {_hw.GpuName} ({_hw.VramMB / 1024.0:F0} GB), driver {_hw.DriverName()} ({_hw.DriverVersion})");
        sb.AppendLine($"CPU:         {_hw.CpuName}, {_hw.LogicalProcessors} threads{(_hw.IsDualCcdX3D ? $", two dies (L3 {_hw.BigL3MB} + {_hw.SmallL3MB} MB)" : "")}");
        sb.AppendLine($"RAM:         {_hw.RamMB / 1024.0:F0} GB");
        sb.AppendLine($"Windows:     {Environment.OSVersion.VersionString}");
        sb.AppendLine();
        int stutterMs = StutterLimit();
        foreach (var f in _sessions.Take(5))
        {
            try
            {
                var st = SessionService.Compute(LoadSession(f), stutterMs);
                sb.AppendLine($"Session {f.Start:yyyy-MM-dd HH:mm}: {st.Seconds / 60:F1} min, avg {st.AvgFps:F0} fps, 1% low {st.Low1Fps:F0}, 0.1% low {st.Low01Fps:F0}, " +
                              $"worst {st.WorstMs:F0} ms, {st.Stutters} stutters over {stutterMs} ms ({st.StuttersPerMin:F1}/min), {st.LoadingPauses} loading pauses");
            }
            catch { }
        }
        sb.AppendLine();
        sb.AppendLine("PC check:");
        foreach (var c in SystemCheckService.Run(_hw, _game != null ? new[] { _game } : null)) sb.AppendLine($"  [{c.State}] {c.Title}: {c.Status}");
        return sb.ToString();
    }

    // ------------------------------------------------------------------ shaders

    void RefreshShaderTab()
    {
        var g = _game!;
        TxtPipeSize.Text = Loc.T(g.PipelinesSizeText);
        TxtCacheState.Text = Loc.T(g.Shaders switch
        {
            ShaderState.NotRecorded => "Nothing to prepare yet",
            ShaderState.NeedsPreparing => "Needs preparing",
            _ => "Ready",
        });
        TxtCacheDetail.Text = Loc.T(g.CacheDetail);
        TxtRecipe.Text = Loc.T(g.RecipesText);
        bool tool = File.Exists(_paths.PrecompileExe);
        BtnPrepare.IsEnabled = CanPrepare(g) && tool && _prepareCts == null;
        if (_prepareCts == null)
            TxtPrepare.Text = Loc.T(!tool ? "The shader preparer (glidepath-precompile.exe) isn't next to this app."
                : !CanPrepare(g) ? "Play the game once with Glidepath installed first." : "");
        RefreshRecipeCard();
        RefreshOverview();
    }

    /// <summary>There are recorded shaders, made with the game's present version.</summary>
    static bool CanPrepare(GameEntry g) => g.HasPipelinesFile && !g.RecordingOutdated;

    // ------------------------------------------------------------------ graphics driver updated

    void CheckDriverChange()
    {
        string now = _hw.DriverVersion;
        if (string.IsNullOrEmpty(now) || now == "unknown") return;
        string before = _settings.Current.LastDriverVersion;
        if (string.Equals(before, now, StringComparison.OrdinalIgnoreCase)) { DriverBanner.Visibility = Visibility.Collapsed; return; }
        if (before.Length == 0) { DriverSeen(); return; }
        int n = _games.Count(g => CanPrepare(g) && g.NeedsRebake);
        if (n == 0 || !File.Exists(_paths.PrecompileExe)) { DriverSeen(); return; }
        TxtDriverTitle.Text = Loc.T($"Graphics driver changed ({HardwareInfo.DriverName(before, _hw.GpuName)} → {_hw.DriverName()})");
        // measured: 84,000 of Silent Hill 2's took 12 minutes, 22,000 of Resident Evil 4's one minute; a recorded shader is about 10 KB
        long mb = _games.Where(g => CanPrepare(g) && g.NeedsRebake).Sum(g => g.PipelinesBytes) >> 20;
        string time = mb < 300 ? Loc.T("It takes a few minutes.") : mb < 2000 ? Loc.T("It can take 10 to 30 minutes.") : Loc.T("It can take an hour or more; you can stop it any time.");
        TxtDriverBody.Text = (n == 1
            ? Loc.T("A new driver starts with an empty shader cache. Prepare the recorded shaders so the first session of this game doesn't stutter, or wait a minute or two in its main menu: Glidepath builds them there too.")
            : Loc.F("A new driver starts with an empty shader cache. Prepare the recorded shaders of {0} games so their first session doesn't stutter, or wait a minute or two in each game's main menu: Glidepath builds them there too.", n))
            + " " + time + " " + Loc.T("No game is started, but the processor is busy, so don't play meanwhile.");
        BtnDriverPrepare.Content = Loc.T(n == 1 ? "Prepare 1 game" : $"Prepare {n} games");
        DriverBanner.Visibility = Visibility.Visible;
    }

    /// <summary>The player has answered (or there was nothing to ask): the next start doesn't bring this driver up again.</summary>
    void DriverSeen()
    {
        DriverBanner.Visibility = Visibility.Collapsed;
        _settings.Current.LastDriverVersion = _hw.DriverVersion;
        try { _settings.Save(); } catch { }
    }

    async void DriverPrepare_Click(object sender, RoutedEventArgs e)
    {
        DriverSeen();
        var list = _games.Where(g => CanPrepare(g) && g.NeedsRebake).ToList();
        foreach (var g in _games.Where(CanPrepare)) g.SelectedForBatch = g.NeedsRebake;
        NavShaders.IsChecked = true;
        if (list.Count > 0) await PrepareAsync(list, single: false);
    }

    void DriverLater_Click(object sender, RoutedEventArgs e) => DriverSeen();

    async void Prepare_Click(object sender, RoutedEventArgs e)
    {
        if (_game != null) await PrepareAsync(new List<GameEntry> { _game }, single: true);
    }

    async void PrepareSelected_Click(object sender, RoutedEventArgs e)
    {
        var list = _games.Where(g => CanPrepare(g) && g.SelectedForBatch).ToList();
        if (list.Count == 0) { ShowToast("Tick at least one game first.", error: true); return; }
        await PrepareAsync(list, single: false);
    }

    void SelectNeeded_Click(object sender, RoutedEventArgs e)
    {
        foreach (var g in _games.Where(CanPrepare)) g.SelectedForBatch = g.NeedsRebake;
    }

    void CancelPrepare_Click(object sender, RoutedEventArgs e) => _prepareCts?.Cancel();

    GameEntry? _preparing;   // the game being prepared right now, for its Overview
    string _preparingText = "";
    double _preparingPct;

    async Task PrepareAsync(List<GameEntry> games, bool single)
    {
        if (_prepareCts != null) return;
        if (!File.Exists(_paths.PrecompileExe)) { ShowError("The shader preparer (glidepath-precompile.exe) isn't next to this app."); return; }
        _prepareCts = new CancellationTokenSource();
        BtnPrepare.IsEnabled = false; BtnPrepareSelected.IsEnabled = false;
        await RefreshHardwareAsync();   // a driver installed while the app was open
        if (_prepareCts.IsCancellationRequested) { _prepareCts.Dispose(); _prepareCts = null; if (_game != null) RefreshShaderTab(); BtnPrepareSelected.IsEnabled = true; return; }
        _preparing = games[0]; _preparingText = Loc.T("Starting…"); _preparingPct = 0;
        if (_game != null) RefreshOverview();
        BtnCancelPrepare.Visibility = single ? Visibility.Visible : Visibility.Collapsed;
        BtnCancelBatch.Visibility = single ? Visibility.Collapsed : Visibility.Visible;
        var bar = single ? ProgPrepare : ProgBatch;
        var text = single ? TxtPrepare : TxtBatch;
        bar.Visibility = Visibility.Visible; bar.Value = 0;
        var failed = new List<string>();
        int prepared = 0;
        try
        {
            for (int i = 0; i < games.Count; i++)
            {
                var g = games[i];
                int index = i;
                _preparing = g; _preparingText = Loc.T("Starting…"); _preparingPct = 0;
                if (_game != null) RefreshOverview();
                var progress = new Progress<PrecompileProgress>(p =>
                {
                    double pct = p.Total > 0 ? 100.0 * p.Done / p.Total : 0;
                    bar.Value = single ? pct : (index + pct / 100.0) / games.Count * 100.0;
                    string line = Loc.T(p.StatusLine);
                    if (_preparing == g) { _preparingPct = pct; _preparingText = line; if (_game?.Id == g.Id) ShowPreparing(); }
                    text.Text = single ? line : Loc.F("{0} ({1} of {2}): {3}", g.Name, index + 1, games.Count, line);
                });
                try
                {
                    var record = await _precompile.WarmGameAsync(g, _hw, threads: 0, progress, _prepareCts.Token);
                    if (record != null)
                    {
                        _warm[g.Id] = record;
                        _precompile.SaveWarmRecords(_warm);
                        _discovery.RefreshGameStatus(_games.FirstOrDefault(x => x.Id == g.Id) ?? g, _hw, _warm);   // a rescan meanwhile made new entries
                    }
                    prepared++;
                }
                // one game that fails doesn't keep the others from being prepared
                catch (Exception ex) when (ex is not OperationCanceledException) { failed.Add($"{g.Name}: {ex.Message}"); }
            }
            bar.Value = 100;
            text.Text = failed.Count > 0 ? Loc.F("Shaders prepared for {0} of {1} games.", prepared, games.Count)
                : games.Count == 1 ? $"Shaders prepared for {games[0].Name}." : $"Shaders prepared for {games.Count} games.";
            if (failed.Count > 0) ShowError(Loc.T("The shaders of these games couldn't all be prepared; Glidepath builds the rest when you play:") + "\n\n" + string.Join("\n", failed));
            else ShowToast(text.Text);
        }
        catch (OperationCanceledException) { text.Text = "Cancelled."; }
        catch (Exception ex) { text.Text = ""; ShowError("Preparing shaders failed: " + ex.Message); }
        finally
        {
            _prepareCts.Dispose();
            _prepareCts = null;
            _preparing = null;
            _precompile.CleanStage();
            bar.Visibility = Visibility.Collapsed;
            BtnCancelPrepare.Visibility = Visibility.Collapsed;
            BtnCancelBatch.Visibility = Visibility.Collapsed;
            BtnPrepareSelected.IsEnabled = true;
            if (_game != null) RefreshShaderTab();
        }
    }

    // ------------------------------------------------------------------ add game / app settings

    async void AddGame_Click(object sender, RoutedEventArgs e)
    {
        if (GamePage.Visibility == Visibility.Visible && !ConfirmLeave()) return;   // the page is filled again afterwards
        var dlg = new OpenFileDialog
        {
            Title = "Choose the game's program (.exe)",
            Filter = "Programs (*.exe)|*.exe",
        };
        if (dlg.ShowDialog(this) != true) return;

        string exePath = dlg.FileName;
        string exeName = Path.GetFileName(exePath);
        string dir = Path.GetDirectoryName(exePath) ?? "";
        // An Unreal game's launcher exe sits above Binaries\Win64\<Name>-Win64-Shipping.exe: use the real one.
        if (!exeName.Contains("-Shipping", StringComparison.OrdinalIgnoreCase))
        {
            try
            {
                // only <dir>\<Project>\Binaries\Win64 (where Unreal puts it), and only when there is exactly one:
                // a folder holding several games must not hand over another game's exe
                var found = Directory.GetDirectories(dir)
                    .Select(p => Path.Combine(p, "Binaries", "Win64"))
                    .Where(Directory.Exists)
                    .SelectMany(p => Directory.GetFiles(p, "*-Win64-Shipping.exe"))
                    .ToList();
                string? shipping = found.Count == 1 ? found[0] : null;
                if (shipping != null) { exePath = shipping; exeName = Path.GetFileName(shipping); dir = Path.GetDirectoryName(shipping)!; }
            }
            catch { }
        }
        bool isUe = exeName.Contains("Win64-Shipping", StringComparison.OrdinalIgnoreCase) || dir.Contains(@"Binaries\Win64", StringComparison.OrdinalIgnoreCase);
        string name = Path.GetFileNameWithoutExtension(exeName).Replace("-Win64-Shipping", "", StringComparison.OrdinalIgnoreCase);
        try
        {
            var di = new DirectoryInfo(dir);
            if (di.Name.Equals("Win64", StringComparison.OrdinalIgnoreCase) && di.Parent?.Parent?.Parent != null) name = di.Parent.Parent.Parent.Name;
            else if (!isUe) name = di.Name;
        }
        catch { }

        var list = _discovery.LoadCustomGames();
        if (list.Any(c => string.Equals(c.ExePath, exePath, StringComparison.OrdinalIgnoreCase)) ||
            _games.Any(g => IsDx12Visible(g) && string.Equals(g.ExePath, exePath, StringComparison.OrdinalIgnoreCase)))   // one the search found but hides (DirectX 11) can be added
        {
            ShowToast($"{name} is already in the library.");
            return;
        }
        string id = "custom-" + Guid.NewGuid().ToString("N")[..8];
        list.Add(new CustomGameRecord { Id = id, Name = name, Engine = isUe ? "UE5" : "DX12", ExePath = exePath, ProxyDll = "winmm.dll" });
        _discovery.SaveCustomGames(list);
        await RescanAsync();
        var added = _games.FirstOrDefault(g => g.Id == id);
        if (added != null) ShowGame(added, askToSave: true);
        ShowToast($"Added {name}.");
    }

    async void AppSettings_Click(object sender, RoutedEventArgs e)
    {
        string oldKey = _settings.Current.SteamGridDbKey;
        var folders = _settings.Current.ExtraLibraryFolders.ToList();
        var w = new AppSettingsWindow(_settings, _paths) { Owner = this };
        bool ok = w.ShowDialog() == true;
        if (ok && w.LanguageChanged)
        {
            if (!ConfirmLeave()) return;
            System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo(Environment.ProcessPath!) { UseShellExecute = true });
            Application.Current.Shutdown();
            return;
        }
        if (w.UpdateFound) { NavLibrary.IsChecked = true; ShowPage(Page.Library); await CheckForUpdateAsync(quiet: true); }
        if (!ok) return;
        if (w.ClearCoverCache || oldKey != _settings.Current.SteamGridDbKey)
        {
            foreach (var g in _games) { g.Cover = null; g.Hero = null; }
            foreach (var f in Directory.GetFiles(_paths.CoversDir).Where(f => !f.Contains(".custom.")))
                try { File.Delete(f); } catch { }
        }
        if (!folders.SequenceEqual(_settings.Current.ExtraLibraryFolders) || w.ClearCoverCache || oldKey != _settings.Current.SteamGridDbKey)
            await RescanAsync();
    }

    // ------------------------------------------------------------------ layout that follows the window size

    void Window_SizeChanged(object sender, SizeChangedEventArgs e) => UpdateLayoutForSize();

    void GameGrid_SizeChanged(object sender, SizeChangedEventArgs e)
    {
        if (e.WidthChanged) UpdateCardSize();
    }

    /// <summary>Library: as many covers per row as fit (each about 150-240 px), filling the row exactly.</summary>
    void UpdateCardSize()
    {
        double avail = GameGrid.ActualWidth;          // already inside the page margins and scrollbar
        if (avail <= 0) return;
        const double margin = 16;                     // CoverCard's right margin
        int cols = Math.Max(2, (int)Math.Floor(avail / (200 + margin)));
        double card = Math.Floor(Math.Clamp(avail / cols - margin, 120, 240));
        if (Math.Abs(card - CardWidth) >= 1) { CardWidth = card; CoverHeight = Math.Round((card - 8) * 1.5); }
    }

    void UpdateLayoutForSize()
    {
        double w = ActualWidth;
        if (w <= 0) return;

        UpdateCardSize();

        // Top bar: the search box takes what's left next to the logo, tabs and buttons
        SearchBox.Width = Math.Clamp(w - (w < 760 ? 470 : 580), 100, 300);
        SearchHint.Text = Loc.T(SearchBox.Width < 150 ? "Search" : "Search games");

        // Top bar: on narrow windows drop the word next to the logo, never the page tabs
        Wordmark.Visibility = w < 760 ? Visibility.Collapsed : Visibility.Visible;

        // Game banner
        bool narrow = w < 760;
        HeroCover.Visibility = narrow ? Visibility.Collapsed : Visibility.Visible;
        Hero.Height = narrow ? 240 : w < 1100 ? 280 : 320;
        TxtGameTitle.FontSize = narrow ? 24 : 30;
        GameBody.Margin = narrow ? new Thickness(16, 16, 16, 20) : new Thickness(28, 20, 28, 24);

        // Settings: two columns of cards when there's room
        bool two = w >= 1180;
        SettingsCol1.Width = two ? new GridLength(1, GridUnitType.Star) : new GridLength(0);
        SettingsGap.Width = two ? new GridLength(16) : new GridLength(0);
        Grid.SetColumn(SettingsRight, two ? 2 : 0);
        Grid.SetRow(SettingsRight, two ? 0 : 1);

        StatGrid.Columns = w >= 1250 ? 5 : w >= 900 ? 3 : w >= 600 ? 2 : 1;
        ShaderStatGrid.Columns = w >= 980 ? 3 : 1;
    }

    // ------------------------------------------------------------------ app updates

    async Task CheckForUpdateAsync(bool quiet)
    {
        try
        {
            _release = await _updates.CheckAsync();
        }
        catch (Exception ex)
        {
            if (!quiet) ShowToast("Couldn't check for updates: " + ex.Message, error: true);
            return;
        }
        if (_release == null)
        {
            UpdateBanner.Visibility = Visibility.Collapsed;
            if (!quiet) ShowToast($"You have the newest Glidepath ({UpdateService.CurrentVersion}).");
            return;
        }
        TxtUpdateTitle.Text = Loc.T($"Glidepath {_release.Version} is available");
        TxtUpdateBody.Text = Loc.T(_updates.CanSelfUpdate
            ? $"You have {UpdateService.CurrentVersion}. Updating replaces this app and its game setups; your games keep their settings until you update them."
            : $"You have {UpdateService.CurrentVersion}. This copy runs from the source folder, so download the new version from GitHub.");
        BtnUpdateNow.Content = Loc.T(_updates.CanSelfUpdate ? "Update now" : "Download");
        BtnUpdateNow.IsEnabled = BtnUpdateLater.IsEnabled = true;
        ProgUpdate.Visibility = Visibility.Collapsed;
        UpdateBanner.Visibility = Visibility.Visible;
    }

    async void UpdateNow_Click(object sender, RoutedEventArgs e)
    {
        if (_release == null)
        {
            // after a self-update the bar offers to update the games
            UpdateBanner.Visibility = Visibility.Collapsed;
            UpdateAll_Click(sender, e);
            return;
        }
        if (!_updates.CanSelfUpdate) { OpenUrl(_release.PageUrl); return; }
        if (_prepareCts != null) { ShowToast("Wait until shaders are prepared, or cancel that first.", error: true); return; }
        if (!ConfirmLeave()) return;
        BtnUpdateNow.IsEnabled = BtnUpdateLater.IsEnabled = false;
        ProgUpdate.Visibility = Visibility.Visible;
        var progress = new Progress<(double pct, string text)>(p => { ProgUpdate.Value = p.pct; TxtUpdateBody.Text = Loc.T(p.text); });
        try
        {
            await _updates.InstallAsync(_release, progress, CancellationToken.None);
            _rows.Clear();
            Application.Current.Shutdown();
        }
        catch (Exception ex)
        {
            ProgUpdate.Visibility = Visibility.Collapsed;
            BtnUpdateNow.IsEnabled = BtnUpdateLater.IsEnabled = true;
            TxtUpdateBody.Text = Loc.T("The update didn't finish. Nothing was changed.");
            ShowError("Couldn't update Glidepath: " + ex.Message + $"\n\nYou can download it yourself from {UpdateService.ReleasesPage}");
        }
    }

    void UpdateNotes_Click(object sender, RoutedEventArgs e) =>
        OpenUrl(_release?.PageUrl ?? $"https://github.com/{UpdateService.Repo}/releases/tag/v{UpdateService.CurrentVersion}");
    void UpdateLater_Click(object sender, RoutedEventArgs e) => UpdateBanner.Visibility = Visibility.Collapsed;

    static void OpenUrl(string url)
    {
        try { Process.Start(new ProcessStartInfo(url) { UseShellExecute = true }); } catch { }
    }

    // ------------------------------------------------------------------ messages

    void ShowToast(string message, bool error = false)
    {
        ToastText.Text = Loc.T(message);
        ToastIcon.Text = Loc.T(error ? "" : "");
        ToastIcon.SetResourceReference(TextBlock.ForegroundProperty, error ? "SystemFillColorCautionBrush" : "SystemFillColorSuccessBrush");
        Toast.Visibility = Visibility.Visible;
        _toastTimer.Stop();
        _toastTimer.Start();
    }

    void ShowError(string message) => Loc.Box(this, message, "Glidepath", MessageBoxButton.OK, MessageBoxImage.Warning);

    /// <summary>What failed, with the reason behind it. The antivirus message says it all by itself, in several paragraphs.</summary>
    void ShowError(string what, Exception ex) => ShowError(AntivirusService.Blocked(ex) ? ex.Message : Loc.T(what) + Loc.T(ex.Message));
}
