using System.IO;
using System.Windows;
using System.Windows.Controls;
using GlidepathManager.Models;
using GlidepathManager.Services;
using Microsoft.Win32;

namespace GlidepathManager;

// GLIDEPATH 0.7.0: game packs (PackService): install a tested setup, import one a player shared, share your own
public partial class MainWindow
{
    PackService? _packService;
    PackService Packs => _packService ??= new PackService(_paths);
    bool _packFilling;

    // GLIDEPATH 0.7.2: one Setup list: tested/shared packs first, then the ready-made setups
    sealed record SetupChoice(string Label, GamePack? Pack, ProfileVariant? Variant);
    List<ProfileVariant> _variants = new();
    ProfileVariant? _defaultVariant;
    string _setupGameId = "";
    ProfileVariant? SelectedVariant => (CmbSetup.SelectedItem as SetupChoice)?.Variant ?? _defaultVariant;
    GamePack? SelectedPack => (CmbSetup.SelectedItem as SetupChoice)?.Pack;
    /// <summary>The settings file of the chosen setup, pack or ready-made: what a game without a glidepath.ini starts from.</summary>
    string? SelectedSetupFile => SelectedPack is { Settings.Length: > 0 } p ? Path.Combine(p.Dir, p.Settings) : SelectedVariant?.File;

    void RefreshSetupCard(string? selectDir = null)
    {
        var g = _game!;
        bool sameGame = _setupGameId == g.Id;
        _setupGameId = g.Id;
        // out of sight in the simple view: a game without Glidepath then starts from its usual setup, not from a choice made earlier
        var keep = sameGame && (g.IsInstalled || Advanced) ? CmbSetup.SelectedItem as SetupChoice : null;
        var items = new List<SetupChoice>();
        // one tested setup per game (its pack), then packs players shared
        var packs = Packs.PacksFor(g).ToList();
        var builtIn = packs.FirstOrDefault(p => p.BuiltIn);
        if (builtIn != null) items.Add(new(Loc.T("Tested setup (recommended)"), builtIn, null));
        foreach (var v in _variants)
        {
            if (builtIn != null && v == _defaultVariant) continue;   // the same settings file
            items.Add(new(Loc.T(v.Label), null, v));
        }
        foreach (var p in packs.Where(p => !p.BuiltIn))
            items.Add(new(Loc.F("Shared pack: {0}", p.Title), p, null));
        var rec = Packs.Record(g);
        _packFilling = true;
        CmbSetup.ItemsSource = items;
        CmbSetup.SelectedItem =
            (selectDir != null ? items.FirstOrDefault(i => i.Pack?.Dir == selectDir) : null)
            ?? (keep?.Pack != null ? items.FirstOrDefault(i => i.Pack?.Dir == keep.Pack.Dir) : null)
            ?? (keep?.Variant != null ? items.FirstOrDefault(i => i.Variant?.File == keep.Variant.File) : null)
            ?? (rec != null ? items.FirstOrDefault(i => i.Pack != null && i.Pack.Title == rec.Title) : null)
            ?? items.FirstOrDefault(i => i.Pack?.BuiltIn == true)
            ?? items.FirstOrDefault(i => i.Variant == _defaultVariant)
            ?? items.FirstOrDefault();
        _packFilling = false;
        TxtSetupIntro.Text = Loc.T("Choose where this game's settings start from, then change anything you like below.");
        ShowSetupDetails();
    }

    void Setup_Changed(object sender, SelectionChangedEventArgs e)
    {
        if (_packFilling || _game == null) return;
        ShowSetupDetails();
        // before Glidepath is installed, the settings below preview the chosen setup
        if (!_game.IsInstalled && !_rows.Any(r => r.IsDirty) && !EngineDirty) LoadSettings();
    }

    void SetupMore_Click(object sender, RoutedEventArgs e)
    {
        SetupMenu.PlacementTarget = BtnSetupMore;
        SetupMenu.Placement = System.Windows.Controls.Primitives.PlacementMode.Bottom;
        SetupMenu.IsOpen = true;
    }

    void ShowSetupDetails()
    {
        var g = _game;
        if (g == null || CmbSetup.SelectedItem is not SetupChoice c) return;
        string ini = IniService.IniPath(g);
        BtnUseSetup.Content = Loc.T(g.IsInstalled ? "Use this setup" : "Install Glidepath with this setup");
        MenuPackExport.IsEnabled = File.Exists(ini);
        MenuPackExport.ToolTip = Loc.T(MenuPackExport.IsEnabled ? Loc.T("Save your setup, recipe and results as a .gppack file to share.")
                                                          : Loc.T("Install Glidepath in this game first."));
        MenuPackRemove.Visibility = c.Pack is { BuiltIn: false } ? Visibility.Visible : Visibility.Collapsed;
        MenuPackUndo.Visibility = File.Exists(ini + ".before-pack") ? Visibility.Visible : Visibility.Collapsed;
        var rec = Packs.Record(g);
        TxtPackState.Text = Loc.T(rec == null ? "" : Loc.F("Last pack installed here: “{0}”, {1}.", rec.Title, rec.InstalledUtc.ToLocalTime().ToString("d MMM yyyy")));
        TxtPackState.Visibility = rec == null ? Visibility.Collapsed : Visibility.Visible;
        if (c.Pack != null)
        {
            PackBody.Visibility = Visibility.Visible;
            TxtSetupWhat.Visibility = Visibility.Collapsed;
            ShowPackDetails();
        }
        else
        {
            PackBody.Visibility = Visibility.Collapsed;
            TxtPackWarn.Visibility = Visibility.Collapsed;
            TxtSetupWhat.Visibility = Visibility.Visible;
            string file = (c.Variant ?? _defaultVariant)?.File ?? "";
            TxtSetupWhat.Text = file == CleanupService.EssentialsFile
                ? Loc.T("Shader caching only: the shaders the game builds while you play are remembered and built at the next start. Nothing about memory or the game's Engine.ini changes. Turn on more below if the game still stutters.")
                : g.HasProfile
                ? Loc.F("Settings made for {0}.", g.Name)
                : Loc.T("General settings for games like this one. There's no tested setup for this game yet; once yours runs well, you can share it from the ⋯ menu.");
        }
    }

    void ShowPackDetails()
    {
        var g = _game;
        if (g == null || SelectedPack is not GamePack p) return;

        var t = p.TestedOn;
        var parts = t == null ? new List<string>() : new[]
        {
            t.Cpu, t.Gpu, string.IsNullOrWhiteSpace(t.Driver) ? "" : Loc.F("driver {0}", t.Driver), t.RamGB is int ram ? Loc.F("{0} GB RAM", ram) : "", t.Resolution,
        }.Where(x => !string.IsNullOrWhiteSpace(x)).ToList();
        string on = string.Join(", ", parts);
        // whole sentences per case, so every language can order them its own way
        string by = p.BuiltIn
            ? (on.Length > 0 ? Loc.F("Tested by the Glidepath author on {0}.", on) : Loc.T("Tested by the Glidepath author."))
            : string.IsNullOrWhiteSpace(p.Author)
                ? (on.Length > 0 ? Loc.F("Shared by a player, tested on {0}.", on) : Loc.T("Shared by a player."))
                : (on.Length > 0 ? Loc.F("Shared by {0}, tested on {1}.", p.Author, on) : Loc.F("Shared by {0}.", p.Author));
        string when = p.Created.Length == 0 ? ""
            : " " + (p.GlidepathVersion.Length > 0 ? Loc.F("Made {0} with Glidepath {1}.", p.Created, p.GlidepathVersion) : Loc.F("Made {0}.", p.Created));
        TxtPackTested.Text = by + when;

        PackResults.Children.Clear();
        foreach (var r in p.Results)
            PackResults.Children.Add(new TextBlock { Text = Loc.T(ResultLine(r)), Style = (Style)FindResource("BodyText"), TextWrapping = TextWrapping.Wrap, Margin = new Thickness(0, 2, 0, 0) });
        if (p.Results.Count == 0)
            PackResults.Children.Add(new TextBlock { Text = Loc.T("No measured results in this pack."), Style = (Style)FindResource("CaptionText") });

        TxtPackNotes.Text = Loc.T(p.Notes);
        TxtPackNotes.Visibility = p.Notes.Length > 0 ? Visibility.Visible : Visibility.Collapsed;

        PackExtras.Children.Clear();
        var builtIn = p.BuiltIn ? p : Packs.BuiltIn(g);
        foreach (var ex in p.Extras)
        {
            var def = builtIn?.Extras.FirstOrDefault(x => x.Id.Equals(ex.Id, StringComparison.OrdinalIgnoreCase));
            if (def == null || string.IsNullOrEmpty(def.Files)) continue;
            bool present = Packs.ExtraPresent(g, def);
            var cb = new CheckBox
            {
                Content = Loc.T(def.Label + (present ? " (installed)" : "")),
                IsChecked = present || ex.Recommended,
                Tag = def.Id,
                Margin = new Thickness(0, 4, 0, 0),
            };
            PackExtras.Children.Add(cb);
            if (def.Info.Length > 0)
                PackExtras.Children.Add(new TextBlock { Text = Loc.T(def.Info), Style = (Style)FindResource("CaptionText"), TextWrapping = TextWrapping.Wrap, Margin = new Thickness(28, 2, 0, 4) });
        }
        PackExtras.Visibility = PackExtras.Children.Count > 0 ? Visibility.Visible : Visibility.Collapsed;

        var warn = new List<string>();
        if (PackService.OtherGameVersion(p, g))
            warn.Add("This pack was made with another version of the game. Its settings still apply; a shader recipe in it won't be used.");
        if (!g.IsInstalled) warn.Add("Glidepath isn't installed in this game yet: installing the pack installs it too.");
        TxtPackWarn.Text = Loc.T(string.Join(" ", warn));
        TxtPackWarn.Visibility = warn.Count > 0 ? Visibility.Visible : Visibility.Collapsed;

    }

    static string ResultLine(PackResult r)
    {
        var bits = new List<string>();
        if (r.AvgFps is double a) bits.Add($"{a:F0} fps average");
        if (r.Low1Fps is double l1) bits.Add($"1% low {l1:F0} fps");
        if (r.Low01Fps is double l01) bits.Add($"0.1% low {l01:F0} fps");
        if (r.WorstMs is double w) bits.Add($"worst frame {w:F0} ms");
        string head = r.Label + (r.Date.Length > 0 ? $" ({r.Date})" : "");
        return head + ": " + string.Join(" · ", bits) + (r.Notes.Length > 0 ? ". " + r.Notes : "");
    }

    /// <param name="keepSettings">Install button: what the player set before installing stays (the setup card's button puts the setup in).</param>
    void InstallPack(bool keepSettings)
    {
        var g = _game;
        if (g == null || SelectedPack is not GamePack p) return;
        if (!ConfirmRisk(g) || !ConfirmLeave()) return;
        bool hadIni = File.Exists(IniService.IniPath(g));
        keepSettings &= hadIni;
        var boxes = PackExtras.Children.OfType<CheckBox>().ToList();
        if (!Advanced)
            // the tick boxes and what they mean are on the Settings tab, out of sight: ask about each here
            foreach (var box in boxes.Where(b => b.IsChecked == true))
                if ((p.BuiltIn ? p : Packs.BuiltIn(g))?.Extras.FirstOrDefault(x => x.Id == (string)box.Tag) is { } extra && !Packs.ExtraPresent(g, extra))
                    box.IsChecked = Loc.Box(this, Loc.T("There are extra fixes for this game:") + "\n\n" + Loc.T(extra.Label) + "\n" + Loc.T(extra.Info) + "\n\n" +
                                                  Loc.T("Add them? You can also do that later: Show advanced, Settings, Setup."), "Install Glidepath", MessageBoxButton.YesNo, MessageBoxImage.Question) == MessageBoxResult.Yes;
        var ids = boxes.Where(c => c.IsChecked == true).Select(c => (string)c.Tag).ToList();

        var what = new List<string>();
        if (!g.IsInstalled || (!keepSettings && g.Install == InstallState.UpdateAvailable)) what.Add($"• Glidepath ({g.ProxyDll})");   // or its newest version
        if (!string.IsNullOrEmpty(p.Settings) && !keepSettings) what.Add(hadIni
            ? "• its settings (your current ones are kept as glidepath.ini.before-pack)" : "• its settings");
        if (!string.IsNullOrEmpty(p.Recipe)) what.Add("• its shader recipe");
        if (!string.IsNullOrEmpty(p.RtRecipe)) what.Add("• its ray tracing recipe");
        foreach (var c in boxes.Where(c => c.IsChecked == true)) what.Add("• " + ((string)c.Content).Replace(" (installed)", ""));
        if (p.Data.Count > 0) what.Add("• the lists its fixes learned in the tester's play, added to yours");
        if (Loc.Box(this, $"Install “{p.Title}” in {g.Name}?\n\nThis puts in:\n" + string.Join("\n", what) +
                                  "\n\nClose the game first if it's running.", "Install a game pack", MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK)
            return;
        try
        {
            if (!g.IsInstalled)
            {
                bool locked = g.IsLocked && _ini.WouldReplace(g);   // its DLL is there and locked, only glidepath.ini is missing
                bool lockedGone = LockedButGone(g);
                if (locked && !ConfirmUnlock(g) || lockedGone && !ConfirmOtherVersion(g)) return;
                _ini.InstallOrUpdate(g, SelectedSetupFile, overwriteIni: false, evenIfLocked: locked);   // makes a glidepath.ini only when there is none
                if (lockedGone) VersionKeepService.SetLocked(g, true);
            }
            else if (!keepSettings && !BringUpToDate(g)) return;
            var res = Packs.Install(g, p, ids, keepSettings, newSettings: !hadIni);
            // what the player set before installing isn't sized, only what still is as the setup has it
            if (!string.IsNullOrEmpty(p.Settings) && OptimizerService.FitNewSettings(_ini, g, _hw, keepSettings ? SelectedSetupFile : null) > 0) res.Done.Add("memory limits for this graphics card");
            ShowGame(g, askToSave: false);
            RefreshLibraryHeader();
            if (res.Warnings.Count > 0)
                Loc.Box(this, $"“{p.Title}” is installed, with these notes:\n\n" + string.Join("\n\n", res.Warnings), "Install a game pack",
                                MessageBoxButton.OK, MessageBoxImage.Information);
            else ShowToast(Loc.F("“{0}” installed: ", Loc.T(p.Title)) + string.Join(Loc.T(", "), res.Done.Select(Loc.T)) + Loc.T("."));
        }
        catch (UnauthorizedAccessException)
        {
            ShowError("Windows didn't allow copying into the game's folder. Close the game if it's running, or run Glidepath as administrator.");
        }
        catch (IOException ex) when (ex.HResult == unchecked((int)0x80070020))
        {
            ShowError("The game is running, so its files are in use. Close the game and try again.");
        }
        catch (Exception ex) { ShowError("Couldn't install the pack: ", ex); }
    }

    void PackUndo_Click(object sender, RoutedEventArgs e)
    {
        var g = _game;
        if (g == null) return;
        string ini = IniService.IniPath(g), old = ini + ".before-pack";
        if (!File.Exists(old)) return;
        if (Loc.Box(this, $"Put back the settings {g.Name} had before the last setup change?\n\nChanges made since then are lost. Fixes a pack added stay in place.",
                            "Put my old settings back", MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        try
        {
            IniService.UndoSetup(ini);
            ShowGame(g, askToSave: false);
            ShowToast("Your old settings are back.");
        }
        catch (Exception ex) { ShowError("Couldn't put the settings back: " + ex.Message); }
    }

    void PackImport_Click(object sender, RoutedEventArgs e)
    {
        var g = _game;
        if (g == null) return;
        var dlg = new OpenFileDialog { Title = $"Import a game pack for {g.Name}", Filter = PackService.FileFilter };
        if (dlg.ShowDialog(this) != true) return;
        try
        {
            var p = Packs.Import(dlg.FileName, g);
            RefreshSetupCard(p.Dir);
            ShowToast($"Imported “{p.Title}”. Look it over, then press 'Use this setup'.");
        }
        catch (InvalidDataException ex) { ShowError("That pack can't be used: " + ex.Message); }
        catch (Exception ex) { ShowError("Couldn't import the pack: " + ex.Message); }
    }

    void PackRemove_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null || SelectedPack is not GamePack p || p.BuiltIn) return;
        if (Loc.Box(this, $"Remove “{p.Title}” from the list?\n\nNothing in the game's folder changes.", "Remove a pack",
                            MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        try { Packs.DeleteImported(p); }
        catch (Exception ex) { ShowError("Couldn't remove the pack: " + ex.Message); }
        RefreshSetupCard();
    }

    void PackExport_Click(object sender, RoutedEventArgs e)
    {
        var g = _game;
        if (g == null) return;
        if (!ConfirmLeave()) return;   // unsaved changes would be missing from the pack
        int stutterMs = StutterLimit();
        var pv = Packs.Preview(g, stutterMs);
        var w = new ExportPackWindow(g, pv, _hw, _settings.Current.PackAuthor) { Owner = this };
        if (w.ShowDialog() != true) return;
        var o = w.Options;
        var dlg = new SaveFileDialog
        {
            Title = "Save the game pack",
            FileName = PackService.SafeName($"{g.Name} - {o.Title}") + ".gppack",
            Filter = PackService.FileFilter,
            InitialDirectory = Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments),
        };
        if (dlg.ShowDialog(this) != true) return;
        try
        {
            Packs.Export(g, o, _hw, stutterMs, dlg.FileName);
            if (_settings.Current.PackAuthor != o.Author) { _settings.Current.PackAuthor = o.Author; _settings.Save(); }
            ShowToast($"Pack saved: {Path.GetFileName(dlg.FileName)}. Anyone with Glidepath Manager can import it.");
        }
        catch (Exception ex) { ShowError("Couldn't save the pack: " + ex.Message); }
    }
}
