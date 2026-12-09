namespace LittleBearPublisher;

/// <summary>
/// Lists firmware that is ready to publish and uploads the selected item or all of them.
/// Watches the repo's build output so the list updates as compiles finish.
/// </summary>
internal sealed class MainForm : Form
{
    private const int DebounceMs = 3000;

    private readonly string _repoRoot;
    private readonly HubClient _hub;
    private readonly RuntimeUpdateMonitor _runtimeMonitor;
    private readonly FirmwareScanner _scanner;
    private readonly FirmwareBuilder _builder;
    private readonly FileSystemWatcher _watcher;
    private readonly FileSystemWatcher? _vmBuildsWatcher;
    private readonly System.Windows.Forms.Timer _debounce = new() { Interval = DebounceMs };
    private readonly HashSet<string> _notified = [];
    private readonly Dictionary<string, (string Error, string ErrorDetails, DateTime BinBuilt)> _failedStatus = new(StringComparer.OrdinalIgnoreCase);

    private readonly ListView _list = new() { Dock = DockStyle.Fill, View = View.Details, FullRowSelect = true, MultiSelect = true, HideSelection = false };
    private readonly ToolTip _errorToolTip = new() { AutoPopDelay = 30000, InitialDelay = 300, ReshowDelay = 100 };
    private ListViewItem? _toolTipRow;
    private readonly Button _refreshButton = new() { Text = "Refresh", AutoSize = true };
    private readonly Button _buildSelectedButton = new() { Text = "Build", AutoSize = true, Enabled = false };
    private readonly Button _haltButton = new() { Text = "Halt", AutoSize = true, Enabled = false };
    private readonly Button _uploadSelectedButton = new() { Text = "Publish", AutoSize = true, Enabled = false };
    private readonly CheckBox _autoUploadCheckBox = new() { Text = "Auto-upload", AutoSize = true, Padding = new Padding(8, 6, 0, 0) };
    private const int LogVisibleLines = 4;

    private readonly TextBox _log = new() { Dock = DockStyle.Bottom, Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.Vertical };
    private readonly Icon _appIcon = LoadAppIcon();
    private readonly Font _readyFont;
    private readonly NotifyIcon _tray = new() { Visible = true };

    private List<FirmwareItem> _items = [];
    private bool _busy;
    private CancellationTokenSource? _buildCts;
    private bool _rescanRequested;
    private bool _exiting;
    private bool _startHidden;
    private bool _initialRefreshStarted;
    private bool _restartPending;
    private bool _restarting;
    private int _sortColumn = -1;
    private bool _sortAscending = true;

    public MainForm(string repoRoot, HubClient hub, RuntimeUpdateMonitor runtimeMonitor, bool startHidden = false)
    {
        _repoRoot = repoRoot;
        _hub = hub;
        _runtimeMonitor = runtimeMonitor;
        _startHidden = startHidden;
        _scanner = new FirmwareScanner(repoRoot);
        _builder = new FirmwareBuilder(repoRoot);
        _readyFont = new Font(_list.Font, FontStyle.Bold);

        Text = $"Little Bear Publisher - build {GetBuildStamp()}";
        Icon = _appIcon;
        _tray.Icon = _appIcon;
        Width = 900;
        Height = 560;
        StartPosition = FormStartPosition.CenterScreen;

        _list.Columns.Add("Sketch", 190);
        _list.Columns.Add("Board", 230);
        _list.Columns.Add("Version", 90);
        _list.Columns.Add("Build Date", 140);
        _list.Columns.Add("Server Version", 110);
        _list.Columns.Add("Server Build Date", 140);
        _list.Columns.Add("Status", 140);
        RestoreWindowBounds();

        _log.Height = GetTextBoxHeightForLines(_log, LogVisibleLines);
        _log.MinimumSize = new Size(0, _log.Height);

        var buttons = new FlowLayoutPanel { Dock = DockStyle.Top, AutoSize = true, Padding = new Padding(4), WrapContents = false };
        buttons.Controls.AddRange([_refreshButton, _buildSelectedButton, _haltButton, _uploadSelectedButton, _autoUploadCheckBox]);

        Controls.Add(_list);
        Controls.Add(_log);
        Controls.Add(buttons);

        var menu = new ContextMenuStrip();
        menu.Items.Add("Open", null, (_, _) => ShowWindow());
        menu.Items.Add("Exit", null, (_, _) => { _exiting = true; Close(); });
        _tray.ContextMenuStrip = menu;
        _tray.Text = "Little Bear Publisher";
        _tray.DoubleClick += (_, _) => ShowWindow();
        _tray.BalloonTipClicked += (_, _) => ShowWindow();

        _refreshButton.Click += async (_, _) => await RefreshAsync();
        _buildSelectedButton.Click += async (_, _) => await BuildAsync(SelectedBuildableItems());
        _haltButton.Click += (_, _) => HaltBuild();
        _uploadSelectedButton.Click += async (_, _) => await UploadAsync(SelectedUploadableItems());
        _list.SelectedIndexChanged += (_, _) => UpdateButtons();
        _list.ColumnClick += (_, e) => SortBy(e.Column);
        _list.MouseMove += (_, e) => UpdateListToolTip(e.Location);
        _list.MouseLeave += (_, _) => ClearListToolTip();

        ContextMenuStrip listMenu = new();
        ToolStripMenuItem buildSelected = new("Build");
        buildSelected.Click += async (_, _) => await BuildAsync(SelectedBuildableItems());
        listMenu.Items.Add(buildSelected);
        ToolStripMenuItem buildSketch = new("Build Sketch (All Boards)");
        buildSketch.Click += async (_, _) => await BuildAsync(SelectedSketchItems());
        listMenu.Items.Add(buildSketch);
        listMenu.Items.Add(new ToolStripSeparator());
        ToolStripMenuItem uploadAnyway = new("Publish");
        uploadAnyway.Click += async (_, _) => await UploadAsync(SelectedUploadableItems());
        listMenu.Items.Add(uploadAnyway);
        ToolStripMenuItem deleteSelected = new("Delete");
        deleteSelected.Click += async (_, _) => await DeleteAsync(SelectedBuildableItems());
        listMenu.Items.Add(deleteSelected);
        listMenu.Opening += (_, e) =>
        {
            bool hasBuildable = SelectedBuildableItems().Count > 0;
            bool hasUploadable = SelectedUploadableItems().Count > 0;
            buildSelected.Enabled = !_busy && hasBuildable;
            buildSketch.Enabled = !_busy && SelectedSketchItems().Count > 0;
            uploadAnyway.Enabled = !_busy && hasUploadable;
            deleteSelected.Enabled = !_busy && hasBuildable;
            e.Cancel = !hasBuildable && !hasUploadable;
        };
        _list.ContextMenuStrip = listMenu;

        _debounce.Tick += async (_, _) =>
        {
            _debounce.Stop();
            await RefreshAsync();
        };

        _watcher = new FileSystemWatcher(repoRoot)
        {
            IncludeSubdirectories = true,
            InternalBufferSize = 64 * 1024,
            NotifyFilter = NotifyFilters.FileName | NotifyFilters.LastWrite | NotifyFilters.Size | NotifyFilters.CreationTime,
        };
        _watcher.Changed += (_, e) => OnPathChanged(e.FullPath);
        _watcher.Created += (_, e) => OnPathChanged(e.FullPath);
        _watcher.Renamed += (_, e) => OnPathChanged(e.FullPath);
        _watcher.EnableRaisingEvents = true;

        string vmBuildsRoot = Path.Combine(Path.GetTempPath(), "VMBuilds");
        Directory.CreateDirectory(vmBuildsRoot);
        _vmBuildsWatcher = new FileSystemWatcher(vmBuildsRoot)
        {
            IncludeSubdirectories = true,
            InternalBufferSize = 64 * 1024,
            NotifyFilter = NotifyFilters.FileName | NotifyFilters.LastWrite | NotifyFilters.Size | NotifyFilters.CreationTime,
        };
        _vmBuildsWatcher.Changed += (_, e) => OnPathChanged(e.FullPath);
        _vmBuildsWatcher.Created += (_, e) => OnPathChanged(e.FullPath);
        _vmBuildsWatcher.Renamed += (_, e) => OnPathChanged(e.FullPath);
        _vmBuildsWatcher.EnableRaisingEvents = true;

        _runtimeMonitor.UpdateAvailable += OnRuntimeUpdateAvailable;

        Shown += async (_, _) => await StartInitialRefreshAsync();
        Log($"Watching {repoRoot}; server {hub.Server}");
    }

    private static string SettingsPath => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
        "LittleBearPublisher",
        "window.json");

    private sealed record WindowSettings(int X, int Y, int Width, int Height, bool Maximized, int[]? ColumnWidths = null, int SortColumn = -1, bool SortAscending = true, bool AutoUpload = false);

    /// <summary>
    /// Restores the last saved window position and size, if it is still on a connected screen.
    /// </summary>
    private void RestoreWindowBounds()
    {
        try
        {
            if (!File.Exists(SettingsPath))
            {
                return;
            }

            WindowSettings? saved = System.Text.Json.JsonSerializer.Deserialize<WindowSettings>(File.ReadAllText(SettingsPath));
            if (saved is null)
            {
                return;
            }

            if (saved.ColumnWidths is not null)
            {
                int count = Math.Min(saved.ColumnWidths.Length, _list.Columns.Count);
                for (int i = 0; i < count; i++)
                {
                    _list.Columns[i].Width = saved.ColumnWidths[i];
                }
            }

            if (saved.SortColumn >= 0 && saved.SortColumn < _list.Columns.Count)
            {
                _sortColumn = saved.SortColumn;
                _sortAscending = saved.SortAscending;
                UpdateSortHeaders();
            }

            _autoUploadCheckBox.Checked = saved.AutoUpload;

            if (saved.Width < 300 || saved.Height < 200)
            {
                return;
            }

            Rectangle bounds = new(saved.X, saved.Y, saved.Width, saved.Height);
            if (!Screen.AllScreens.Any(s => s.WorkingArea.IntersectsWith(bounds)))
            {
                return;
            }

            StartPosition = FormStartPosition.Manual;
            Bounds = bounds;
            if (saved.Maximized)
            {
                WindowState = FormWindowState.Maximized;
            }
        }
        catch (Exception ex) when (ex is IOException or System.Text.Json.JsonException or UnauthorizedAccessException)
        {
            Log($"Could not restore window size: {ex.Message}");
        }
    }

    /// <summary>
    /// Saves the current window position and size (the normal bounds when maximized or minimized).
    /// </summary>
    private void SaveBounds()
    {
        try
        {
            Rectangle bounds = WindowState == FormWindowState.Normal ? Bounds : base.RestoreBounds;
            Directory.CreateDirectory(Path.GetDirectoryName(SettingsPath)!);
            File.WriteAllText(
                SettingsPath,
                System.Text.Json.JsonSerializer.Serialize(
                    new WindowSettings(
                        bounds.X,
                        bounds.Y,
                        bounds.Width,
                        bounds.Height,
                        WindowState == FormWindowState.Maximized,
                        _list.Columns.Cast<ColumnHeader>().Select(c => c.Width).ToArray(),
                        _sortColumn,
                        _sortAscending,
                        _autoUploadCheckBox.Checked)));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            Log($"Could not save window size: {ex.Message}");
        }
    }

    protected override void SetVisibleCore(bool value)
    {
        if (_startHidden && value)
        {
            _startHidden = false;
            if (!IsHandleCreated)
            {
                CreateHandle();
            }

            base.SetVisibleCore(false);
            BeginInvoke(async () => await StartInitialRefreshAsync());
            return;
        }

        base.SetVisibleCore(value);
    }

    protected override void OnFormClosing(FormClosingEventArgs e)
    {
        SaveBounds();

        if (!_exiting && e.CloseReason == CloseReason.UserClosing)
        {
            e.Cancel = true;
            Hide();
            return;
        }

        _runtimeMonitor.UpdateAvailable -= OnRuntimeUpdateAvailable;
        _watcher.Dispose();
        _vmBuildsWatcher?.Dispose();
        _buildCts?.Cancel();
        _errorToolTip.Dispose();
        _tray.Visible = false;
        _tray.Dispose();
        base.OnFormClosing(e);
    }

    private Task StartInitialRefreshAsync()
    {
        if (_initialRefreshStarted)
        {
            return Task.CompletedTask;
        }

        _initialRefreshStarted = true;
        return RefreshAsync();
    }

    private void OnRuntimeUpdateAvailable()
    {
        if (!IsHandleCreated || IsDisposed)
        {
            return;
        }

        try
        {
            BeginInvoke(() =>
            {
                if (_exiting || _restarting || IsDisposed)
                {
                    return;
                }

                if (_busy)
                {
                    _restartPending = true;
                    Log("Detected .NET runtime update; will restart when idle.");
                    return;
                }

                RestartForRuntimeUpdate("Detected .NET runtime update; restarting...");
            });
        }
        catch (Exception ex) when (ex is ObjectDisposedException or InvalidOperationException)
        {
            // Ignore races during form shutdown.
        }
    }

    /// <summary>
    /// Saves state, launches a fresh instance against the updated .NET runtime, and closes this process.
    /// </summary>
    public void RestartForRuntimeUpdate(string reason)
    {
        if (_restarting || _exiting || IsDisposed)
        {
            return;
        }

        _restarting = true;
        _restartPending = false;
        Log(reason);
        SaveBounds();

        if (_runtimeMonitor.TryRestart(startHidden: !Visible))
        {
            _exiting = true;
            Close();
            return;
        }

        _restarting = false;
        Log("Could not restart automatically; please close and reopen Little Bear Publisher.");
    }

    private bool TryCompletePendingRestart()
    {
        if (!_restartPending || _busy || _restarting || _exiting || IsDisposed)
        {
            return false;
        }

        RestartForRuntimeUpdate("Restarting to apply .NET runtime update...");
        return true;
    }

    private static Icon LoadAppIcon()
    {
        using Stream stream = typeof(MainForm).Assembly.GetManifestResourceStream("littlebear.ico")!;

        return new Icon(stream);
    }

    /// <summary>
    /// Computes the height a multiline TextBox needs to show exactly <paramref name="lines"/> lines,
    /// matching the given box's font and border style (borders/internal padding vary by style).
    /// </summary>
    private static int GetTextBoxHeightForLines(TextBox textBox, int lines)
    {
        using TextBox measure = new()
        {
            Multiline = true,
            Font = textBox.Font,
            BorderStyle = textBox.BorderStyle,
            Lines = Enumerable.Repeat("", lines).ToArray(),
        };

        return measure.GetPreferredSize(new Size(textBox.Width, 0)).Height;
    }

    /// <summary>
    /// Returns the running executable's last-write time, used as a visible identifier
    /// in the titlebar so it's obvious whether a freshly built binary is actually running.
    /// </summary>
    private static string GetBuildStamp()
    {
        string exePath = Environment.ProcessPath ?? Application.ExecutablePath;
        return File.GetLastWriteTime(exePath).ToString("yyyy-MM-dd h:mm:ss tt");
    }

    private void ShowWindow()
    {
        Show();
        WindowState = FormWindowState.Normal;
        Activate();
    }

    private void OnPathChanged(string path)
    {
        bool relevant =
            (path.EndsWith(".ino.bin", StringComparison.OrdinalIgnoreCase) ||
             path.EndsWith(".ino", StringComparison.OrdinalIgnoreCase) ||
             path.EndsWith("LibraryVersion.h", StringComparison.OrdinalIgnoreCase)) &&
            !path.Contains($"{Path.DirectorySeparatorChar}_publish{Path.DirectorySeparatorChar}") &&
            !path.StartsWith(Path.Combine(_repoRoot, "LittleBearPublisher") + Path.DirectorySeparatorChar, StringComparison.OrdinalIgnoreCase);

        if (relevant && IsHandleCreated)
        {
            BeginInvoke(() =>
            {
                _debounce.Stop();
                _debounce.Start();
            });
        }
    }

    private async Task RefreshAsync()
    {
        if (_busy)
        {
            _rescanRequested = true;
            return;
        }

        List<FirmwareItem> newlyReady = [];
        _busy = true;
        UpdateButtons();
        try
        {
            do
            {
                _rescanRequested = false;
                _items = await _scanner.ScanAsync(_hub, false);
                foreach (var item in _items)
                {
                    if (_failedStatus.TryGetValue(item.Firmware, out var failure))
                    {
                        if (item.Built > failure.BinBuilt)
                        {
                            _failedStatus.Remove(item.Firmware);
                        }
                        else
                        {
                            item.Detail = failure.Error;
                            item.ErrorDetails = failure.ErrorDetails;
                        }
                    }
                }
                PopulateList();
                newlyReady.AddRange(NotifyNewReady());
            }
            while (_rescanRequested);
        }
        catch (Exception ex)
        {
            Log($"Scan failed: {ex.Message}");
        }
        finally
        {
            _busy = false;
            UpdateButtons();
        }

        if (TryCompletePendingRestart())
        {
            return;
        }

        if (_autoUploadCheckBox.Checked && newlyReady.Count > 0)
        {
            await UploadAsync(newlyReady);
        }
    }

    /// <summary>
    /// Sorts by the clicked column; clicking the same column again reverses the order.
    /// </summary>
    /// <param name="column">Index of the clicked column.</param>
    private void SortBy(int column)
    {
        _sortAscending = column != _sortColumn || !_sortAscending;
        _sortColumn = column;
        UpdateSortHeaders();
        PopulateList();
    }

    private void UpdateSortHeaders()
    {
        string[] titles = ["Sketch", "Board", "Version", "Build Date", "Server Version", "Server Build Date", "Status"];
        for (int i = 0; i < _list.Columns.Count; i++)
        {
            _list.Columns[i].Text = i == _sortColumn ? $"{titles[i]} {(_sortAscending ? "\u25B2" : "\u25BC")}" : titles[i];
        }
    }

    private IEnumerable<FirmwareItem> SortedItems()
    {
        if (_sortColumn < 0)
        {
            return _items;
        }

        Comparison<FirmwareItem> compare = _sortColumn switch
        {
            1 => (a, b) => string.Compare(a.BoardName, b.BoardName, StringComparison.OrdinalIgnoreCase),
            2 => (a, b) => CompareVersions(a.Version, b.Version),
            3 => (a, b) => a.Built.CompareTo(b.Built),
            4 => (a, b) => string.Compare(a.ServerVersion, b.ServerVersion, StringComparison.OrdinalIgnoreCase),
            5 => (a, b) => CompareBuildTimes(a.ServerBuildTime, b.ServerBuildTime),
            6 => (a, b) => string.Compare(a.StatusText, b.StatusText, StringComparison.OrdinalIgnoreCase),
            _ => (a, b) => string.Compare(a.Sketch, b.Sketch, StringComparison.OrdinalIgnoreCase),
        };

        int direction = _sortAscending ? 1 : -1;

        // List.Sort is unstable, so use OrderBy to keep equal rows in their scan order.
        return _items.OrderBy(i => i, Comparer<FirmwareItem>.Create((a, b) => direction * compare(a, b)));
    }

    private static int CompareVersions(string a, string b)
    {
        return Version.TryParse(a, out Version? va) && Version.TryParse(b, out Version? vb)
            ? va.CompareTo(vb)
            : string.Compare(a, b, StringComparison.OrdinalIgnoreCase);
    }

    private static int CompareBuildTimes(string? a, string? b)
    {
        bool hasA = DateText.TryParse(a, out DateTime da);
        bool hasB = DateText.TryParse(b, out DateTime db);
        if (hasA && hasB)
        {
            return da.CompareTo(db);
        }

        return string.Compare(a, b, StringComparison.OrdinalIgnoreCase);
    }

    private void PopulateList()
    {
        _toolTipRow = null;
        _list.BeginUpdate();
        _list.Items.Clear();
        foreach (var item in SortedItems())
        {
            var row = new ListViewItem(item.Sketch) { Tag = item };
            row.SubItems.Add(item.BoardName);
            row.SubItems.Add(item.Version);
            row.SubItems.Add(item.Status == FirmwareStatus.Skipped ? "" : DateText.Format(item.Built));
            row.SubItems.Add(item.ServerVersion ?? "");
            row.SubItems.Add(DateText.Format(item.ServerBuildTime));
            row.SubItems.Add(item.StatusText);
            ApplyRowStyle(row, item);
            _list.Items.Add(row);
        }
        _list.EndUpdate();

        int ready = _items.Count(i => i.Status == FirmwareStatus.Ready);
        _tray.Text = ready == 0 ? "Little Bear Publisher: nothing to upload" : $"Little Bear Publisher: {ready} ready";
        UpdateButtons();
    }

    private void ApplyRowStyle(ListViewItem row, FirmwareItem item)
    {
        if (_failedStatus.ContainsKey(item.Firmware))
        {
            row.ForeColor = Color.Firebrick;
            row.Font = _readyFont;
        }
        else if (item.Status == FirmwareStatus.Ready)
        {
            row.ForeColor = Color.DarkGreen;
            row.Font = _readyFont;
        }
        else
        {
            row.ForeColor = Color.Gray;
            row.Font = _list.Font;
        }
    }

    private void SetRowStatus(FirmwareItem item, string status, bool isError = false, string? errorDetails = null)
    {
        string resolvedErrorDetails = isError ? (errorDetails ?? status) : "";
        if (isError)
        {
            _failedStatus[item.Firmware] = (status, resolvedErrorDetails, item.Built);
        }
        else
        {
            _failedStatus.Remove(item.Firmware);
        }

        item.Detail = status;
        item.ErrorDetails = resolvedErrorDetails;
        foreach (ListViewItem row in _list.Items)
        {
            if (ReferenceEquals(row.Tag, item) && row.SubItems.Count > 6)
            {
                row.SubItems[2].Text = item.Version;
                row.SubItems[3].Text = item.Status == FirmwareStatus.Skipped && item.Built == default ? "" : DateText.Format(item.Built);
                row.SubItems[4].Text = item.ServerVersion ?? "";
                row.SubItems[5].Text = DateText.Format(item.ServerBuildTime);
                row.SubItems[6].Text = status;
                ApplyRowStyle(row, item);
                if (ReferenceEquals(row, _toolTipRow))
                {
                    _toolTipRow = null;
                }
                break;
            }
        }
    }

    private void UpdateListToolTip(Point location)
    {
        ListViewItem? row = _list.GetItemAt(location.X, location.Y);
        if (ReferenceEquals(row, _toolTipRow))
        {
            return;
        }

        _toolTipRow = row;
        string? tip = (row?.Tag as FirmwareItem)?.ErrorDetails;
        _errorToolTip.SetToolTip(_list, string.IsNullOrEmpty(tip) ? null : tip);
    }

    private void ClearListToolTip()
    {
        _toolTipRow = null;
        _errorToolTip.SetToolTip(_list, null);
    }

    /// <summary>
    /// Marks freshly-ready firmware as seen, shows a tray notification for it (when hidden),
    /// and returns it so the caller can auto-upload it if that option is enabled.
    /// </summary>
    private List<FirmwareItem> NotifyNewReady()
    {
        var fresh = _items.Where(i => i.Status == FirmwareStatus.Ready && _notified.Add(i.Key)).ToList();
        if (fresh.Count > 0 && !Visible)
        {
            _tray.ShowBalloonTip(
                5000,
                "Firmware ready to upload",
                string.Join(", ", fresh.Select(i => $"{i.Firmware} {i.Version}")),
                ToolTipIcon.Info);
        }

        return fresh;
    }

    private List<FirmwareItem> SelectedBuildableItems()
    {
        return _list.SelectedItems
            .Cast<ListViewItem>()
            .Select(r => (FirmwareItem)r.Tag!)
            .Where(i => i.Board.Length > 0)
            .ToList();
    }

    private List<FirmwareItem> SelectedSketchItems()
    {
        HashSet<string> selectedSketches = _list.SelectedItems
            .Cast<ListViewItem>()
            .Select(r => ((FirmwareItem)r.Tag!).Sketch)
            .ToHashSet(StringComparer.OrdinalIgnoreCase);

        if (selectedSketches.Count == 0)
        {
            return [];
        }

        return _items
            .Where(i => i.Board.Length > 0 && selectedSketches.Contains(i.Sketch))
            .ToList();
    }

    private List<FirmwareItem> SelectedUploadableItems()
    {
        return _list.SelectedItems
            .Cast<ListViewItem>()
            .Select(r => (FirmwareItem)r.Tag!)
            .Where(i => i.BinPath.Length > 0)
            .ToList();
    }

    private void UpdateButtons()
    {
        _refreshButton.Enabled = !_busy;
        _buildSelectedButton.Enabled = !_busy && SelectedBuildableItems().Count > 0;
        _haltButton.Enabled = _buildCts is { IsCancellationRequested: false };
        _uploadSelectedButton.Enabled = !_busy && SelectedUploadableItems().Count > 0;
    }

    private void HaltBuild()
    {
        if (_buildCts is { IsCancellationRequested: false })
        {
            _buildCts.Cancel();
            _haltButton.Enabled = false;
            Log("Halting build...");
        }
    }

    private static readonly int MaxParallelBuilds = Math.Clamp(Environment.ProcessorCount / 4, 2, 8);

    private async Task BuildAsync(List<FirmwareItem> items)
    {
        if (_busy || items.Count == 0)
        {
            return;
        }

        _busy = true;
        _buildCts = new CancellationTokenSource();
        CancellationToken cancellationToken = _buildCts.Token;
        UpdateButtons();
        try
        {
            foreach (var item in items)
            {
                SetRowStatus(item, "Queued to build");
            }

            int parallelBuilds = Math.Min(MaxParallelBuilds, items.Count);
            int jobsPerBuild = Math.Max(2, Environment.ProcessorCount / parallelBuilds);

            using var semaphore = new SemaphoreSlim(parallelBuilds, parallelBuilds);
            var tasks = items.Select((item, index) => BuildSingleItemAsync(item, index + 1, items.Count, jobsPerBuild, semaphore, cancellationToken)).ToList();
            await Task.WhenAll(tasks);
        }
        finally
        {
            _buildCts.Dispose();
            _buildCts = null;
            _busy = false;
            UpdateButtons();
        }

        if (TryCompletePendingRestart())
        {
            return;
        }

        await RefreshAsync();
    }

    private async Task BuildSingleItemAsync(
        FirmwareItem item,
        int itemNumber,
        int totalCount,
        int jobsPerBuild,
        SemaphoreSlim semaphore,
        CancellationToken cancellationToken)
    {
        try
        {
            await semaphore.WaitAsync(cancellationToken);
        }
        catch (OperationCanceledException)
        {
            SetRowStatus(item, "Build halted");
            return;
        }

        try
        {
            if (cancellationToken.IsCancellationRequested)
            {
                SetRowStatus(item, "Build halted");
                return;
            }

            var sw = System.Diagnostics.Stopwatch.StartNew();
            string currentPhase = "Starting...";
            void UpdateBuildingStatus()
            {
                SetRowStatus(item, $"Building ({(int)sw.Elapsed.TotalSeconds}s): {currentPhase}");
            }

            using var timer = new System.Windows.Forms.Timer { Interval = 1000 };
            timer.Tick += (_, _) => UpdateBuildingStatus();
            timer.Start();

            var progress = new Progress<string>(step =>
            {
                currentPhase = step;
                UpdateBuildingStatus();
            });

            UpdateBuildingStatus();
            Log($"Building ({itemNumber}/{totalCount}) {item.Firmware}...");
            try
            {
                var (ok, detail, fullError) = await _builder.BuildAsync(item.Sketch, item.Board, jobsPerBuild, progress, cancellationToken);
                timer.Stop();
                int elapsedSecs = (int)sw.Elapsed.TotalSeconds;
                if (ok)
                {
                    await _scanner.RefreshItemAsync(item, _hub);
                }
                SetRowStatus(item, ok ? $"Built ({elapsedSecs}s)" : $"Build failed: {detail}", isError: !ok, errorDetails: fullError);
                Log(ok ? $"OK     built {item.Firmware} in {elapsedSecs}s" : $"FAILED {item.Firmware}: {detail}");

                if (ok && _autoUploadCheckBox.Checked && item.Status == FirmwareStatus.Ready)
                {
                    _notified.Add(item.Key);
                    SetRowStatus(item, "Uploading...");
                    Log($"Uploading {item.Firmware} {item.Version}...");
                    var (uploadOk, uploadDetail) = await _hub.UploadAsync(item, null);
                    if (uploadOk)
                    {
                        item.ServerVersion = item.Version;
                        item.ServerBuildTime = item.BuildTime;
                        item.Status = FirmwareStatus.UpToDate;
                    }
                    SetRowStatus(item, uploadOk ? "Uploaded" : $"Upload failed: {uploadDetail}", isError: !uploadOk);
                    Log(uploadOk ? $"OK     {item.Firmware} {item.Version}" : $"FAILED {item.Firmware}: {uploadDetail}");
                }
            }
            catch (OperationCanceledException)
            {
                timer.Stop();
                SetRowStatus(item, "Build halted");
                Log($"HALTED {item.Firmware} after {(int)sw.Elapsed.TotalSeconds}s");
            }
            catch (FileNotFoundException ex) when (_runtimeMonitor.IsRuntimeAssemblyMissing(ex) && _runtimeMonitor.CanRestartForRecovery())
            {
                timer.Stop();
                SetRowStatus(item, "Runtime updated; restarting...");
                Log("Detected missing .NET runtime assembly; restarting...");
                _restartPending = true;
                _buildCts?.Cancel();
            }
        }
        finally
        {
            semaphore.Release();
        }
    }

    private async Task UploadAsync(List<FirmwareItem> items)
    {
        if (_busy || items.Count == 0)
        {
            return;
        }

        _busy = true;
        UpdateButtons();
        try
        {
            for (int index = 1; index < items.Count; index++)
            {
                SetRowStatus(items[index], "Queued to upload");
            }

            foreach (var item in items)
            {
                SetRowStatus(item, "Uploading...");
                Log($"Uploading {item.Firmware} {item.Version}...");
                var (ok, detail) = await _hub.UploadAsync(item, null);
                if (ok)
                {
                    item.ServerVersion = item.Version;
                    item.ServerBuildTime = item.BuildTime;
                    item.Status = FirmwareStatus.UpToDate;
                }
                SetRowStatus(item, ok ? "Uploaded" : $"Upload failed: {detail}", isError: !ok);
                Log(ok ? $"OK     {item.Firmware} {item.Version}" : $"FAILED {item.Firmware}: {detail}");
            }
        }
        finally
        {
            _busy = false;
            UpdateButtons();
        }

        if (TryCompletePendingRestart())
        {
            return;
        }

        await RefreshAsync();
    }

    private async Task DeleteAsync(List<FirmwareItem> items)
    {
        if (_busy || items.Count == 0)
        {
            return;
        }

        string message = items.Count == 1
            ? $"Delete local build output for {items[0].Sketch} ({items[0].BoardName})?"
            : $"Delete local build output for {items.Count} selected items?";
        if (MessageBox.Show(this, message, "Delete Local Build", MessageBoxButtons.YesNo, MessageBoxIcon.Warning) != DialogResult.Yes)
        {
            return;
        }

        _busy = true;
        UpdateButtons();
        try
        {
            foreach (var item in items)
            {
                SetRowStatus(item, "Deleting...");
                Log($"Deleting local build for {item.Firmware}...");
                var (ok, detail) = _scanner.DeleteLocalBuilds(item);
                SetRowStatus(item, ok ? "Deleted" : $"Delete failed: {detail}", isError: !ok);
                Log(ok ? $"OK     deleted local build for {item.Firmware}" : $"FAILED {item.Firmware}: {detail}");
            }
        }
        finally
        {
            _busy = false;
            UpdateButtons();
        }

        if (TryCompletePendingRestart())
        {
            return;
        }

        await RefreshAsync();
    }

    private void Log(string message)
    {
        if (_log.TextLength > 0)
        {
            _log.AppendText(Environment.NewLine);
        }

        _log.AppendText($"{DateTime.Now:T}  {message}");
    }
}
