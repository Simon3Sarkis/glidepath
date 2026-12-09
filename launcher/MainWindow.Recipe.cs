using System.IO;
using System.Windows;
using GlidepathManager.Models;
using GlidepathManager.Services;
using Microsoft.Win32;

namespace GlidepathManager;

// GLIDEPATH 0.6.2: shader recipes from the player's own recording (RecipeService)
public partial class MainWindow
{
    static string RecordingPath(GameEntry g) => Path.Combine(g.BinDir, "glidepath_pipelines.bin");
    static string RecipePath(GameEntry g) => Path.Combine(g.BinDir, "glidepath_recipes.bin");

    void RefreshRecipeCard()
    {
        var g = _game!;
        var rec = File.Exists(RecordingPath(g)) ? RecipeService.Read(RecordingPath(g)) : null;
        var have = File.Exists(RecipePath(g)) ? RecipeService.Read(RecipePath(g)) : null;
        ulong exe = RecipeService.ExeSize(g.ExePath);
        bool sameExe = rec != null && (exe == 0 || rec.ExeSize == exe);
        bool recOk = sameExe && rec!.Pipelines > 0;
        string state = have == null ? "This game has no recipe." :
            exe != 0 && have.ExeSize != exe ? "Its recipe was made for another version of the game, so it isn't used." :
            $"This game has a recipe: {have.Pipelines:N0} pipelines" + (IniOn("Shaders", "Ahead") ? "." : ". Turn on 'Build shaders before the game needs them' in Settings to use it.");
        string mine = rec == null ? "Play the game with Glidepath to record its shaders; then you can make a recipe from them."
            : !sameExe ? "Your recording is from another version of the game: play the current one first."
            : rec.Pipelines == 0 ? "Your recording has no shaders in it yet: play the game with Glidepath first."
            : rec.Pipelines < 500 ? $"Your recording has {rec.Pipelines:N0} pipelines so far. A recipe is most useful after a few sessions that cover different parts of the game."
            : $"Your recording has {rec.Pipelines:N0} pipelines: enough for a useful recipe.";
        TxtRecipeMake.Text = Loc.T(state + " " + mine + " A recipe holds no shader code, so you can share it with other players of the same game version.");
        BtnRecipeSave.IsEnabled = recOk;
    }

    bool IniOn(string section, string key)
    {
        var v = IniService.Read(IniService.IniPath(_game!));
        string raw = v.TryGetValue($"{section}:{key}", out var x) ? x.Trim() : SettingCatalog.Find(section, key)?.Default ?? "0";
        return raw != "0" && raw.Length > 0;
    }

    void RecipeSave_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        var g = _game;
        var dlg = new SaveFileDialog
        {
            Title = "Save a shader recipe",
            FileName = $"{string.Concat(g.Name.Split(Path.GetInvalidFileNameChars()))}.recipes.bin",
            Filter = "Glidepath recipe (*.recipes.bin)|*.recipes.bin|All files|*.*",
            InitialDirectory = Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments),   // not wherever Windows last saved
        };
        if (dlg.ShowDialog(this) != true) return;
        try
        {
            string what = RecipeService.Make(RecordingPath(g), dlg.FileName);
            ShowToast($"Recipe saved: {what}.");
        }
        catch (Exception ex) { ShowToast("Couldn't make the recipe: " + ex.Message, error: true); }
    }

    void RecipeLoad_Click(object sender, RoutedEventArgs e)
    {
        if (_game == null) return;
        var g = _game;
        var dlg = new OpenFileDialog { Title = "Use a shader recipe", Filter = "Glidepath recipe (*.recipes.bin; glidepath_recipes.bin)|*.recipes.bin;glidepath_recipes.bin|All files|*.*" };
        if (dlg.ShowDialog(this) != true) return;
        var info = RecipeService.Read(dlg.FileName);
        if (info == null || !File.ReadAllBytes(dlg.FileName).AsSpan(0, 8).SequenceEqual("GPRCP001"u8))
        {
            Loc.Box(this, "That isn't a Glidepath recipe file.", "Use a recipe", MessageBoxButton.OK, MessageBoxImage.Warning);
            return;
        }
        ulong exe = RecipeService.ExeSize(g.ExePath);
        if (exe != 0 && info.ExeSize != exe)
        {
            Loc.Box(this, $"This recipe was made for another version of {g.Name} (its exe was {info.ExeSize:N0} bytes, yours is {exe:N0}). " +
                                  "Glidepath wouldn't use it.", "Use a recipe", MessageBoxButton.OK, MessageBoxImage.Warning);
            return;
        }
        if (File.Exists(RecipePath(g)) &&
            Loc.Box(this, $"Replace {g.Name}'s recipe with this one ({info.Pipelines:N0} pipelines)?", "Use a recipe",
                            MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK) return;
        try { File.Copy(dlg.FileName, RecipePath(g), true); }
        catch (Exception ex) { ShowToast("Couldn't copy the recipe: " + ex.Message, error: true); return; }
        g.HasRecipesInstalled = true;
        if (!IniOn("Shaders", "Ahead") &&
            Loc.Box(this, "Turn on 'Build shaders before the game needs them' so the recipe is used?", "Use a recipe",
                            MessageBoxButton.YesNo, MessageBoxImage.Question) == MessageBoxResult.Yes && ConfirmLeave())
        {
            _ini.Write(g, new[] { ("Shaders", "Ahead", "1") });
            LoadSettings();
        }
        RefreshShaderTab();
        ShowToast($"Recipe in place: {info.Pipelines:N0} pipelines.");
    }
}
