using System.Windows;
using GlidepathManager.Models;
using GlidepathManager.Services;

namespace GlidepathManager;

// GLIDEPATH 0.7.0: what goes into an exported game pack
public partial class ExportPackWindow : Window
{
    public PackService.ExportOptions Options { get; } = new();

    public ExportPackWindow(GameEntry g, PackService.ExportPreview pv, HardwareInfo hw, string author)
    {
        InitializeComponent();
        Loc.Attach(this);
        TxtHeading.Text = Loc.T($"Share my {g.Name} setup");
        TxtTitle.Text = "My tested setup";
        TxtAuthor.Text = author;

        ChkRecipe.Content = Loc.T(pv.RecipeSource == null
            ? "Shader recipe (none yet: play the game with Glidepath to record one)"
            : $"Shader recipe ({pv.RecipePipelines:N0} pipelines, made from your play; holds no shader code)");
        ChkRecipe.IsEnabled = pv.RecipeSource != null;
        ChkRecipe.IsChecked = pv.RecipeSource != null;

        ChkLists.Content = Loc.T(pv.Lists.Count == 0
            ? "Lists your mods learned while you played (none in this game)"
            : "Lists your mods learned while you played: " + string.Join(", ", pv.Lists.Select(System.IO.Path.GetFileName)));
        ChkLists.IsEnabled = pv.Lists.Count > 0;
        ChkLists.IsChecked = pv.Lists.Count > 0;

        var r = pv.Result;
        ChkResults.Content = Loc.T(r == null
            ? "Your results (none yet: press the benchmark key in the game, or play for 2 minutes or more)"
            : $"Your results: {r.Label.ToLowerInvariant()} of {r.Date}, {r.AvgFps:F0} fps average, 1% low {r.Low1Fps:F0} fps, worst frame {r.WorstMs:F0} ms");
        ChkResults.IsEnabled = r != null;
        ChkResults.IsChecked = r != null;

        ChkMachine.Content = Loc.T($"Your PC: {hw.CpuName.Trim()}, {hw.GpuName}, driver {hw.DriverVersion}, {hw.RamMB / 1024.0:F0} GB");
    }

    void Save_Click(object sender, RoutedEventArgs e)
    {
        if (string.IsNullOrWhiteSpace(TxtTitle.Text)) { TxtTitle.Focus(); return; }
        Options.Title = TxtTitle.Text.Trim();
        Options.Author = TxtAuthor.Text.Trim();
        Options.Resolution = TxtResolution.Text.Trim();
        Options.Notes = TxtNotes.Text.Trim();
        Options.Recipe = ChkRecipe.IsChecked == true;
        Options.Lists = ChkLists.IsChecked == true;
        Options.Results = ChkResults.IsChecked == true;
        Options.Machine = ChkMachine.IsChecked == true;
        DialogResult = true;
    }
}
