using System.IO;
using System.Windows;
using System.Windows.Threading;
using GlidepathManager.Services;

namespace GlidepathManager;

public partial class App : Application
{
    public AppSettingsService Settings { get; private set; } = null!;

    protected override void OnStartup(StartupEventArgs e)
    {
        // the exe left behind by the last self-update (it was still running then)
        try { UpdateService.CleanUpOldFiles(); } catch { }
        Settings = new AppSettingsService(new AppPaths());
        ApplyTheme(Settings.Current.Theme);
        Loc.Init(Settings.Current.Language);
        DispatcherUnhandledException += OnUnhandled;
        base.OnStartup(e);
    }

    /// <summary>System follows Windows' light/dark setting; Light and Dark force one.</summary>
    public static void ApplyTheme(string theme)
    {
#pragma warning disable WPF0001
        Current.ThemeMode = theme switch
        {
            "Light" => ThemeMode.Light,
            "Dark" => ThemeMode.Dark,
            _ => ThemeMode.System,
        };
#pragma warning restore WPF0001
    }

    bool _showingError;

    void OnUnhandled(object sender, DispatcherUnhandledExceptionEventArgs e)
    {
        e.Handled = true;
        try
        {
            string log = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GlidepathManager", "errors.log");
            File.AppendAllText(log, $"[{DateTime.Now:yyyy-MM-dd HH:mm:ss}] {e.Exception}\r\n\r\n");
        }
        catch { }
        // one message at a time: an error while drawing would otherwise repeat on every frame
        if (_showingError) return;
        _showingError = true;
        try
        {
            Dispatcher.BeginInvoke(() =>
            {
                try
                {
                    MessageBox.Show(Loc.T("Something went wrong:") + $"\n\n{e.Exception.Message}\n\nThe details were saved to %LOCALAPPDATA%\\GlidepathManager\\errors.log.",
                        "Glidepath", MessageBoxButton.OK, MessageBoxImage.Error);
                }
                finally { _showingError = false; }
            });
        }
        catch { _showingError = false; }
    }
}
