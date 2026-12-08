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

    void RefreshPackCard(string? selectDir = null)
    {
        var g = _game!;
        var list = Packs.PacksFor(g);
        string? keep = selectDir ?? (CmbPack.SelectedItem as GamePack)?.Dir;
        _packFilling = true;
        CmbPack.ItemsSource = list;
        CmbPack.SelectedItem = list.FirstOrDefault(p => p.Dir == keep) ?? list.FirstOrDefault();
        _packFilling = false;
        TxtPackIntro.Text = list.Count == 0
            ? "There's no tested pack for this game yet. If someone shared one (a .gppack file), import it. Once your own setup runs well, share it with 'Share my setup'."
            : "A tested setup for this game: settings, optional fixes and the results it gave. Install it, then change anything you like below.";
        PackBody.Visibility = list.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        BtnPackExport.IsEnabled = File.Exists(IniService.IniPath(g));
        BtnPackExport.ToolTip = BtnPackExport.IsEnabled ? "Save your setup, recipe and results as a .gppack file to share."
                                                        : "Install Glidepath in this game first.";
        ShowPackDetails();
    }

    void Pack_Changed(object sender, SelectionChangedEventArgs e) { if (!_packFilling && _game != null) ShowPackDetails(); }

    void ShowPackDetails()
    {
        var g = _game;
        if (g == null || CmbPack.SelectedItem is not GamePack p) return;

        string by = p.BuiltIn ? "Tested by the Glidepath author" : string.IsNullOrWhiteSpace(p.Author) ? "Shared by a player" : $"Shared by {p.Author}";
        var t = p.TestedOn;
        var parts = t == null ? new List<string>() : new[]
        {
            t.Cpu, t.Gpu, string.IsNullOrWhiteSpace(t.Driver) ? "" : $"driver {t.Driver}", t.RamGB is int ram ? $"{ram} GB RAM" : "", t.Resolution,
        }.Where(x => !string.IsNullOrWhiteSpace(x)).ToList();
        string when = p.Created.Length == 0 ? "" : $" Made {p.Created}" + (p.GlidepathVersion.Length > 0 ? $" with Glidepath {p.GlidepathVersion}." : ".");
        TxtPackTested.Text = by + (parts.Count > 0 ? " on " + string.Join(", ", parts) : "") + "." + when;

        PackResults.Children.Clear();
        foreach (var r in p.Results)
            PackResults.Children.Add(new TextBlock { Text = ResultLine(r), Style = (Style)FindResource("BodyText"), TextWrapping = TextWrapping.Wrap, Margin = new Thickness(0, 2, 0, 0) });
        if (p.Results.Count == 0)
            PackResults.Children.Add(new TextBlock { Text = "No measured results in this pack.", Style = (Style)FindResource("CaptionText") });

        TxtPackNotes.Text = p.Notes;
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
                Content = def.Label + (present ? " (installed)" : ""),
                IsChecked = present || ex.Recommended,
                Tag = def.Id,
                Margin = new Thickness(0, 4, 0, 0),
            };
            PackExtras.Children.Add(cb);
            if (def.Info.Length > 0)
                PackExtras.Children.Add(new TextBlock { Text = def.Info, Style = (Style)FindResource("CaptionText"), TextWrapping = TextWrapping.Wrap, Margin = new Thickness(28, 2, 0, 4) });
        }
        PackExtras.Visibility = PackExtras.Children.Count > 0 ? Visibility.Visible : Visibility.Collapsed;

        var warn = new List<string>();
        if (PackService.OtherGameVersion(p, g))
            warn.Add("This pack was made with another version of the game. Its settings still apply; a shader recipe in it won't be used.");
        if (!g.IsInstalled) warn.Add("Glidepath isn't installed in this game yet: installing the pack installs it too.");
        TxtPackWarn.Text = string.Join(" ", warn);
        TxtPackWarn.Visibility = warn.Count > 0 ? Visibility.Visible : Visibility.Collapsed;

        BtnPackInstall.Content = g.IsInstalled ? "Install this pack" : "Install Glidepath with this pack";
        BtnPackRemove.Visibility = p.BuiltIn ? Visibility.Collapsed : Visibility.Visible;
        BtnPackUndo.Visibility = File.Exists(IniService.IniPath(g) + ".before-pack") ? Visibility.Visible : Visibility.Collapsed;
        var rec = Packs.Record(g);
        TxtPackState.Text = rec == null ? "" : $"Last pack installed here: “{rec.Title}”, {rec.InstalledUtc.ToLocalTime():d MMM yyyy}.";
        TxtPackState.Visibility = rec == null ? Visibility.Collapsed : Visibility.Visible;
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

    void PackInstall_Click(object sender, RoutedEventArgs e)
    {
        var g = _game;
        if (g == null || CmbPack.SelectedItem is not GamePack p) return;
        if (!ConfirmLeave()) return;
        var boxes = PackExtras.Children.OfType<CheckBox>().ToList();
        var ids = boxes.Where(c => c.IsChecked == true).Select(c => (string)c.Tag).ToList();

        var what = new List<string>();
        if (!g.IsInstalled) what.Add($"• Glidepath ({g.ProxyDll})");
        if (!string.IsNullOrEmpty(p.Settings)) what.Add(File.Exists(IniService.IniPath(g))
            ? "• its settings (your current ones are kept as glidepath.ini.before-pack)" : "• its settings");
        if (!string.IsNullOrEmpty(p.Recipe)) what.Add("• its shader recipe");
        foreach (var c in boxes.Where(c => c.IsChecked == true)) what.Add("• " + ((string)c.Content).Replace(" (installed)", ""));
        if (p.Data.Count > 0) what.Add("• the lists its fixes learned in the tester's play, added to yours");
        if (MessageBox.Show(this, $"Install “{p.Title}” in {g.Name}?\n\nThis puts in:\n" + string.Join("\n", what) +
                                  "\n\nClose the game first if it's running.", "Install a game pack", MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK)
            return;
        try
        {
            if (!g.IsInstalled) _ini.InstallOrUpdate(g, null, overwriteIni: true);
            var res = Packs.Install(g, p, ids);
            ShowGame(g, askToSave: false);
            RefreshLibraryHeader();
            if (res.Warnings.Count > 0)
                MessageBox.Show(this, $"“{p.Title}” is installed, with these notes:\n\n" + string.Join("\n\n", res.Warnings), "Install a game pack",
                                MessageBoxButton.OK, MessageBoxImage.Information);
            else ShowToast($"“{p.Title}” installed: " + string.Join(", ", res.Done) + ".");
        }
        catch (UnauthorizedAccessException)
        {
            ShowError("Windows didn't allow copying into the game's folder. Close the game if it's running, or run Glidepath as administrator.");
        }
        catch (IOException ex) when (ex.HResult == unchecked((int)0x80070020))
        {
            ShowError("The game is running, so its files are in use. Close the game and try again.");
        }
        catch (Exception ex) { ShowError("Couldn't install the pack: " + ex.Message); }
    }

    void PackUndo_Click(object sender, RoutedEventArgs e)
    {
        var g = _game;
        if (g == null) return;
        string ini = IniService.IniPath(g), old = ini + ".before-pack";
        if (!File.Exists(old)) return;
        if (MessageBox.Show(this, $"Put back the settings {g.Name} had before the last pack install?\n\nChanges made since then are lost. Fixes the pack added stay in place.",
                            "Put my old settings back", MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        try
        {
            File.Copy(old, ini, true);
            File.Delete(old);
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
            RefreshPackCard(p.Dir);
            ShowToast($"Imported “{p.Title}”. Look it over, then press 'Install this pack'.");
        }
        catch (InvalidDataException ex) { ShowError("That pack can't be used: " + ex.Message); }
        catch (Exception ex) { ShowError("Couldn't import the pack: " + ex.Message); }
    }

    void PackRemove_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null || CmbPack.SelectedItem is not GamePack p || p.BuiltIn) return;
        if (MessageBox.Show(this, $"Remove “{p.Title}” from the list?\n\nNothing in the game's folder changes.", "Remove a pack",
                            MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        try { Packs.DeleteImported(p); }
        catch (Exception ex) { ShowError("Couldn't remove the pack: " + ex.Message); }
        RefreshPackCard();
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
