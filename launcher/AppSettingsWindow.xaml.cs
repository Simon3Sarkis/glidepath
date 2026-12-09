using System.Diagnostics;
using System.Reflection;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Navigation;
using GlidepathManager.Services;
using Microsoft.Win32;

namespace GlidepathManager;

public partial class AppSettingsWindow : Window
{
    private readonly AppSettingsService _settings;
    private readonly AppPaths _paths;
    private readonly string _themeAtOpen;
    private bool _saved;

    /// <summary>True when the user asked for all covers to be downloaded again.</summary>
    public bool ClearCoverCache { get; private set; }

    /// <summary>True when "Check now" found a newer release; the main window shows the update bar.</summary>
    public bool UpdateFound { get; private set; }

    public AppSettingsWindow(AppSettingsService settings, AppPaths paths)
    {
        InitializeComponent();
        Loc.Attach(this);
        _settings = settings;
        _paths = paths;
        _themeAtOpen = settings.Current.Theme;

        foreach (ComboBoxItem item in CmbTheme.Items)
            if ((string)item.Tag == settings.Current.Theme) CmbTheme.SelectedItem = item;
        if (CmbTheme.SelectedItem == null) CmbTheme.SelectedIndex = 0;
        var langs = new List<Loc.Language> { new("auto", Loc.T("Same as Windows")) };
        langs.AddRange(Loc.Languages);
        CmbLanguage.ItemsSource = langs;
        CmbLanguage.SelectedItem = langs.FirstOrDefault(l => l.Code == settings.Current.Language) ?? langs[0];

        TxtKey.Password = settings.Current.SteamGridDbKey;
        ChkUpdates.IsChecked = settings.Current.CheckForUpdates;
        foreach (var f in settings.Current.ExtraLibraryFolders) LstFolders.Items.Add(f);
        LstFolders.SelectionChanged += (_, _) => BtnRemoveFolder.IsEnabled = LstFolders.SelectedItem != null;

        var v = Assembly.GetExecutingAssembly().GetName().Version;
        TxtVersion.Text = Loc.T($"Glidepath Manager {v?.Major}.{v?.Minor}.{v?.Build}");
        Closed += (_, _) => { if (!_saved) App.ApplyTheme(_themeAtOpen); };
    }

    string SelectedTheme => (CmbTheme.SelectedItem as ComboBoxItem)?.Tag as string ?? "System";

    // preview the theme right away; Cancel puts the old one back
    void Theme_Changed(object sender, SelectionChangedEventArgs e) { if (IsLoaded) App.ApplyTheme(SelectedTheme); }

    void Key_Changed(object sender, RoutedEventArgs e) => TxtKeyResult.Visibility = Visibility.Collapsed;

    async void TestKey_Click(object sender, RoutedEventArgs e)
    {
        string key = TxtKey.Password.Trim();
        TxtKeyResult.Visibility = Visibility.Visible;
        if (key.Length == 0) { TxtKeyResult.Text = Loc.T("Paste a key first."); return; }
        BtnTest.IsEnabled = false;
        TxtKeyResult.Text = Loc.T("Checking…");
        string? problem = await CoverService.TestKeyAsync(key);
        TxtKeyResult.Text = Loc.T(problem ?? "✓ The key works.");
        BtnTest.IsEnabled = true;
    }

    void GetKey_Click(object sender, RoutedEventArgs e) => Open("https://www.steamgriddb.com/profile/preferences/api");

    void ClearCovers_Click(object sender, RoutedEventArgs e)
    {
        ClearCoverCache = true;
        TxtClearNote.Visibility = Visibility.Visible;
    }

    async void CheckNow_Click(object sender, RoutedEventArgs e)
    {
        BtnCheckNow.IsEnabled = false;
        TxtCheckResult.Text = Loc.T("Checking…");
        try
        {
            var release = await new UpdateService(_paths).CheckAsync();
            UpdateFound = release != null;
            TxtCheckResult.Text = Loc.T(release == null ? $"✓ You have the newest version ({UpdateService.CurrentVersion})."
                                                  : $"Glidepath {release.Version} is available. Close this window to update.");
        }
        catch (Exception ex) { TxtCheckResult.Text = Loc.T("Couldn't reach GitHub: " + ex.Message); }
        BtnCheckNow.IsEnabled = true;
    }

    void AddFolder_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new OpenFolderDialog { Title = "Choose a folder that contains games" };
        if (dlg.ShowDialog(this) != true) return;
        if (!LstFolders.Items.Cast<string>().Any(f => string.Equals(f, dlg.FolderName, StringComparison.OrdinalIgnoreCase)))
            LstFolders.Items.Add(dlg.FolderName);
    }

    void RemoveFolder_Click(object sender, RoutedEventArgs e)
    {
        if (LstFolders.SelectedItem != null) LstFolders.Items.Remove(LstFolders.SelectedItem);
    }

    void Info_Click(object sender, RoutedEventArgs e)
    {
        if ((sender as FrameworkElement)?.Tag is not string s) return;
        var parts = s.Split('|');
        Loc.Box(this, parts.Length > 1 ? parts[1] : s, parts[0], MessageBoxButton.OK, MessageBoxImage.Information);
    }

    void Link_Navigate(object sender, RequestNavigateEventArgs e) { Open(e.Uri.AbsoluteUri); e.Handled = true; }

    void OpenAppData_Click(object sender, RoutedEventArgs e) =>
        Process.Start(new ProcessStartInfo("explorer.exe", $"\"{_paths.AppDataDir}\"") { UseShellExecute = true });

    static void Open(string url)
    {
        try { Process.Start(new ProcessStartInfo(url) { UseShellExecute = true }); } catch { }
    }

    /// <summary>The language was changed: the app restarts to show it.</summary>
    public bool LanguageChanged { get; private set; }

    void Save_Click(object sender, RoutedEventArgs e)
    {
        _settings.Current.Theme = SelectedTheme;
        string langBefore = _settings.Current.Language;
        _settings.Current.Language = (CmbLanguage.SelectedItem as Loc.Language)?.Code ?? "auto";
        LanguageChanged = Loc.Resolve(langBefore) != Loc.Resolve(_settings.Current.Language);
        _settings.Current.SteamGridDbKey = TxtKey.Password.Trim();
        _settings.Current.ExtraLibraryFolders = LstFolders.Items.Cast<string>().ToList();
        _settings.Current.CheckForUpdates = ChkUpdates.IsChecked == true;
        try { _settings.Save(); }
        catch (Exception ex)
        {
            Loc.Box(this, "Couldn't save the app settings: " + ex.Message, "Glidepath", MessageBoxButton.OK, MessageBoxImage.Warning);
            return;
        }
        _saved = true;
        DialogResult = true;
    }
}
