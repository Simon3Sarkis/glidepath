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
        // the ⋯ menu: what a normal player needs, the rest with "Show advanced"
        foreach (var m in new Control[] { MenuFolder, MenuStutterTest, MenuFilesLine, MenuOpenIni, MenuOpenLog, MenuClearAll }) m.Visibility = v;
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
        TxtInstall.Text = Loc.T(g.Install switch
        {
            InstallState.NotInstalled => "Install Glidepath",
            InstallState.UpdateAvailable => $"Update to v{g.LatestVersion}",
            _ => "Reinstall",
        });
        IcoInstall.Text = g.Install == InstallState.UpToDate ? "\uE72C" : "\uE896";
        BtnInstall.ToolTip = Loc.T(g.Install switch
        {
            InstallState.NotInstalled => $"Copies Glidepath ({g.ProxyDll}) and its settings into the game's folder.",
            InstallState.UpdateAvailable => "Replaces the Glidepath DLL with the newest one. Your settings are kept.",
            _ => "Copies the Glidepath DLL again. Your settings are kept.",
        });
        BtnInstall.Visibility = install || Advanced ? Visibility.Visible : Visibility.Collapsed;
        // a locked game's update isn't on the main button: this is the way to it
        MenuReinstall.Visibility = g.IsInstalled && (Advanced || g.Install == InstallState.UpdateAvailable) ? Visibility.Visible : Visibility.Collapsed;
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
        if (show) RefreshRecipeCard();
    }

    void OvSession_Click(object sender, RoutedEventArgs e)
    {
        _advancedNow = true;
        ApplyAdvanced();
        RefreshRecipeCard();   // not filled in while the Shaders tab was out of sight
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
        bool dx11 = g.Api == "D3D11", safe = on && _safe != null;
        // before 0.7.6 the DLL didn't know the switch
        bool canSwitch = GameEntry.VersionCompare(g.InstalledVersion.Length > 0 ? g.InstalledVersion : g.LatestVersion, "0.7.6") >= 0;
        bool tested = g.HasProfile && (!on || g.IsLocked || SetupService.SameFixes(IniService.IniPath(g), _ini.TemplateFor(g, null)));
        string? start = string.IsNullOrEmpty(g.Spec?.Start) ? null : g.Spec.Start;
        bool extras = !on && g.IsInstalled && Packs.Record(g) is { Extras.Count: > 0 };

        // ---- on or off
        _ovFilling = true; TglOv.IsChecked = on; _ovFilling = false;
        TglOv.Visibility = g.IsInstalled ? Visibility.Visible : Visibility.Collapsed;
        TglOv.IsEnabled = canSwitch;
        TglOv.ToolTip = canSwitch ? null : Loc.T("Update Glidepath in this game to use the switch.");
        IcoOvState.Text = safe ? "\uE7BA" : on ? "\uE73E" : g.DllRemoved ? "\uE7BA" : "\uE946";
        IcoOvState.SetResourceReference(TextBlock.ForegroundProperty,
            safe ? "SystemFillColorCautionBrush" : on ? "SystemFillColorSuccessBrush" : g.DllRemoved ? "SystemFillColorCautionBrush" : "TextFillColorSecondaryBrush");
        TxtOvState.Text = Loc.T(g.DllRemoved ? "Glidepath's file is gone from this game"
            : !g.IsInstalled ? "Glidepath isn't in this game yet"
            : !on ? "Glidepath is off in this game"
            : safe ? "Glidepath is in safe mode"
            : g.Shaders == ShaderState.NeedsPreparing ? "Glidepath is on" : "Glidepath is on and ready");
        TxtOvStateSub.Text = Loc.T(g.DllRemoved ? "Something removed it, most likely your antivirus by mistake. Look in its history (in Windows Security: Protection history), then click Install Glidepath to put the file back. Your settings are still here."
            : !g.IsInstalled
                ? (g.HasProfile ? "Click Install Glidepath above. The settings tested for this game are used; there's nothing to set up."
                                : "Click Install Glidepath above. There's no tested setup for this game yet, so it starts with the safe basics.")
            : !on ? (extras ? "The game runs without Glidepath. The extra fixes that came with its setup stay on; uninstalling Glidepath can remove them. Your settings are kept."
                            : "The game runs as if Glidepath weren't there. Your settings are kept.")
            : safe ? (_safe!.Level >= 2 ? "The game kept crashing, so Glidepath does nothing in it for now. The message above says what happens next."
                                        : "The game crashed, so parts of Glidepath are off for now. The message above says what happens next.")
            : !g.CanUseGlidepath ? "Glidepath doesn't do anything in this game: it needs DirectX 11 or 12."
            : dx11 ? "This game uses DirectX 11. Glidepath gives it the frame rate limit, the stats panel and benchmarks; the stutter fixes need DirectX 12."
            : g.IsLocked && g.HasProfile ? (start == null ? "Its version and settings are kept as they are, because the game runs well. Just play." : "Its version and settings are kept as they are, because the game runs well.")
            : tested ? (start == null ? "It uses the settings tested for this game. Just play." : "It uses the settings tested for this game.")
            : g.HasProfile ? "It uses settings of its own. There's a tested setup for this game that differs from them."
            : memory ? "It uses general settings; there's no tested setup for this game yet. Just play."
            : "It remembers the shaders this game builds, so they're ready the next time. Just play.");
        if (start != null && !g.DllRemoved && (on || !g.IsInstalled)) TxtOvStateSub.Text += "\n" + Loc.T(start);
        bool offerTested = on && g.HasProfile && !tested && !safe;
        BtnOvStronger.Content = Loc.T(offerTested ? "Use the tested setup" : "Try stronger fixes");
        BtnOvStronger.Visibility = offerTested || (on && !g.HasProfile && !memory && !dx11 && !safe && _variants.Count > 2) ? Visibility.Visible : Visibility.Collapsed;

        // ---- shaders
        bool tool = File.Exists(_paths.PrecompileExe);
        OvShaders.Visibility = on && !dx11 && g.CanUseGlidepath ? Visibility.Visible : Visibility.Collapsed;
        BtnOvCancel.Visibility = ProgOv.Visibility = Visibility.Collapsed;
        if (_preparing != null && _preparing.Id == g.Id) ShowPreparing();
        else
        {
            bool needs = CanPrepare(g) && g.NeedsRebake && tool;
            TxtOvShaders.Text = Loc.T(g.Shaders switch
            {
                ShaderState.NotRecorded => "Shaders: play once first",
                ShaderState.NeedsPreparing => "Shaders need preparing",
                _ => "Shaders are ready",
            });
            TxtOvShadersSub.Text = Loc.T(g.CacheDetail);
            BtnOvPrepare.Visibility = needs ? Visibility.Visible : Visibility.Collapsed;
            BtnOvPrepare.IsEnabled = _prepareCts == null;   // another game's shaders are being prepared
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

    /// <summary>The Shaders card while this game's shaders are being prepared.</summary>
    void ShowPreparing()
    {
        TxtOvShaders.Text = Loc.T("Preparing shaders…");
        TxtOvShadersSub.Text = _preparingText;
        ProgOv.Value = _preparingPct;
        ProgOv.Visibility = BtnOvCancel.Visibility = Visibility.Visible;
        BtnOvPrepare.Visibility = Visibility.Collapsed;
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
        bool on = TglOv.IsChecked == true, replaced = false;
        if (!ConfirmLeave()) { RefreshOverview(); return; }
        try
        {
            string path = IniService.IniPath(g);
            // "Everything off" leaves a file with nothing else in it: switching on again brings the game's own setup back
            if (on && (!File.Exists(path) || CleanupService.IsEverythingOff(path)))
            {
                // switched off in 0.8.0 or older with "Everything off": what the player had before that, for the Glidepath that is there
                if (File.Exists(path + ".before-pack")) IniService.UndoSetup(path);
                else
                {
                    string had = g.InstalledVersion;
                    if (!BringUpToDate(g)) { RefreshOverview(); return; }
                    replaced = had != g.LatestVersion;
                    // after "Clear everything": the game's own setup with its shader recipe, which went too
                    if (Packs.BuiltIn(g) is { Settings.Length: > 0 } pack) Packs.Install(g, pack, Array.Empty<string>(), keepSettings: false, newSettings: true);
                    else File.Copy(_ini.TemplateFor(g, _defaultVariant?.File), path, true);
                    _ini.Write(g, new[] { ("Glidepath", "Enabled", "1") });   // before sizing, which leaves a switched-off file alone
                    OptimizerService.FitNewSettings(_ini, g, _hw);
                }
            }
            _ini.Write(g, new[] { ("Glidepath", "Enabled", on ? "1" : "0") });
            ShowToast(on ? Loc.F("Glidepath is on in {0} from the next start.", g.Name) : Loc.F("Glidepath is off in {0} from the next start.", g.Name));
        }
        catch (Exception ex) { ShowError("Couldn't change the settings: ", ex); }
        if (replaced) { ShowGame(g, askToSave: false); RefreshLibraryHeader(); return; }   // with the newest Glidepath now
        LoadSettings();
        RefreshSafeBanner();
        RefreshOverview();
    }

    /// <summary>A game without a tested setup: from the safe basics to the general setup for its engine. One with other settings than its tested ones: those.</summary>
    void OvStronger_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        if (_game.HasProfile)
        {
            var tested = CmbSetup.Items.OfType<SetupChoice>().FirstOrDefault(c => c.Pack?.BuiltIn == true) ?? CmbSetup.Items.OfType<SetupChoice>().FirstOrDefault(c => c.Variant == _defaultVariant);
            if (tested == null) return;
            CmbSetup.SelectedItem = tested;
            UseSetup_Click(sender, e);
            return;
        }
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
        RefreshSafeBanner();   // changed settings end safe mode
        RefreshOverview();
    }
}
