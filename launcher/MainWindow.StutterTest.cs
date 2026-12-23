using System.Windows;
using GlidepathManager.Services;

namespace GlidepathManager;

// GLIDEPATH 0.7.2: one-click stutter test: delete this game's shader caches, record every stutter, start the game
public partial class MainWindow
{
    StutterTest? _stutterTest;

    void RefreshStutterTestCard()
    {
        var g = _game;
        if (g == null) return;
        _stutterTest = StutterTestService.Active(g);
        bool active = _stutterTest != null;
        BtnStutterTestEnd.Visibility = active ? Visibility.Visible : Visibility.Collapsed;
        BtnStutterTestStart.Content = Loc.T(active ? "Play the test again" : "Start a stutter test");
        TxtStutterTestBtn.Text = Loc.T(active ? "Stutter test (on)" : "Stutter test");
        TxtStutterTest.Text = active
            ? Loc.F("A stutter test is on since {0}: this game's shader caches were cleared and every stutter is recorded. Play, close the game, then read the Sessions tab. 'End the test' turns the detailed recording off again.",
                    Loc.Date(_stutterTest!.StartedUtc.ToLocalTime()))
            : Loc.T("Shows what makes this game stutter the first time it's played. This game's shader caches are deleted (they rebuild as you play), every stutter is recorded, and the game starts.");
    }

    static string Size(long bytes) => bytes >= 1L << 30 ? Loc.F("{0} GB", $"{bytes / (double)(1L << 30):F1}") : Loc.F("{0} MB", Math.Max(1, bytes >> 20));

    async void StutterTest_Click(object sender, RoutedEventArgs e)
    {
        var g = _game;
        if (g == null) return;
        if (!g.IsInstalled) { ShowToast("Install Glidepath in this game first.", error: true); return; }
        if (!IsSwitchedOn(CurrentIniValues())) { ShowToast("Glidepath is off in this game. Switch it on first.", error: true); return; }   // it would record nothing
        if (StutterTestService.IsRunning(g)) { ShowToast("Close the game first, then start the test.", error: true); return; }
        if (!ConfirmLeave()) return;

        ShowToast("Looking for this game's shader caches…");
        string? tool = _paths.PrecompileExe;
        var found = await Task.Run(() => StutterTestService.FindCaches(g, tool));
        if (_game != g) return;   // the player opened another game meanwhile
        string list = found.Count == 0
            ? Loc.T("No shader caches were found for this game, so it already starts cold.")
            : string.Join("\n", found.GroupBy(c => c.Kind).Select(k => "• " + Loc.T(k.Key) + " (" + Size(k.Sum(c => c.Bytes)) + ")"));
        string question = _stutterTest == null ? Loc.F("Start a stutter test of {0}?", g.Name) : Loc.F("Play the stutter test of {0} again?", g.Name);
        if (Loc.Box(this,
                question + "\n\n" +
                (found.Count == 0 ? list : Loc.T("These caches are deleted for good (other games keep theirs; this game rebuilds them as it's played):") + "\n" + list) + "\n\n" +
                Loc.T("Then the game starts. Play for 5 to 10 minutes, including at least one new area, and close the game. The first minutes stutter more than usual: that's what the test measures."),
                "Stutter test", MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        try
        {
            var (test, skipped) = await Task.Run(() => { var t = StutterTestService.Start(g, _ini, found, out var s); return (t, s); });
            _stutterTest = test;
            if (skipped.Count > 0)
                Loc.Box(this, Loc.T("These files are in use and were left as they are; the test still runs:") + "\n\n" + string.Join("\n", skipped),
                        "Stutter test", MessageBoxButton.OK, MessageBoxImage.Information);
        }
        catch (InvalidOperationException) { ShowToast("Close the game first, then start the test.", error: true); return; }
        catch (Exception ex) { ShowError(Loc.T("Couldn't start the stutter test:") + " " + ex.Message); return; }
        if (_game != g) { ShowToast("The stutter test is on; start the game from its page."); return; }   // not the game now on screen
        LoadSettings();
        RefreshStutterTestCard();
        ApplyAdvanced();
        RefreshShaderTab();
        Play_Click(sender, e);
    }

    void StutterTestEnd_Click(object sender, RoutedEventArgs e)
    {
        var g = _game;
        if (g == null || _stutterTest == null) return;
        try
        {
            StutterTestService.End(g, _ini, _stutterTest);
            ShowToast("The stutter test is over; detailed recording is off again.");
        }
        catch (Exception ex) { ShowError(Loc.T("Couldn't end the stutter test:") + " " + ex.Message); }
        LoadSettings();
        RefreshStutterTestCard();
        ApplyAdvanced();
        RefreshOverview();
    }
}
