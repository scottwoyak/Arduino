using System.Runtime.InteropServices;
using System.Text;

namespace LittleBearPublisher;

/// <summary>
/// Detects .NET shared-runtime servicing updates (e.g. 10.0.15 -> 10.0.16) that can remove
/// not-yet-loaded framework assemblies out from under a long-running tray app, integrates with
/// Windows Restart Manager, and relaunches the process without depending on System.Diagnostics.Process.
/// </summary>
internal sealed class RuntimeUpdateMonitor : IDisposable
{
    private const int SettleDelayMs = 10_000;
    private const int PollIntervalMs = 30_000;
    private const uint RestartNoCrash = 0x1;
    private const uint RestartNoHang = 0x2;
    private const int SwHide = 0;
    private const int SwShowNormal = 1;

    private readonly object _gate = new();
    private readonly string[] _originalArgs;
    private readonly string? _currentCoreDir;
    private readonly string? _currentDesktopDir;
    private readonly string? _coreParentDir;
    private readonly string? _desktopParentDir;
    private readonly Version? _currentVersion;
    private readonly Version? _restartedFromVersion;
    private readonly FileSystemWatcher? _coreParentWatcher;
    private readonly FileSystemWatcher? _currentCoreWatcher;
    private readonly System.Threading.Timer? _pollTimer;

    private bool _notified;
    private bool _disposed;

    /// <summary>
    /// Raised on a background thread once a newer or replacement .NET runtime is ready for restart.
    /// </summary>
    public event Action? UpdateAvailable;

    public RuntimeUpdateMonitor(string[] args, string? restartedFrom)
    {
        _originalArgs = StripInternalArgs(args);
        if (!string.IsNullOrWhiteSpace(restartedFrom) && Version.TryParse(restartedFrom, out Version? parsedFrom))
        {
            _restartedFromVersion = parsedFrom;
        }

        string? coreDir = Path.GetDirectoryName(typeof(object).Assembly.Location);
        string? desktopDir = Path.GetDirectoryName(typeof(Form).Assembly.Location);
        if (!string.IsNullOrEmpty(coreDir) &&
            !string.IsNullOrEmpty(desktopDir) &&
            Version.TryParse(Path.GetFileName(coreDir), out Version? currentVersion))
        {
            string? coreParent = Path.GetDirectoryName(coreDir);
            string? desktopParent = Path.GetDirectoryName(desktopDir);
            if (!string.IsNullOrEmpty(coreParent) &&
                !string.IsNullOrEmpty(desktopParent) &&
                string.Equals(Path.GetFileName(coreParent), "Microsoft.NETCore.App", StringComparison.OrdinalIgnoreCase) &&
                string.Equals(Path.GetFileName(desktopParent), "Microsoft.WindowsDesktop.App", StringComparison.OrdinalIgnoreCase))
            {
                _currentCoreDir = coreDir;
                _currentDesktopDir = desktopDir;
                _coreParentDir = coreParent;
                _desktopParentDir = desktopParent;
                _currentVersion = currentVersion;

                _coreParentWatcher = TryCreateWatcher(coreParent, NotifyFilters.DirectoryName);
                _currentCoreWatcher = TryCreateWatcher(coreDir, NotifyFilters.FileName);
                _pollTimer = new System.Threading.Timer(_ => CheckForUpdate(), null, PollIntervalMs, PollIntervalMs);
            }
        }
    }

    /// <summary>
    /// Registers the application with Windows Restart Manager so Windows/MSI updates can cleanly
    /// close and relaunch it with its original command-line arguments.
    /// </summary>
    public static void RegisterForWindowsRestart(string[] args)
    {
        try
        {
            string commandLine = BuildCommandLine(StripInternalArgs(args));
            // Pass a single space when no arguments exist so Restart Manager keeps the registration active.
            RegisterApplicationRestart(string.IsNullOrEmpty(commandLine) ? " " : commandLine, RestartNoCrash | RestartNoHang);
        }
        catch
        {
            // Best-effort integration; ignore if unavailable.
        }
    }

    /// <summary>
    /// Returns true if <paramref name="exception"/> indicates a missing .NET framework assembly,
    /// which happens when a servicing update deletes DLLs from the active runtime directory.
    /// </summary>
    public bool IsRuntimeAssemblyMissing(Exception exception)
    {
        foreach (Exception current in EnumerateExceptions(exception))
        {
            if (current is FileNotFoundException fnf)
            {
                if (IsCurrentRuntimeDegraded())
                {
                    return true;
                }

                string? fileName = fnf.FileName;
                if (!string.IsNullOrEmpty(fileName) &&
                    (fileName.StartsWith("System.", StringComparison.OrdinalIgnoreCase) ||
                     fileName.StartsWith("Microsoft.", StringComparison.OrdinalIgnoreCase) ||
                     fileName.StartsWith("mscorlib", StringComparison.OrdinalIgnoreCase) ||
                     fileName.StartsWith("netstandard", StringComparison.OrdinalIgnoreCase)))
                {
                    return true;
                }
            }
        }

        return false;
    }

    /// <summary>
    /// Returns true when a replacement runtime is installed and restarting will not loop on the same version.
    /// </summary>
    public bool CanRestartForRecovery()
    {
        if (_currentVersion is null || _coreParentDir is null || _desktopParentDir is null)
        {
            return false;
        }

        if (_restartedFromVersion is not null && _restartedFromVersion == _currentVersion)
        {
            return false;
        }

        return HasReplacementRuntime(requireNewer: false);
    }

    /// <summary>
    /// Launches a fresh instance of this application using Win32 ShellExecuteW so that the restart
    /// still works even if System.Diagnostics.Process.dll has already been deleted from disk.
    /// </summary>
    public bool TryRestart(bool startHidden)
    {
        string? exePath = Environment.ProcessPath;
        if (string.IsNullOrEmpty(exePath) || !File.Exists(exePath))
        {
            return false;
        }

        bool isDotnetHost = string.Equals(Path.GetFileName(exePath), "dotnet.exe", StringComparison.OrdinalIgnoreCase);
        var launchArgs = new List<string>();
        if (isDotnetHost)
        {
            string[] commandLineArgs = Environment.GetCommandLineArgs();
            if (commandLineArgs.Length == 0 || string.IsNullOrEmpty(commandLineArgs[0]))
            {
                return false;
            }
            launchArgs.Add(commandLineArgs[0]);
        }

        launchArgs.AddRange(_originalArgs);
        if (startHidden)
        {
            launchArgs.Add("--hidden");
        }

        if (_currentVersion is not null)
        {
            launchArgs.Add("--restarted-from");
            launchArgs.Add(_currentVersion.ToString());
        }

        string parameters = BuildCommandLine(launchArgs);
        int showCmd = isDotnetHost && startHidden ? SwHide : SwShowNormal;
        nint result = ShellExecuteW(0, "open", exePath, parameters, Environment.CurrentDirectory, showCmd);
        return result > 32;
    }

    public void Dispose()
    {
        lock (_gate)
        {
            if (_disposed)
            {
                return;
            }
            _disposed = true;
            _pollTimer?.Dispose();
        }

        _coreParentWatcher?.Dispose();
        _currentCoreWatcher?.Dispose();
    }

    private FileSystemWatcher? TryCreateWatcher(string path, NotifyFilters filter)
    {
        try
        {
            var watcher = new FileSystemWatcher(path)
            {
                IncludeSubdirectories = false,
                NotifyFilter = filter,
            };
            watcher.Created += (_, _) => ScheduleCheck();
            watcher.Deleted += (_, _) => ScheduleCheck();
            watcher.Renamed += (_, _) => ScheduleCheck();
            watcher.Error += (_, _) => ScheduleCheck();
            watcher.EnableRaisingEvents = true;
            return watcher;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException)
        {
            return null;
        }
    }

    private void ScheduleCheck()
    {
        lock (_gate)
        {
            if (_disposed || _notified || _pollTimer is null)
            {
                return;
            }

            try
            {
                _pollTimer.Change(SettleDelayMs, PollIntervalMs);
            }
            catch (ObjectDisposedException)
            {
                // Ignore race during shutdown.
            }
        }
    }

    private void CheckForUpdate()
    {
        lock (_gate)
        {
            if (_disposed || _notified)
            {
                return;
            }
        }

        if (!IsUpdateReady())
        {
            return;
        }

        lock (_gate)
        {
            if (_disposed || _notified)
            {
                return;
            }
            _notified = true;
        }

        UpdateAvailable?.Invoke();
    }

    private bool IsUpdateReady()
    {
        if (_currentVersion is null || _coreParentDir is null || _desktopParentDir is null)
        {
            return false;
        }

        if (_restartedFromVersion is not null && _restartedFromVersion == _currentVersion)
        {
            return false;
        }

        bool degraded = IsCurrentRuntimeDegraded();
        return HasReplacementRuntime(requireNewer: !degraded);
    }

    private bool IsCurrentRuntimeDegraded()
    {
        if (_currentCoreDir is null || _currentDesktopDir is null)
        {
            return false;
        }

        return !IsRuntimeComplete(_currentCoreDir, _currentDesktopDir);
    }

    private bool HasReplacementRuntime(bool requireNewer)
    {
        if (_currentVersion is null || _coreParentDir is null || _desktopParentDir is null || !Directory.Exists(_coreParentDir))
        {
            return false;
        }

        try
        {
            foreach (string dir in Directory.EnumerateDirectories(_coreParentDir))
            {
                string folderName = Path.GetFileName(dir);
                if (!Version.TryParse(folderName, out Version? candidate))
                {
                    continue;
                }

                if (candidate.Major != _currentVersion.Major || candidate.Minor != _currentVersion.Minor)
                {
                    continue;
                }

                bool acceptable = requireNewer
                    ? candidate > _currentVersion
                    : candidate != _currentVersion;
                if (!acceptable)
                {
                    continue;
                }

                string candidateDesktopDir = Path.Combine(_desktopParentDir, folderName);
                if (IsRuntimeComplete(dir, candidateDesktopDir))
                {
                    return true;
                }
            }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return false;
        }

        return false;
    }

    private static bool IsRuntimeComplete(string coreDir, string desktopDir)
    {
        return File.Exists(Path.Combine(coreDir, "Microsoft.NETCore.App.deps.json")) &&
               File.Exists(Path.Combine(coreDir, "System.Diagnostics.Process.dll")) &&
               File.Exists(Path.Combine(desktopDir, "Microsoft.WindowsDesktop.App.deps.json")) &&
               File.Exists(Path.Combine(desktopDir, "System.Windows.Forms.dll"));
    }

    private static IEnumerable<Exception> EnumerateExceptions(Exception root)
    {
        var stack = new Stack<Exception>();
        stack.Push(root);
        while (stack.Count > 0)
        {
            Exception current = stack.Pop();
            yield return current;

            if (current is AggregateException aggregate)
            {
                foreach (Exception inner in aggregate.InnerExceptions)
                {
                    stack.Push(inner);
                }
            }
            else if (current.InnerException is not null)
            {
                stack.Push(current.InnerException);
            }
        }
    }

    private static string[] StripInternalArgs(string[] args)
    {
        var result = new List<string>(args.Length);
        for (int i = 0; i < args.Length; i++)
        {
            if (string.Equals(args[i], "--hidden", StringComparison.OrdinalIgnoreCase))
            {
                continue;
            }

            if (string.Equals(args[i], "--restarted-from", StringComparison.OrdinalIgnoreCase))
            {
                i++;
                continue;
            }

            result.Add(args[i]);
        }

        return result.ToArray();
    }

    private static string BuildCommandLine(IEnumerable<string> args)
    {
        var sb = new StringBuilder();
        foreach (string arg in args)
        {
            if (sb.Length > 0)
            {
                sb.Append(' ');
            }
            sb.Append(QuoteArgument(arg));
        }

        return sb.ToString();
    }

    private static string QuoteArgument(string arg)
    {
        if (arg.Length == 0)
        {
            return "\"\"";
        }

        bool needsQuotes = false;
        foreach (char c in arg)
        {
            if (char.IsWhiteSpace(c) || c == '"')
            {
                needsQuotes = true;
                break;
            }
        }

        if (!needsQuotes)
        {
            return arg;
        }

        var sb = new StringBuilder(arg.Length + 4);
        sb.Append('"');
        int backslashes = 0;
        foreach (char c in arg)
        {
            if (c == '\\')
            {
                backslashes++;
            }
            else if (c == '"')
            {
                sb.Append('\\', backslashes * 2 + 1);
                sb.Append('"');
                backslashes = 0;
            }
            else
            {
                if (backslashes > 0)
                {
                    sb.Append('\\', backslashes);
                    backslashes = 0;
                }
                sb.Append(c);
            }
        }

        if (backslashes > 0)
        {
            sb.Append('\\', backslashes * 2);
        }
        sb.Append('"');
        return sb.ToString();
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern int RegisterApplicationRestart(string? pwzCommandLine, uint dwFlags);

    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    private static extern nint ShellExecuteW(
        nint hwnd,
        string? lpOperation,
        string lpFile,
        string? lpParameters,
        string? lpDirectory,
        int nShowCmd);
}
