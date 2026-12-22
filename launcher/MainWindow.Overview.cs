using System.IO;
using System.Windows;
using System.Windows.Controls;
using GlidepathManager.Models;
using GlidepathManager.Services;

namespace GlidepathManager;

// The Overview tab: is Glidepath on, are the shaders ready, does the memory use fit this card, how did the last session go.
// Everything else is "advanced" and hidden until the player asks for it.
public partial class MainWindow
{
    /// <summary>"See details" shows the other tabs for this visit only; the button at the bottom is remembered.</summary>
    bool _advancedNow;
    bool _ovFilling;
    bool Advanced => _settings.Current.ShowAdvanced || _advancedNow;

    void ApplyAdvanced()
    {
        var v = Advanced ? Visibility.Visible : Visibility.Collapsed;
        if (!Advanced) TabOverview.IsSelected = true;
        TabOverview.Visibility = v;   // one tab alone needs no header; its page stays on screen
        TabSettings.Visibility = TabSessions.Visibility = TabShaders.Visibility = TabInfo.Visibility = v;
        BtnFolder.Visibility = v;
        BtnStutterTest.Visibility = Advanced || _stutterTest != null ? Visibility.Visible : Visibility.Collapsed;
        MenuStutterEnd.Visibility = _stutterTest != null ? Visibility.Visible : Visibility.Collapsed;
        TxtAdvanced.Text = Loc.T(Advanced ? "Hide advanced" : "Show advanced");
        TxtAdvancedSub.Visibility = Advanced ? Visibility.Collapsed : Visibility.Visible;
        RefreshVersionButtons();
        RefreshMainButtons();
    }

    /// <summary>One button stands out: Install or Update when there's something to do, otherwise Play.</summary>
    void RefreshMainButtons()
    {
        if (_game is not { } g) return;
        bool install = g.Install == InstallState.NotInstalled || (g.Install == InstallState.UpdateAvailable && !g.IsLocked);
        void Accent(Button b, TextBlock icon, bool on)
        {
            if (on) b.SetResourceReference(StyleProperty, "AccentButtonStyle"); else b.ClearValue(StyleProperty);
            icon.SetResourceReference(TextBlock.ForegroundProperty, on ? "TextOnAccentFillColorPrimaryBrush" : "TextFillColorPrimaryBrush");
        }
        Accent(BtnInstall, IcoInstall, install);
        Accent(BtnPlay, IcoPlay, !install);
        BtnInstall.Visibility = install || Advanced ? Visibility.Visible : Visibility.Collapsed;
        MenuReinstall.Visibility = g.IsInstalled ? Visibility.Visible : Visibility.Collapsed;
        MenuReinstall.Header = Loc.T(g.Install == InstallState.UpdateAvailable ? $"Update to v{g.LatestVersion}" : "Install Glidepath again");
    }

    void Advanced_Click(object sender, RoutedEventArgs e)
    {
        bool show = !Advanced;
        if (!show && !ConfirmLeave()) return;   // the save bar's settings would be out of sight
        _advancedNow = false;
        _settings.Current.ShowAdvanced = show;
        try { _settings.Save(); } catch { }
        ApplyAdvanced();
    }

    void OvSession_Click(object sender, RoutedEventArgs e)
    {
        _advancedNow = true;
        ApplyAdvanced();
        TabSessions.IsSelected = true;
    }

    bool IsSwitchedOn(Dictionary<string, string> ini) => !ini.TryGetValue("Glidepath:Enabled", out var v) || v.Trim() != "0";

    void RefreshOverview()
    {
        var g = _game;
        if (g == null) return;
        var ini = CurrentIniValues();
        bool on = g.IsInstalled && IsSwitchedOn(ini);
        bool memory = OptimizerService.LimitsMemory(ini);

        // ---- on or off
        _ovFilling = true; TglOv.IsChecked = on; _ovFilling = false;
        TglOv.Visibility = g.IsInstalled ? Visibility.Visible : Visibility.Collapsed;
        IcoOvState.Text = on ? "\uE73E" : "\uE946";
        IcoOvState.SetResourceReference(TextBlock.ForegroundProperty, on ? "SystemFillColorSuccessBrush" : "TextFillColorSecondaryBrush");
        TxtOvState.Text = Loc.T(!g.IsInstalled ? "Glidepath isn't in this game yet"
            : !on ? "Glidepath is off in this game"
            : g.Shaders == ShaderState.NeedsPreparing ? "Glidepath is on" : "Glidepath is on and ready");
        TxtOvStateSub.Text = Loc.T(!g.IsInstalled
                ? (g.HasProfile ? "Click Install Glidepath above. The settings tested for this game are used; there's nothing to set up."
                                : "Click Install Glidepath above. There's no tested setup for this game yet, so it starts with the safe basics.")
            : !on ? "The game runs as if Glidepath weren't there. Your settings are kept."
            : g.HasProfile ? "It uses the settings tested for this game. Just play."
            : memory ? "It uses general settings; there's no tested setup for this game yet. Just play."
            : "It remembers the shaders this game builds, so they're ready the next time. Just play.");
        BtnOvStronger.Visibility = on && !g.HasProfile && !memory && g.Api != "D3D11" && _variants.Count > 2 ? Visibility.Visible : Visibility.Collapsed;

        // ---- shaders
        bool tool = File.Exists(_paths.PrecompileExe);
        OvShaders.Visibility = on ? Visibility.Visible : Visibility.Collapsed;
        if (_prepareCts == null)
        {
            bool needs = g.HasPipelinesFile && g.NeedsRebake && tool;
            TxtOvShaders.Text = Loc.T(g.Shaders switch
            {
                ShaderState.NotRecorded => "Shaders: play once first",
                ShaderState.NeedsPreparing => "Shaders need preparing",
                _ => "Shaders are ready",
            });
            TxtOvShadersSub.Text = Loc.T(g.CacheDetail);
            BtnOvPrepare.Visibility = needs ? Visibility.Visible : Visibility.Collapsed;
            BtnOvPrepare.IsEnabled = true;
        }

        // ---- memory for this card
        bool showMemory = on && memory && _hw.VramMB > 0;
        OvMemory.Visibility = showMemory ? Visibility.Visible : Visibility.Collapsed;
        if (showMemory)
        {
            bool fits = OptimizerService.FitsCard(g, _hw, ini);
            string gb = $"{_hw.VramMB / 1024.0:F0}";
            TxtOvMemory.Text = Loc.F(fits ? "Memory use fits your graphics card ({0} GB)" : "Memory use is too high for your graphics card ({0} GB)", gb);
            TxtOvMemorySub.Text = Loc.T(fits ? "Glidepath leaves the game the memory it needs."
                                             : "These settings were made for a card with more memory. One click lowers them; nothing else changes.");
            BtnOvFit.Visibility = fits ? Visibility.Collapsed : Visibility.Visible;
        }
    }

    /// <summary>One line about the last session. Null texts: it's still being read.</summary>
    void ShowOverviewSession(LogSummary? log, FrameStats? fs, bool has, int stutterMs)
    {
        OvSession.Visibility = _game?.IsInstalled == true ? Visibility.Visible : Visibility.Collapsed;
        BtnOvSession.Visibility = has ? Visibility.Visible : Visibility.Collapsed;
        if (!has)
        {
            TxtOvSession.Text = Loc.T(log == null ? "Reading the last session…" : "No session yet");
            TxtOvSessionSub.Text = log == null ? "" : Loc.T("Play the game for a few minutes, then come back here to see how it ran.");
            return;
        }
        double ms = fs != null ? 1000.0 / fs.AvgFps : log!.OverallAvgMs;
        long n = fs != null ? fs.Stutters : log!.TotalHitches;
        string fps = ms > 0 ? $"{1000.0 / ms:F0}" : "–";
        // a game whose normal frame is close to the limit would have nearly every frame counted
        TxtOvSession.Text = ms > stutterMs * 0.75 ? Loc.F("Last session: {0} FPS", fps)
            : n == 0 ? Loc.F("Last session: {0} FPS, no stutters", fps)
            : n == 1 ? Loc.F("Last session: {0} FPS, 1 stutter", fps)
            : Loc.F("Last session: {0} FPS, {1} stutters in {2} min", fps, $"{n:N0}", $"{Math.Max(1, (fs?.Seconds ?? log!.SessionSeconds) / 60):F0}");
        // the main cause when it has a name, else when it was
        bool named = WhyCard.Visibility == Visibility.Visible && n > 0 && TxtWhyHeadline.Text != Loc.F("Mostly: {0}.", Loc.T("Cause not named yet"));
        TxtOvSessionSub.Text = named ? TxtWhyHeadline.Text : TxtSessionWhen.Text;
    }

    void OvToggle_Changed(object sender, RoutedEventArgs e)
    {
        var g = _game;
        if (g == null || _ovFilling) return;
        bool on = TglOv.IsChecked == true;
        if (!ConfirmLeave()) { RefreshOverview(); return; }
        try
        {
            string path = IniService.IniPath(g);
            // "Everything off" leaves a file with nothing else in it: switching on again brings the game's own setup back
            if (on && (!File.Exists(path) || IniService.Read(path).Keys.All(k => k.Equals("Glidepath:Enabled", StringComparison.OrdinalIgnoreCase))))
            {
                IniService.KeepBeforeSetup(path);
                File.Copy(_ini.TemplateFor(g, _defaultVariant?.File), path, true);
                OptimizerService.FitNewSettings(_ini, g, _hw);
            }
            _ini.Write(g, new[] { ("Glidepath", "Enabled", on ? "1" : "0") });
            ShowToast(on ? Loc.F("Glidepath is on in {0} from the next start.", g.Name) : Loc.F("Glidepath is off in {0} from the next start.", g.Name));
        }
        catch (Exception ex) { ShowError("Couldn't change the settings: " + ex.Message); }
        LoadSettings();
        RefreshOverview();
    }

    /// <summary>A game without a tested setup: from the safe basics to the general setup for its engine.</summary>
    void OvStronger_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        string file = _game.Engine.StartsWith("UE") ? "Generic-UE5.ini" : "Generic-DX12.ini";
        if (CmbSetup.Items.OfType<SetupChoice>().FirstOrDefault(c => c.Variant?.File == file) is not { } pick) return;
        CmbSetup.SelectedItem = pick;
        UseSetup_Click(sender, e);
    }

    void OvFit_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null || !ConfirmLeave()) return;
        try
        {
            IniService.KeepBeforeSetup(IniService.IniPath(_game));
            OptimizerService.FitNewSettings(_ini, _game, _hw);
            ShowToast("Done. The new memory limits are used from the next start.");
        }
        catch (Exception ex) { ShowError("Couldn't change the settings: " + ex.Message); }
        LoadSettings();
        RefreshOverview();
    }
}
