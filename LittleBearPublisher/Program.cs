namespace LittleBearPublisher;

internal static class Program
{
    private const string DefaultServer = "https://devices.littlebear.dev";

    /// <summary>
    /// Optional arguments: --repo &lt;path&gt;, --server &lt;url&gt;, --token &lt;token&gt;.
    /// The repo root defaults to the nearest parent folder containing libraries\Woyak\LibraryVersion.h.
    /// </summary>
    [STAThread]
    private static void Main(string[] args)
    {
        Application.SetUnhandledExceptionMode(UnhandledExceptionMode.CatchException);
        ApplicationConfiguration.Initialize();
        RuntimeUpdateMonitor.RegisterForWindowsRestart(args);

        string? repo = GetArg(args, "--repo") ?? FindRepoRoot();
        string server = GetArg(args, "--server") ?? DefaultServer;
        string? token = GetArg(args, "--token");
        bool startHidden = args.Any(a => string.Equals(a, "--hidden", StringComparison.OrdinalIgnoreCase));
        string? restartedFrom = GetArg(args, "--restarted-from");

        if (repo == null || !File.Exists(Path.Combine(repo, "libraries", "Woyak", "LibraryVersion.h")))
        {
            MessageBox.Show(
                "Could not locate the Arduino repo. Run with --repo <path to repo root>.",
                "Little Bear Publisher",
                MessageBoxButtons.OK,
                MessageBoxIcon.Error);
            return;
        }

        using var runtimeMonitor = new RuntimeUpdateMonitor(args, restartedFrom);
        using var mainForm = new MainForm(repo, new HubClient(server, token), runtimeMonitor, startHidden);

        Application.ThreadException += (_, e) =>
        {
            if (runtimeMonitor.IsRuntimeAssemblyMissing(e.Exception) && runtimeMonitor.CanRestartForRecovery())
            {
                mainForm.RestartForRuntimeUpdate("Detected missing .NET runtime assembly; restarting...");
                return;
            }

            MessageBox.Show(
                e.Exception.ToString(),
                "Little Bear Publisher - Error",
                MessageBoxButtons.OK,
                MessageBoxIcon.Error);
        };

        Application.Run(mainForm);
    }

    private static string? GetArg(string[] args, string name)
    {
        int index = Array.IndexOf(args, name);
        return index >= 0 && index + 1 < args.Length ? args[index + 1] : null;
    }

    private static string? FindRepoRoot()
    {
        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        while (dir != null)
        {
            if (File.Exists(Path.Combine(dir.FullName, "libraries", "Woyak", "LibraryVersion.h")))
            {
                return dir.FullName;
            }
            dir = dir.Parent;
        }
        return null;
    }
}
