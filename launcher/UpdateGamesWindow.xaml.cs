using System.Windows;
using System.Windows.Controls;
using GlidepathManager.Models;

namespace GlidepathManager;

// GLIDEPATH 0.7.9: which games "Update games" touches. Locked games are listed but not ticked.
public partial class UpdateGamesWindow : Window
{
    public List<GameEntry> Chosen { get; private set; } = new();

    public UpdateGamesWindow(IEnumerable<GameEntry> games)
    {
        InitializeComponent();
        Loc.Attach(this);
        foreach (var g in games.OrderBy(g => g.IsLocked).ThenBy(g => g.Name, StringComparer.CurrentCultureIgnoreCase))
        {
            string versions = (g.DllRemoved ? Loc.T("File removed") : $"v{g.InstalledVersion}") + $" → v{g.LatestVersion}";
            // the player may have taken it out of a game with anti-cheat by hand, to play online
            bool risky = g.DllRemoved && (g.AntiCheat.Length > 0 || !g.CanUseGlidepath);
            if (risky && g.AntiCheat.Length > 0) versions += $" · {g.AntiCheat}";
            var text = new StackPanel { Margin = new Thickness(4, 0, 0, 0) };
            text.Children.Add(new TextBlock { Text = g.Name, TextWrapping = TextWrapping.Wrap });
            text.Children.Add(new TextBlock
            {
                Text = g.IsLocked ? Loc.F("{0} · Locked by you", versions) : versions,
                Style = (Style)FindResource("CaptionText"),
            });
            var box = new CheckBox { Content = text, Tag = g, IsChecked = !g.IsLocked && !risky, Margin = new Thickness(0, 0, 0, 8) };
            System.Windows.Automation.AutomationProperties.SetName(box, g.Name);
            box.Checked += (_, _) => Count();
            box.Unchecked += (_, _) => Count();
            List.Children.Add(box);
        }
        Count();
    }

    IEnumerable<CheckBox> Boxes => List.Children.OfType<CheckBox>();

    void Count()
    {
        int n = Boxes.Count(b => b.IsChecked == true);
        BtnUpdate.Content = Loc.T(n == 1 ? "Update 1 game" : $"Update {n} games");
        BtnUpdate.IsEnabled = n > 0;
        BtnNone.IsEnabled = n > 0;
    }

    void None_Click(object sender, RoutedEventArgs e) { foreach (var b in Boxes) b.IsChecked = false; }

    void Update_Click(object sender, RoutedEventArgs e)
    {
        Chosen = Boxes.Where(b => b.IsChecked == true).Select(b => (GameEntry)b.Tag).ToList();
        DialogResult = true;
    }
}
