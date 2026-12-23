using System.Windows;
using GlidepathManager.Services;

namespace GlidepathManager;

// GLIDEPATH 0.6.2: the safe mode banner on a game's page (SafeModeService)
// 0.6.8: safe mode finds the part that crashes; the banner says which part this launch tries, or which one it found
public partial class MainWindow
{
    SafeModeService.State? _safe;

    void RefreshSafeBanner()
    {
        _safe = _game != null && _game.IsInstalled ? SafeModeService.Get(_game) : null;
        if (_safe == null) { SafeBanner.Visibility = Visibility.Collapsed; return; }
        string name = _game!.Name;
        string when = _safe.Since.Length > 0 ? $" Since {_safe.Since}." : "";
        string why = _safe.Reason.Length > 0 ? $" The last one: {_safe.Reason}." : "";
        BtnSafeKeep.Content = Loc.T("Keep these off");
        if (_safe.Level >= 2)
        {
            TxtSafeTitle.Text = Loc.T($"Glidepath is staying out of {name}");
            TxtSafeBody.Text = Loc.T("It kept crashing in safe mode too, so Glidepath now only passes calls through and changes nothing." + why + when +
                               " If the game still crashes like this, the crashes aren't Glidepath's. 'Keep these off' brings Glidepath back " +
                               "with its optional and experimental parts off; 'Try normal again' brings back all your settings.");
        }
        else if (_safe.HasFound)
        {
            TxtSafeTitle.Text = Loc.T($"Found it: {_safe.Found} crashed {name}");
            TxtSafeBody.Text = Loc.T($"Safe mode turned Glidepath's parts back on one launch at a time, and the game crashed with {_safe.Found} on. " +
                               "That part stays off for this game; everything else is back on." + when +
                               " 'Keep it off' saves this in the game's settings for good.");
            BtnSafeKeep.Content = Loc.T("Keep it off");
        }
        else if (_safe.Testing.Length > 0)
        {
            TxtSafeTitle.Text = Loc.T($"Safe mode: finding what crashes {name}");
            TxtSafeBody.Text = Loc.T($"Each launch turns one of Glidepath's parts back on. This one tries {_safe.Testing}. " +
                               "Play 2 minutes or more, then close the game normally: a part that runs that long stays on, " +
                               "and one that crashes stays off." + (_safe.Found.Length > 0 ? $" Found so far: {_safe.Found}." : "") + why + when);
        }
        else
        {
            TxtSafeTitle.Text = Loc.T($"Safe mode: {name} crashed twice in a row");
            TxtSafeBody.Text = Loc.T("It now starts with Glidepath's optional and experimental parts off: stand-in shaders, building shaders ahead, the extra " +
                               "memory pool kinds, Unreal Engine settings, the stats panel, reading files ahead, the short frame queue and the hitch recorder. " +
                               "Your settings are unchanged." + why + when +
                               " After a launch of 2 minutes or more without a crash, the parts come back one launch at a time to find the one that crashes.");
        }
        SafeBanner.Visibility = Visibility.Visible;
    }

    void SafeKeep_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null || _safe is not { } safe) return;   // saving below ends safe mode, and with it _safe
        bool found = safe.HasFound;
        string question = found
            ? $"Turn off {safe.Found} in {_game.Name}'s settings for good?\n\nSafe mode found that the game crashes with it on. You can turn it back on later."
            : $"Turn off Glidepath's optional and experimental parts in {_game.Name}'s settings for good?\n\n" +
              "Stand-in shaders, building shaders ahead, the extra memory pool kinds, Unreal Engine settings, the stats panel, " +
              "reading files ahead, the short frame queue and the hitch recorder. You can turn any of them back on later.";
        if (Loc.Box(this, question, found ? "Keep it off" : "Keep these off", MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        if (!ConfirmLeave()) return;
        try
        {
            _ini.Write(_game, found ? safe.FoundKeys : SafeModeService.TurnOff(_game));
            SafeModeService.TryNormal(_game, safe.Exe);   // the settings changed, so safe mode is over
        }
        catch (Exception ex) { ShowToast("Couldn't change the settings: " + ex.Message, error: true); return; }
        LoadSettings();
        RefreshSafeBanner();
        RefreshOverview();
        ShowToast(found ? $"{safe.Found} is off now. The next launch uses your settings again."
                        : "Those parts are off now. The next launch uses your settings again.");
    }

    void SafeNormal_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null || _safe == null) return;
        try { SafeModeService.TryNormal(_game, _safe.Exe); }
        catch (Exception ex) { ShowToast("Couldn't change safe mode: " + ex.Message, error: true); return; }
        RefreshSafeBanner();
        RefreshOverview();
        ShowToast("The next launch uses all your settings again. Two more crashes in a row and safe mode comes back.");
    }
}
