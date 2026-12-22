using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using GlidepathManager.Controls;
using GlidepathManager.Models;
using GlidepathManager.Services;

namespace GlidepathManager;

/// <summary>One saved benchmark run in the list on the Benchmarks tab.</summary>
public class BenchRunItem : Observable
{
    public SessionFile File { get; init; } = new();
    public FrameStats? Stats { get; init; }
    public string Label { get; init; } = "";
    public string Summary { get; init; } = "";
    bool _checked;
    public bool IsChecked { get => _checked; set => Set(ref _checked, value); }
}

public record BenchRow(string Metric, string A, string B, string C);

/// <summary>One auto-tune step as listed: what it changes, and how it went.</summary>
public class TuneRow : Observable
{
    public TuneStep Step { get; init; } = new();
    public string Label => Step.Label;
    public string Detail { get; init; } = "";
    public string Status { get; init; } = "";
    public int Better { get; init; }
    public bool CanToggle { get; init; }
    public Action? Changed { get; init; }
    public bool Selected
    {
        get => Step.Selected;
        set { if (Step.Selected == value) return; Step.Selected = value; OnChanged(); Changed?.Invoke(); }
    }
}

public partial class MainWindow
{
    List<BenchRunItem> _benchRuns = new();
    List<TuneStep>? _tunePreview;            // the candidates, before auto-tune starts
    bool _benchHooked;

    void HookBenchRefresh()
    {
        if (_benchHooked) return;
        _benchHooked = true;
        // back from the game: a new run may be there
        Activated += (_, _) => { if (_game != null && GameTabs.SelectedItem == TabSessions) RefreshBench(); };
        GameTabs.SelectionChanged += (s, e) => { if (e.OriginalSource == GameTabs && GameTabs.SelectedItem == TabSessions && _game != null) RefreshBench(); };
    }

    void RefreshBench_Click(object sender, RoutedEventArgs e) { RefreshBench(); ShowToast("Benchmark runs read again."); }

    void OpenBenchFolder_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        string dir = BenchmarkService.Folder(_game);
        Process.Start(new ProcessStartInfo(Directory.Exists(dir) ? dir : _game.BinDir) { UseShellExecute = true });
    }

    void RefreshBench()
    {
        HookBenchRefresh();
        if (_game == null) return;
        var g = _game;
        var (key, sec) = BenchmarkService.Settings(g);
        string run = sec > 0 ? $"a {sec}-second benchmark run (press it again to end it early)" : "a benchmark run, and again to end it";
        TxtBenchHow.Text = Loc.T($"In the game, press {key} to start {run}. A chime plays when it starts and when it's saved.");
        TxtNoBench.Text = Loc.T(g.IsInstalled
            ? $"Start the game, go to a part you can play the same way each time (a route, a fight, a busy area) and press {key}. " +
              "Play until the second chime. Change a setting, restart the game and do the same again: the runs show up here side by side."
            : "Install Glidepath in this game first. Then press the benchmark key in the game to record runs.");

        int stutterMs = StutterLimit();
        var files = BenchmarkService.List(g);
        var keep = new HashSet<string>(_benchRuns.Where(r => r.IsChecked).Select(r => r.File.FramesPath), StringComparer.OrdinalIgnoreCase);
        bool sameGame = _benchRuns.Count > 0 && _benchRuns[0].File.FramesPath.StartsWith(BenchmarkService.Folder(g), StringComparison.OrdinalIgnoreCase);
        var known = new HashSet<string>(_benchRuns.Select(r => r.File.FramesPath), StringComparer.OrdinalIgnoreCase);
        _benchRuns = files.Select(f =>
        {
            FrameStats? st = null;
            try { st = SessionService.Compute(LoadSession(f), stutterMs); } catch { }
            return new BenchRunItem
            {
                File = f, Stats = st,
                Label = BenchmarkService.Describe(f, st),
                Summary = st == null ? "couldn't be read" : $"{st.AvgFps:F0} fps average · 1% low {st.Low1Fps:F0} · 0.1% low {st.Low01Fps:F0}",
            };
        }).Where(r => r.Stats != null && r.Stats.Frames >= 30).ToList();

        // ticked: what was ticked, plus any run that's new since; else the newest three
        if (sameGame)
            foreach (var r in _benchRuns) r.IsChecked = keep.Contains(r.File.FramesPath) || !known.Contains(r.File.FramesPath);
        if (!sameGame || !_benchRuns.Any(r => r.IsChecked))
            foreach (var r in _benchRuns.TakeLast(3)) r.IsChecked = true;
        while (_benchRuns.Count(r => r.IsChecked) > 3) _benchRuns.First(r => r.IsChecked).IsChecked = false;

        ListBenchRuns.ItemsSource = _benchRuns;
        NoBench.Visibility = _benchRuns.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
        BenchCard.Visibility = _benchRuns.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        DrawBench();
        RefreshTune();
    }

    void BenchRun_Click(object sender, RoutedEventArgs e)
    {
        // at most three: ticking a fourth unticks the earliest other one
        if ((sender as FrameworkElement)?.DataContext is BenchRunItem item && item.IsChecked)
            while (_benchRuns.Count(r => r.IsChecked) > 3) _benchRuns.First(r => r.IsChecked && r != item).IsChecked = false;
        DrawBench();
    }

    void DeleteBenchRun_Click(object sender, RoutedEventArgs e)
    {
        if ((sender as FrameworkElement)?.Tag is not BenchRunItem item) return;
        if (Loc.Box(this, $"Delete the run from {item.Label}?", "Delete run", MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        BenchmarkService.Delete(item.File);
        _benchRuns.Remove(item);
        RefreshBench();
    }

    void DrawBench()
    {
        var sel = _benchRuns.Where(r => r.IsChecked && r.Stats != null).OrderBy(r => r.File.Start).ToList();
        BenchChartView.SetRuns(sel.Select((r, i) => new BenchChartRun($"Run {i + 1}", r.Label, r.Stats!)));
        BenchChartView.Visibility = sel.Count > 0 ? Visibility.Visible : Visibility.Collapsed;

        string Col(int i, Func<FrameStats, string> f) => i < sel.Count ? f(sel[i].Stats!) : "";
        BenchRow Row(string m, Func<FrameStats, string> f) => new(m, Col(0, f), Col(1, f), Col(2, f));
        ListBenchTable.ItemsSource = sel.Count == 0 ? null : new List<BenchRow>
        {
            new("", sel.Count > 0 ? "Run 1" : "", sel.Count > 1 ? "Run 2" : "", sel.Count > 2 ? "Run 3" : ""),
            Row("Average frame rate", s => $"{s.AvgFps:F0} fps"),
            Row("1% low", s => $"{s.Low1Fps:F0} fps"),
            Row("0.1% low", s => $"{s.Low01Fps:F0} fps"),
            Row("Stutters per minute", s => $"{s.StuttersPerMin:F1}"),
            Row("Worst frame", s => $"{s.WorstMs:F0} ms"),
            Row("Length", s => $"{s.Seconds:F0} s"),
        };

        // what differs from run 1
        var diff = new List<string>();
        for (int i = 1; i < sel.Count; i++)
        {
            var d = SessionService.SettingsDiff(sel[0].File.IniPath, sel[i].File.IniPath);
            if (d.Count == 0) diff.Add($"Run {i + 1}: the same settings as run 1.");
            else diff.AddRange(d.Select(x => $"Run {i + 1}: {x}"));
        }
        ListBenchDiff.ItemsSource = diff;
        TxtBenchDiffTitle.Visibility = diff.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        TxtBenchVerdict.Text = Loc.T(BenchVerdict(sel.Select(r => r.Stats!).ToList()));
    }

    static string BenchVerdict(List<FrameStats> s)
    {
        if (s.Count == 0) return "Tick a run to see it.";
        if (s.Count == 1) return "Tick a second run to compare.";
        string Pct(double a, double b) => b > 0 ? $"{(a - b) / b * 100:+0;-0;0}%" : "";
        if (s.Any(x => x.Seconds < s[0].Seconds * 0.6 || x.Seconds > s[0].Seconds * 1.6))
            return "The runs differ a lot in length, so they may not cover the same play. Compare runs of about the same length.";
        // smoother = a better 1% low beyond noise, without a worse 0.1% low beyond noise
        int best = 0;
        for (int i = 1; i < s.Count; i++)
            if (s[i].Low1Fps > s[best].Low1Fps * 1.03 && s[i].Low01Fps >= s[best].Low01Fps * 0.95) best = i;
        if (best == 0)
        {
            bool worse = s.Skip(1).Any(x => x.Low1Fps < s[0].Low1Fps * 0.97 || x.Low01Fps < s[0].Low01Fps * 0.95);
            return worse ? "Run 1 was the smoothest: a later run's lows dropped beyond run-to-run noise."
                         : "No clear difference: the runs are within run-to-run noise of each other.";
        }
        return $"Run {best + 1} was the smoothest: 1% low {Pct(s[best].Low1Fps, s[0].Low1Fps)}, 0.1% low {Pct(s[best].Low01Fps, s[0].Low01Fps)}, " +
               $"average {Pct(s[best].AvgFps, s[0].AvgFps)} against run 1.";
    }

    // ------------------------------------------------------------------ auto-tune

    void RefreshTune()
    {
        var g = _game!;
        var (key, _) = BenchmarkService.Settings(g);
        var state = AutoTuneService.Load(g);
        string note = "";

        // a run saved since the current step began decides it
        if (state != null && !state.Done)
        {
            var since = _benchRuns.Where(r => r.File.Start > state.StepStart.AddSeconds(-1)).OrderBy(r => r.File.Start).ToList();
            // a step's settings count from the next start of the game: a run in the game that was already open says nothing about them
            var next = since.FirstOrDefault(r => state.Index < 0 || AutoTuneService.LaunchOf(g, r.File.Start) is not { } launch || launch >= state.StepStart.AddSeconds(-1));
            if (next == null && since.Count > 0)
                note = $"The run from {since[^1].Label} doesn't count: the game was still running with the settings from before. Close the game, start it again and do the run once more.";
            if (next != null)
            {
                if (_rows.Any(r => r.IsDirty))
                    note = "A new run is in, but the Settings tab has unsaved changes. Save or undo them, then refresh here.";
                else if (next.Stats!.Seconds < 20)
                {
                    note = $"The run from {next.Label} was under 20 seconds, too short to judge. Do a longer one.";
                    state.StepStart = DateTime.Now;
                    AutoTuneService.Save(g, state);
                }
                else
                {
                    var current = IniService.Read(IniService.IniPath(g));
                    var writes = AutoTuneService.OnRun(state, next.File, next.Stats!, c => current.TryGetValue($"{c.Section}:{c.Key}", out var v) ? v : null);
                    if (writes.Count > 0) _ini.Write(g, writes);
                    AutoTuneService.Save(g, state);
                    if (writes.Count > 0) LoadSettings();
                    var done = state.Steps.LastOrDefault(s => s.Run == Path.GetFileName(next.File.FramesPath));
                    ShowToast(done == null ? "Baseline run in." : $"“{done.Label}”: {(done.Result == "kept" ? "kept" : "put back")}.");
                }
            }
        }

        List<TuneStep> steps;
        if (state == null)
        {
            _tunePreview ??= AutoTuneService.Candidates(g, _hw, IniService.Read(IniService.IniPath(g)));
            steps = _tunePreview;
        }
        else steps = state.Steps;

        int Better(TuneStep s) => s.Result == "kept" ? 1 : s.Result == "undone" && state != null && s.Low1 < state.BestLow1 * 0.97 ? -1 : 0;
        string Changes(TuneStep s) => string.Join(", ", s.Changes.Select(c =>
        {
            var def = SettingCatalog.Find(c.Section, c.Key);
            string v = def?.Kind == SettingKind.Toggle ? Loc.T(c.Value == "0" ? "off" : "on")
                     : def?.Options?.FirstOrDefault(o => o.Value.Equals(c.Value, StringComparison.OrdinalIgnoreCase))?.Label is string l ? Loc.T(l) : c.Value;
            return $"{(def != null ? Loc.T(def.Label) : c.Key)}: {v}";
        }));
        ListTune.ItemsSource = steps.Select((s, i) => new TuneRow
        {
            Step = s,
            Detail = Loc.T(s.Why) + "  (" + Changes(s) + ")" + (s.Note.Length > 0 ? "\n" + Loc.T(s.Note) : ""),
            Status = s.Result == "kept" ? "Kept" : s.Result == "undone" ? "Put back" : state != null && !state.Done && i == state.Index ? "Testing now" : !s.Selected ? "Skipped" : "",
            Better = Better(s),
            CanToggle = state == null || (!state.Done && i > state.Index),
            Changed = () => { if (state != null) AutoTuneService.Save(g, state); },
        }).ToList();

        int total = steps.Count(s => s.Selected);
        bool active = state != null && !state.Done;
        TuneNow.Visibility = state != null ? Visibility.Visible : Visibility.Collapsed;
        if (state == null)
        {
            TxtTuneIntro.Text = Loc.T(steps.Count == 0
                ? "Nothing left to try: the settings auto-tune tests are already on in this game."
                : $"Tries the settings below one at a time, with a benchmark run ({key}) for each, and keeps what makes the game measurably smoother. " +
                  $"That's {total + 1} runs: one with your settings as they are, then one per setting. Untick any you don't want tried.");
        }
        else if (state.Done)
        {
            int kept = state.Steps.Count(s => s.Result == "kept");
            string Pct(double a, double b) => b > 0 ? $"{(a - b) / b * 100:+0;-0;0}%" : "";
            TxtTuneIntro.Text = "";
            TxtTuneStep.Text = Loc.T(kept == 0 ? "Auto-tune finished: nothing measurably helped, so your settings are as they were."
                                         : $"Auto-tune finished: kept {kept} of {state.Steps.Count(s => s.Result != "")} changes.");
            TxtTuneDo.Text = Loc.T(kept == 0 ? "" : $"Against your settings at the start: 1% low {Pct(state.BestLow1, state.BaseLow1)}, 0.1% low {Pct(state.BestLow01, state.BaseLow01)}, " +
                                              $"average {Pct(state.BestAvg, state.BaseAvg)}. The kept settings are saved; you can change them in Settings.");
        }
        else
        {
            TxtTuneIntro.Text = "";
            int stepNo = state.Index < 0 ? 1 : state.Steps.Take(state.Index + 1).Count(s => s.Selected) + 1;
            string how = $"Close the game if it's running, start it, go to the part you tested before and press {key}. Play until the second chime, then come back here.";
            if (state.Index < 0)
            {
                TxtTuneStep.Text = Loc.T($"Step 1 of {total + 1}: a run with your settings as they are");
                TxtTuneDo.Text = Loc.T($"Start the game, go to a part you can play the same way each time and press {key}. Play until the second chime, then come back here. " +
                                 "Do the same stretch for every step after this.");
            }
            else
            {
                var cur = state.Current!;
                TxtTuneStep.Text = Loc.T($"Step {stepNo} of {total + 1}: trying “{cur.Label}”");
                TxtTuneDo.Text = Loc.T($"Changed in glidepath.ini: {Changes(cur)}. " + how);
            }
        }
        if (note.Length > 0) TxtTuneDo.Text = Loc.T(note + "\n\n" + TxtTuneDo.Text);

        bool installed = g.IsInstalled;
        BtnTuneStart.Visibility = state == null ? Visibility.Visible : Visibility.Collapsed;
        BtnTuneStart.IsEnabled = installed && total > 0;
        BtnTuneStart.ToolTip = Loc.T(installed ? null : "Install Glidepath in this game first.");
        BtnTuneKeep.Visibility = active ? Visibility.Visible : Visibility.Collapsed;
        BtnTuneUndo.Visibility = state != null && (active || state.Steps.Any(s => s.Result == "kept")) ? Visibility.Visible : Visibility.Collapsed;
        BtnTuneClear.Visibility = state?.Done == true ? Visibility.Visible : Visibility.Collapsed;
    }

    void TuneStart_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null || _tunePreview == null || !ConfirmLeave()) return;
        var state = new TuneState { Started = DateTime.Now, StepStart = DateTime.Now, Steps = _tunePreview };
        AutoTuneService.Save(_game, state);
        _tunePreview = null;
        RefreshTune();
    }

    void TuneStop(bool undoAll)
    {
        if (_game == null) return;
        var state = AutoTuneService.Load(_game);
        if (state == null) return;
        if (undoAll && Loc.Box(this, "Put every setting auto-tune changed back as it was?", "Undo auto-tune",
                                       MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        var writes = AutoTuneService.Stop(state, undoAll);
        if (writes.Count > 0) { _ini.Write(_game, writes); LoadSettings(); }
        AutoTuneService.Clear(_game);
        _tunePreview = null;
        RefreshTune();
        ShowToast(undoAll ? "Auto-tune stopped; your settings are as they were." : "Auto-tune stopped; the changes that helped are kept.");
    }

    void TuneStopKeep_Click(object sender, RoutedEventArgs e) => TuneStop(false);
    void TuneStopUndo_Click(object sender, RoutedEventArgs e) => TuneStop(true);

    void TuneClear_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        AutoTuneService.Clear(_game);
        _tunePreview = null;
        RefreshTune();
    }
}
