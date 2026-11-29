using System.Drawing;
using HidBridge.Host.Automation;
using HidBridge.Host.FirmwareUpdate;
using HidBridge.Host.Input;
using HidBridge.Host.Transport;

namespace HidBridge.Host.Ui;

internal sealed class BridgeMainForm : Form
{
    private static readonly Color PageBackgroundColor = Color.FromArgb(242, 246, 251);
    private static readonly Color CardSurfaceColor = Color.White;
    private static readonly Color CardBorderColor = Color.FromArgb(211, 221, 234);
    private static readonly Color AccentColor = Color.FromArgb(48, 105, 232);
    private static readonly Color DeepSurfaceColor = CardSurfaceColor;
    private static readonly Color PrimaryTextOnDeepSurface = Color.FromArgb(23, 35, 58);
    private static readonly Color SecondaryTextOnDeepSurface = Color.FromArgb(82, 106, 139);
    private static readonly Color SuccessTextOnDeepSurface = Color.FromArgb(19, 128, 88);
    private static readonly Color DangerTextOnDeepSurface = Color.FromArgb(157, 91, 35);
    private static readonly Color SecondaryButtonColor = Color.FromArgb(237, 243, 250);

    private readonly InputForwarder _input;
    private readonly AutomationController _automation;
    private readonly RuntimeLogSettings _logSettings;
    private readonly FirmwareUpdateApiServer? _firmwareUpdateApi;
    private readonly FirmwareFlashService? _firmwareFlash;
    private readonly SerialBridge? _serialBridge;
    private readonly MouseCursorLock _cursorLock = new();
    private readonly bool _enableCursorLock;
    private readonly MouseCaptureSurface _captureSurface;
    private readonly Label _statusLabel;
    private readonly Label _lanEndpointLabel;
    private readonly Label _endpointLabel;
    private SerialPortStatus? _pcPortStatus;
    private SerialPortStatus? _controlPortStatus;
    private readonly Label _homeShortcutLabel;
    private readonly TextBox _logTextBox;
    private readonly ComboBox _logModeComboBox;
    private readonly Button _statisticsButton;
    private readonly CheckBox _udpSmoothingCheckBox;
    private readonly ComboBox _udpSmoothingSlotsBox;
    private bool _refreshingSmoothing;
    private readonly TrackBar _outputSensitivityTrackBar;
    private readonly TextBox _outputSensitivityTextBox;
    private readonly Label _outputSensitivityDescriptionLabel;
    private readonly System.Windows.Forms.Timer _logFlushTimer;
    private readonly SplitContainer _split;
    private readonly TabControl _tabs;
    private readonly MacroPageControl _macroPage;
    private readonly LuaPageControl _luaPage;
    private readonly SettingsPageControl _settingsPage;
    private readonly NotifyIcon _notifyIcon;
    private readonly List<string> _pendingLogs = [];
    private bool _updatingOutputSensitivity;
    private bool _statisticsReadActive;
    private const int MaxVisibleLogCharacters = 500_000;

    private bool _closing;
    private bool _forceClose;

    internal BridgeMainForm(
        InputForwarder input,
        AutomationController automation,
        string endpointDescription,
        RuntimeLogSettings? logSettings = null,
        FirmwareUpdateApiServer? firmwareUpdateApi = null,
        FirmwareFlashService? firmwareFlash = null,
        bool enableCursorLock = true,
        string? lanEndpointDescription = null,
        SerialBridge? serialBridge = null)
    {
        _input = input;
        _automation = automation;
        _enableCursorLock = enableCursorLock;
        _serialBridge = serialBridge;
        double configuredOutputSensitivity = MouseOutputSensitivity.Clamp(automation.Settings.OutputSensitivity);
        _automation.Settings.OutputSensitivity = configuredOutputSensitivity;
        _input.ConfigureOutputSensitivity(configuredOutputSensitivity);
        _logSettings = logSettings ?? new RuntimeLogSettings(RuntimeLogMode.Reduced);
        _firmwareUpdateApi = firmwareUpdateApi;
        _firmwareFlash = firmwareFlash;
        Text = "ESP32-S3 HID Bridge - 同步已关闭";
        Icon applicationIcon = LoadApplicationIcon();
        Icon = applicationIcon;
        StartPosition = FormStartPosition.CenterScreen;
        MinimumSize = new Size(900, 640);
        ClientSize = new Size(
            Math.Max(1024, automation.Settings.WindowWidth),
            Math.Max(700, automation.Settings.WindowHeight));
        Font = new Font("Microsoft YaHei UI", 10, FontStyle.Regular);
        BackColor = PageBackgroundColor;

        _captureSurface = new MouseCaptureSurface();
        _statusLabel = new Label
        {
            Dock = DockStyle.Fill,
            TextAlign = ContentAlignment.MiddleLeft,
            AutoEllipsis = true,
            AutoSize = false,
            Margin = new Padding(0),
            Text = "同步已关闭",
            ForeColor = SecondaryTextOnDeepSurface,
        };

        _lanEndpointLabel = new Label
        {
            Dock = DockStyle.Fill,
            TextAlign = ContentAlignment.MiddleLeft,
            AutoEllipsis = true,
            AutoSize = false,
            Margin = new Padding(12, 0, 0, 0),
            Text = lanEndpointDescription ?? "局域网 UDP 未启用",
            ForeColor = SecondaryTextOnDeepSurface,
            AccessibleName = "局域网 UDP 监听地址",
        };

        _endpointLabel = new Label
        {
            Dock = DockStyle.Fill,
            TextAlign = ContentAlignment.MiddleRight,
            AutoEllipsis = true,
            AutoSize = false,
            Margin = new Padding(0),
            Text = _serialBridge is null ? endpointDescription : FormatSerialEndpoints(null, null),
            AccessibleName = "串口连接状态",
            ForeColor = SecondaryTextOnDeepSurface,
        };

        _udpSmoothingCheckBox = new CheckBox
        {
            AutoSize = true,
            Height = 34,
            Margin = new Padding(0, 0, 8, 0),
            TextAlign = ContentAlignment.MiddleLeft,
            Text = "UDP 平滑",
            AccessibleName = "UDP 平滑功能开关",
            AccessibleDescription = "请先按 HOME 关闭同步，再切换 UDP 平滑。",
            Checked = true,
            BackColor = CardSurfaceColor,
            ForeColor = PrimaryTextOnDeepSurface,
            UseVisualStyleBackColor = true,
        };
        _udpSmoothingSlotsBox = new ComboBox
        {
            DropDownStyle = ComboBoxStyle.DropDownList,
            Width = 85,
            AccessibleName = "UDP 平滑槽数",
            Margin = new Padding(0, 0, 8, 0),
        };
        _udpSmoothingSlotsBox.Items.AddRange(new object[] { "5 槽", "10 槽", "15 槽", "20 槽" });
        _udpSmoothingSlotsBox.SelectedIndex = 0;
        _udpSmoothingSlotsBox.SelectedIndexChanged += (_, _) =>
        {
            if (!_refreshingSmoothing)
                _input.SelectUdpSmoothingSlots((_udpSmoothingSlotsBox.SelectedIndex + 1) * 5);
        };
        _udpSmoothingCheckBox.CheckedChanged += (_, _) =>
        {
            if (_refreshingSmoothing) return;
            _input.ConfigureUdpSmoothingSlots(_udpSmoothingCheckBox.Checked
                ? (_udpSmoothingSlotsBox.SelectedIndex + 1) * 5 : 0);
            AppendLog(_udpSmoothingCheckBox.Checked
                ? $"UDP 平滑已开启：M 板按 {(_udpSmoothingSlotsBox.SelectedIndex + 1) * 5} 个 1 ms 槽输出，P 不再平滑。"
                : $"UDP 平滑已关闭：EXE 以 {MouseReportPump.OutputFrequencyHz} Hz 聚合发送，开发板在下一 USB 周期直接输出。");
        };
        _outputSensitivityTrackBar = new TrackBar
        {
            Dock = DockStyle.Fill,
            AutoSize = false,
            Margin = new Padding(3, 8, 3, 0),
            Minimum = (int)(MouseOutputSensitivity.Minimum * MouseOutputSensitivity.TrackBarScale),
            Maximum = (int)(MouseOutputSensitivity.Maximum * MouseOutputSensitivity.TrackBarScale),
            TickFrequency = 30,
            TickStyle = TickStyle.BottomRight,
            Value = MouseOutputSensitivity.ToTrackBarValue(configuredOutputSensitivity),
            AccessibleName = "统一输出灵敏度",
            AccessibleDescription = "在发送到固件前按比例处理最终 X/Y 相对移动，范围 0.3 到 3.0。",
        };
        _outputSensitivityTextBox = new TextBox
        {
            Dock = DockStyle.Fill,
            TextAlign = HorizontalAlignment.Center,
            Text = MouseOutputSensitivity.Format(configuredOutputSensitivity),
            AccessibleName = "统一输出灵敏度数值",
            AccessibleDescription = "可直接输入 0.3 到 3.0 的灵敏度数值。",
            Margin = new Padding(0, 3, 0, 3),
        };
        _outputSensitivityTrackBar.ValueChanged += (_, _) =>
            ApplyOutputSensitivity(
                MouseOutputSensitivity.FromTrackBarValue(_outputSensitivityTrackBar.Value),
                persist: false);
        _outputSensitivityTrackBar.MouseUp += (_, _) => PersistOutputSensitivity();
        _outputSensitivityTrackBar.KeyUp += (_, _) => PersistOutputSensitivity();
        _outputSensitivityTextBox.KeyDown += (_, eventArgs) =>
        {
            if (eventArgs.KeyCode != Keys.Enter)
            {
                return;
            }
            CommitOutputSensitivityText();
            eventArgs.SuppressKeyPress = true;
            eventArgs.Handled = true;
        };
        _outputSensitivityTextBox.Leave += (_, _) => CommitOutputSensitivityText();

        TableLayoutPanel sensitivityControls = new()
        {
            Dock = DockStyle.Fill,
            ColumnCount = 3,
            RowCount = 1,
            Margin = new Padding(0),
            Padding = new Padding(0),
        };
        sensitivityControls.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 88));
        sensitivityControls.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        sensitivityControls.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 58));
        sensitivityControls.Controls.Add(new Label
        {
            Dock = DockStyle.Fill,
            TextAlign = ContentAlignment.TopLeft,
            Padding = new Padding(0, 2, 0, 0),
            Text = "输出灵敏度",
            ForeColor = PrimaryTextOnDeepSurface,
        }, 0, 0);
        sensitivityControls.Controls.Add(_outputSensitivityTrackBar, 1, 0);
        sensitivityControls.Controls.Add(_outputSensitivityTextBox, 2, 0);
        _outputSensitivityDescriptionLabel = new Label
        {
            Dock = DockStyle.Fill,
            TextAlign = ContentAlignment.MiddleLeft,
            Text = "发送到固件前处理最终 X/Y 移动；覆盖实体鼠标、UDP、Lua、宏，滚轮和按键不变。",
            ForeColor = SecondaryTextOnDeepSurface,
            AutoEllipsis = true,
            AccessibleName = "统一输出灵敏度说明",
        };

        TableLayoutPanel shortcutBar = new()
        {
            Dock = DockStyle.Top,
            Height = 52,
            Padding = new Padding(14, 5, 14, 5),
            ColumnCount = 3,
            RowCount = 1,
            AutoSize = false,
            BackColor = CardSurfaceColor,
            ForeColor = PrimaryTextOnDeepSurface,
        };
        shortcutBar.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 30));
        shortcutBar.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 46));
        shortcutBar.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 24));
        shortcutBar.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
        TableLayoutPanel statusBar = new()
        {
            Dock = DockStyle.Fill,
            ColumnCount = 2,
            RowCount = 1,
            Margin = new Padding(0),
            Padding = new Padding(0),
        };
        statusBar.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 90));
        statusBar.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        statusBar.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
        statusBar.Controls.Add(_statusLabel, 0, 0);
        statusBar.Controls.Add(_lanEndpointLabel, 1, 0);
        shortcutBar.Controls.Add(statusBar, 0, 0);
        // FlowDirection=RightToLeft 让平滑控件在中间列整体靠右。
        // 与原先“百分比空白列 + AutoSize 列”的嵌套 TableLayoutPanel 不同，FlowLayoutPanel 会按
        // 控件首选宽度布局，避免 DPI 或端点文本变化时把 CheckBox 的文字挤成不可见区域。
        FlowLayoutPanel udpOptionsBar = new()
        {
            Dock = DockStyle.Fill,
            FlowDirection = FlowDirection.RightToLeft,
            WrapContents = false,
            AutoSize = false,
            Margin = new Padding(0),
            Padding = new Padding(0),
        };
        _udpSmoothingCheckBox.Anchor = AnchorStyles.None;
        udpOptionsBar.Controls.Add(_udpSmoothingSlotsBox);
        udpOptionsBar.Controls.Add(_udpSmoothingCheckBox);
        shortcutBar.Controls.Add(udpOptionsBar, 1, 0);
        shortcutBar.Controls.Add(_endpointLabel, 2, 0);

        TableLayoutPanel endingBar = new()
        {
            Dock = DockStyle.Bottom,
            Height = 92,
            Padding = new Padding(14, 7, 14, 5),
            RowCount = 2,
            ColumnCount = 2,
            BackColor = CardSurfaceColor,
            ForeColor = SecondaryTextOnDeepSurface,
        };
        endingBar.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 62));
        endingBar.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 38));
        endingBar.RowStyles.Add(new RowStyle(SizeType.Absolute, 54));
        endingBar.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
        endingBar.Controls.Add(sensitivityControls, 0, 0);
        endingBar.Controls.Add(_outputSensitivityDescriptionLabel, 0, 1);
        _homeShortcutLabel = new Label
        {
            Dock = DockStyle.Fill,
            TextAlign = ContentAlignment.MiddleRight,
            AutoEllipsis = true,
            AccessibleName = "HOME 和 END 快捷键说明",
            Text = "HOME：切换 Host 同步状态    END：结束程序",
            ForeColor = DangerTextOnDeepSurface,
        };
        endingBar.Controls.Add(_homeShortcutLabel, 1, 0);
        endingBar.SetRowSpan(_homeShortcutLabel, 2);

        Panel capturePanel = new()
        {
            Dock = DockStyle.Fill,
            BackColor = PageBackgroundColor,
            ForeColor = PrimaryTextOnDeepSurface,
            Padding = new Padding(14, 12, 14, 6),
        };
        Panel captureCard = new()
        {
            Dock = DockStyle.Fill,
            BackColor = CardSurfaceColor,
            Padding = new Padding(16, 16, 16, 5),
        };
        captureCard.Paint += (_, eventArgs) =>
        {
            using Pen border = new(CardBorderColor);
            eventArgs.Graphics.DrawRectangle(border, 0, 0, Math.Max(0, captureCard.Width - 1), Math.Max(0, captureCard.Height - 1));
        };
        captureCard.Controls.Add(_captureSurface);
        captureCard.Controls.Add(endingBar);
        capturePanel.Controls.Add(captureCard);
        capturePanel.Controls.Add(shortcutBar);

        _logTextBox = new TextBox
        {
            Dock = DockStyle.Fill,
            Multiline = true,
            ReadOnly = true,
            ScrollBars = ScrollBars.Both,
            WordWrap = false,
            BackColor = Color.FromArgb(249, 250, 252),
            ForeColor = Color.FromArgb(38, 47, 61),
            Font = new Font("Cascadia Mono", 9, FontStyle.Regular),
            HideSelection = false,
        };
        Label logLabel = new()
        {
            Dock = DockStyle.Fill,
            TextAlign = ContentAlignment.MiddleLeft,
            Text = "运行日志（可选择、复制；滚动到上方后暂停自动跟随）",
            ForeColor = Color.FromArgb(58, 72, 92),
        };
        _logModeComboBox = new ComboBox
        {
            Dock = DockStyle.Fill,
            DropDownStyle = ComboBoxStyle.DropDownList,
            AccessibleName = "日志输出模式",
        };
        _logModeComboBox.Items.AddRange(["精简日志（高性能）", "完整日志（排障）"]);
        _logModeComboBox.SelectedIndex = _logSettings.FullLoggingEnabled ? 1 : 0;
        _logModeComboBox.SelectedIndexChanged += (_, _) =>
        {
            RuntimeLogMode mode = _logModeComboBox.SelectedIndex == 1
                ? RuntimeLogMode.Full
                : RuntimeLogMode.Reduced;
            if (_logSettings.SetMode(mode))
            {
                AppendLog(mode == RuntimeLogMode.Full
                    ? "日志窗口显示完整实时串口日志；大量界面刷新可能增加开销。"
                    : "日志窗口仅显示连接、统计、警告和错误；实时串口日志仍按设置保存到主机文件。");
            }
        };
        _statisticsButton = new Button
        {
            Dock = DockStyle.Fill,
            Text = "读取设备统计",
            Enabled = serialBridge is not null,
            BackColor = SecondaryButtonColor,
            ForeColor = PrimaryTextOnDeepSurface,
            UseVisualStyleBackColor = false,
            AccessibleName = "读取设备统计",
            AccessibleDescription = serialBridge is null
                ? "当前不是串口传输模式，无法读取设备统计。"
                : "通过当前已打开的主串口和对端镜像串口查询板卡内存统计与队列快照。",
            Margin = new Padding(8, 0, 0, 0),
        };
        _statisticsButton.Click += OnReadDeviceStatisticsClicked;
        TableLayoutPanel logPanel = new()
        {
            Dock = DockStyle.Fill,
            RowCount = 2,
            ColumnCount = 3,
            Padding = new Padding(14, 10, 14, 14),
            BackColor = PageBackgroundColor,
        };
        logPanel.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        logPanel.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 220));
        logPanel.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 152));
        logPanel.RowStyles.Add(new RowStyle(SizeType.Absolute, 30));
        logPanel.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
        logPanel.Controls.Add(logLabel, 0, 0);
        logPanel.Controls.Add(_logModeComboBox, 1, 0);
        logPanel.Controls.Add(_statisticsButton, 2, 0);
        logPanel.Controls.Add(_logTextBox, 0, 1);
        logPanel.SetColumnSpan(_logTextBox, 3);
        logPanel.Paint += (_, eventArgs) =>
        {
            using Pen border = new(CardBorderColor);
            eventArgs.Graphics.DrawRectangle(border, 0, 0, Math.Max(0, logPanel.Width - 1), Math.Max(0, logPanel.Height - 1));
        };

        _split = new SplitContainer
        {
            Dock = DockStyle.Fill,
            Orientation = Orientation.Horizontal,
            IsSplitterFixed = true,
            SplitterWidth = 5,
            BackColor = PageBackgroundColor,
        };
        _split.Panel1.BackColor = PageBackgroundColor;
        _split.Panel2.BackColor = PageBackgroundColor;
        _split.Panel1.Controls.Add(capturePanel);
        _split.Panel2.Controls.Add(logPanel);

        _macroPage = new MacroPageControl(_automation);
        _luaPage = new LuaPageControl(_automation);
        _settingsPage = new SettingsPageControl(
            _automation,
            firmwareUpdateApi,
            firmwareFlash,
            serialBridge);
        _tabs = new TabControl
        {
            Dock = DockStyle.Fill,
            Padding = Point.Empty,
            BackColor = CardSurfaceColor,
            ForeColor = PrimaryTextOnDeepSurface,
            DrawMode = TabDrawMode.OwnerDrawFixed,
            SizeMode = TabSizeMode.Fixed,
            ItemSize = new Size(96, 42),
        };
        TabPage captureTab = new("鼠标捕获");
        captureTab.BackColor = PageBackgroundColor;
        captureTab.UseVisualStyleBackColor = false;
        captureTab.Controls.Add(_split);
        TabPage macroTab = new("宏");
        macroTab.BackColor = PageBackgroundColor;
        macroTab.UseVisualStyleBackColor = false;
        macroTab.Controls.Add(_macroPage);
        TabPage luaTab = new("Lua");
        luaTab.BackColor = PageBackgroundColor;
        luaTab.UseVisualStyleBackColor = false;
        luaTab.Controls.Add(_luaPage);
        TabPage settingsTab = new("设置");
        settingsTab.BackColor = PageBackgroundColor;
        settingsTab.UseVisualStyleBackColor = false;
        settingsTab.Controls.Add(_settingsPage);
        _tabs.TabPages.AddRange([captureTab, macroTab, luaTab, settingsTab]);
        _tabs.DrawItem += (_, eventArgs) =>
        {
            bool selected = eventArgs.Index == _tabs.SelectedIndex;
            using Brush background = new SolidBrush(selected ? CardSurfaceColor : PageBackgroundColor);
            Color foregroundColor = selected ? AccentColor : SecondaryTextOnDeepSurface;
            eventArgs.Graphics.FillRectangle(background, eventArgs.Bounds);
            TextRenderer.DrawText(
                eventArgs.Graphics,
                _tabs.TabPages[eventArgs.Index].Text,
                Font,
                eventArgs.Bounds,
                foregroundColor,
                TextFormatFlags.HorizontalCenter | TextFormatFlags.VerticalCenter | TextFormatFlags.NoPadding);
            if (selected)
            {
                using Pen underline = new(AccentColor, 2);
                eventArgs.Graphics.DrawLine(
                    underline,
                    eventArgs.Bounds.Left + 12,
                    eventArgs.Bounds.Bottom - 2,
                    eventArgs.Bounds.Right - 12,
                    eventArgs.Bounds.Bottom - 2);
            }
        };
        _tabs.SelectedIndexChanged += (_, _) =>
        {
            if (_tabs.SelectedIndex == 3)
            {
                _settingsPage.ResetScrollPosition();
            }
            _tabs.Invalidate();
        };
        Controls.Add(_tabs);
        ApplySplitLayout();

        ContextMenuStrip trayMenu = new();
        trayMenu.Items.Add("显示主窗口", null, (_, _) => RestoreFromTray());
        trayMenu.Items.Add(new ToolStripSeparator());
        trayMenu.Items.Add("退出", null, (_, _) => ForceClose());
        _notifyIcon = new NotifyIcon
        {
            Icon = (Icon)applicationIcon.Clone(),
            Text = "ESP32-S3 HID Bridge",
            ContextMenuStrip = trayMenu,
            Visible = true,
        };
        _notifyIcon.DoubleClick += (_, _) => RestoreFromTray();

        _logFlushTimer = new System.Windows.Forms.Timer { Interval = 50 };
        _logFlushTimer.Tick += (_, _) =>
        {
            FlushPendingLogs();
            RefreshSerialEndpoints();
            _refreshingSmoothing = true;
            _udpSmoothingCheckBox.Checked = _input.UdpSmoothingEnabled;
            _udpSmoothingSlotsBox.SelectedIndex = _input.UdpSmoothingSlots / 5 - 1;
            _refreshingSmoothing = false;
        };
        _logFlushTimer.Start();

        _input.ForwardingChanged += InputOnForwardingChanged;
        _input.PhysicalRoutingChanged += InputOnPhysicalRoutingChanged;
        _input.ExitRequested += InputOnExitRequested;
        _captureSurface.LegacySingleBoardMode = _automation.Settings.LegacySingleBoardFirmwareCompatibility;
        _captureSurface.Forwarding = _input.PhysicalForwardingEnabled;
        UpdateHomeShortcutLabel();
        Resize += (_, _) =>
        {
            ApplySplitLayout();
            if (_enableCursorLock && _input.PhysicalForwardingEnabled)
            {
                ApplyCursorLock();
            }
            if (WindowState == FormWindowState.Minimized && _automation.Settings.MinimizeToTray)
            {
                Hide();
            }
        };
        ResizeEnd += (_, _) => SaveWindowSize();
        FormClosing += OnFormClosing;
    }

    private void RefreshSerialEndpoints()
    {
        if (_serialBridge is null)
        {
            return;
        }

        bool changed = false;
        if (_serialBridge.TryGetPcPortStatus(out SerialPortStatus? pc) && pc != _pcPortStatus)
        {
            _pcPortStatus = pc;
            changed = true;
        }
        if (_serialBridge.TryGetControlPortStatus(out SerialPortStatus? control) && control != _controlPortStatus)
        {
            _controlPortStatus = control;
            changed = true;
        }
        if (changed)
        {
            _endpointLabel.Text = FormatSerialEndpoints(_pcPortStatus, _controlPortStatus);
        }
    }

    internal static string FormatSerialEndpoints(SerialPortStatus? pc, SerialPortStatus? control)
    {
        static string Describe(SerialPortStatus? status) =>
            status is SerialPortStatus port ? $"{port.PortName} @ {port.BaudRate} baud" : "未连接";

        string controlRole = control?.LegacySingleBoard == true ? "单板" : "M";
        return $"P：{Describe(pc)}\r\n{controlRole}：{Describe(control)}";
    }

    internal TextBox LogTextBox => _logTextBox;
    internal ComboBox LogModeComboBox => _logModeComboBox;
    internal Button StatisticsButton => _statisticsButton;
    internal CheckBox UdpSmoothingCheckBox => _udpSmoothingCheckBox;
    internal CheckBox AlwaysOutputUdpCheckBox => _settingsPage.AlwaysOutputUdpCheckBox;
    internal Label SyncStatusLabel => _statusLabel;
    internal Label LanEndpointLabel => _lanEndpointLabel;
    internal Label EndpointLabel => _endpointLabel;
    internal TrackBar OutputSensitivityTrackBar => _outputSensitivityTrackBar;
    internal TextBox OutputSensitivityTextBox => _outputSensitivityTextBox;
    internal Label OutputSensitivityDescriptionLabel => _outputSensitivityDescriptionLabel;
    internal MouseCaptureSurface CaptureSurface => _captureSurface;
    internal SplitContainer MainSplit => _split;
    internal TabControl MainTabs => _tabs;
    internal MacroPageControl MacroPage => _macroPage;
    internal LuaPageControl LuaPage => _luaPage;
    internal SettingsPageControl SettingsPage => _settingsPage;
    internal NotifyIcon TrayIcon => _notifyIcon;
    internal void ForceCloseForChecks() => ForceClose();

    internal void AppendLog(string message)
    {
        string line = $"[{DateTime.Now:HH:mm:ss.fff}] {message}";
        if (!IsHandleCreated || IsDisposed)
        {
            lock (_pendingLogs)
            {
                _pendingLogs.Add(line);
            }
            return;
        }

        if (InvokeRequired)
        {
            lock (_pendingLogs)
            {
                _pendingLogs.Add(line);
            }
            return;
        }

        AppendLogToTextBox(line);
    }

    protected override void OnHandleCreated(EventArgs e)
    {
        base.OnHandleCreated(e);
        string[] pending;
        lock (_pendingLogs)
        {
            pending = _pendingLogs.ToArray();
            _pendingLogs.Clear();
        }
        AppendLogBatch(pending);
    }

    private void FlushPendingLogs()
    {
        if (IsDisposed || !IsHandleCreated)
        {
            return;
        }

        string[] pending;
        lock (_pendingLogs)
        {
            if (_pendingLogs.Count == 0)
            {
                return;
            }
            pending = _pendingLogs.ToArray();
            _pendingLogs.Clear();
        }
        AppendLogBatch(pending);
    }

    private void AppendLogToTextBox(string line) => AppendLogBatch([line]);

    private void AppendLogBatch(IReadOnlyList<string> lines)
    {
        LogTextBoxAppender.Append(_logTextBox, lines, MaxVisibleLogCharacters);
    }

    private void ApplySplitLayout()
    {
        int available = _split.ClientSize.Height - _split.SplitterWidth;
        if (available <= 0)
        {
            return;
        }

        _split.SplitterDistance = available / 2;
    }

    private void InputOnForwardingChanged(object? sender, bool enabled)
    {
        if (_closing || IsDisposed)
        {
            return;
        }
        if (InvokeRequired)
        {
            BeginInvoke((Action)(() => InputOnForwardingChanged(sender, enabled)));
            return;
        }

        bool physicalForwarding = _input.PhysicalForwardingEnabled;
        bool legacySingleBoard = _automation.Settings.LegacySingleBoardFirmwareCompatibility;
        _captureSurface.LegacySingleBoardMode = legacySingleBoard;
        _captureSurface.Forwarding = physicalForwarding;
        _udpSmoothingCheckBox.Enabled = !enabled;
        _udpSmoothingSlotsBox.Enabled = !enabled;
        _statusLabel.Text = enabled ? "同步已开启" : "同步已关闭";
        _statusLabel.ForeColor = enabled ? SuccessTextOnDeepSurface : SecondaryTextOnDeepSurface;
        Text = enabled ? "ESP32-S3 HID Bridge - 同步已开启" : "ESP32-S3 HID Bridge - 同步已关闭";
        UpdateHomeShortcutLabel();
        AppendLog(legacySingleBoard
            ? enabled
                ? $"旧版单板实体键鼠同步已开启，实体鼠标已锁定并由 EXE 转发；UDP 平滑={(_input.UdpSmoothingEnabled ? "开启" : "关闭")}，始终 UDP 输出={(_input.AlwaysOutputUdpEnabled ? "开启" : "关闭")}。"
                : $"旧版单板实体键鼠同步已关闭，本机输入已恢复；UDP 平滑可切换，始终 UDP 输出={(_input.AlwaysOutputUdpEnabled ? "开启" : "关闭")}。"
            : enabled
                ? "HOME 同步状态已开启；双板实体鼠标由 M→P 硬件直通，EXE 不重复转发也不锁定本机光标；本机键盘继续监听。"
                : "HOME 同步状态已关闭；双板实体鼠标由 M→P 硬件直通，EXE 不重复转发也不锁定本机光标；本机键盘继续监听。");

        if (physicalForwarding && _enableCursorLock)
        {
            ApplyCursorLock();
        }
        else
        {
            _cursorLock.Release();
        }
    }

    private void InputOnPhysicalRoutingChanged(object? sender, EventArgs eventArgs) =>
        InputOnForwardingChanged(sender, _input.ForwardingEnabled);

    private async void OnReadDeviceStatisticsClicked(object? sender, EventArgs e)
    {
        SerialBridge? serialBridge = _serialBridge;
        if (serialBridge is null || _statisticsReadActive)
        {
            return;
        }

        _statisticsReadActive = true;
        _statisticsButton.Enabled = false;
        try
        {
            AppendLog("正在通过当前已打开的主串口和对端镜像串口读取板端统计快照；键鼠输入保持运行。");
            DeviceStatisticsQueryResult result = await serialBridge.ReadDeviceStatisticsAsync(
                TimeSpan.FromSeconds(4)).ConfigureAwait(true);
            string formatted = DeviceStatisticsFormatter.Format(result);
            AppendLog($"已读取 {result.Boards.Count} 块板的统计快照。");
            ShowDeviceStatistics(formatted);
        }
        catch (Exception exception) when (
            exception is IOException or InvalidOperationException or TimeoutException or
                InvalidDataException or OperationCanceledException or ObjectDisposedException)
        {
            AppendLog($"读取设备统计失败：{exception.Message}");
            if (!_closing && !IsDisposed)
            {
                MessageBox.Show(this, exception.Message, "读取设备统计失败", MessageBoxButtons.OK, MessageBoxIcon.Warning);
            }
        }
        finally
        {
            _statisticsReadActive = false;
            if (!IsDisposed && !_closing)
            {
                _statisticsButton.Enabled = true;
            }
        }
    }

    private void ShowDeviceStatistics(string text)
    {
        if (_closing || IsDisposed)
        {
            return;
        }
        using Form viewer = new()
        {
            Text = "设备内存统计快照",
            StartPosition = FormStartPosition.CenterParent,
            Size = new Size(980, 720),
            MinimumSize = new Size(700, 480),
        };
        TextBox content = new()
        {
            Dock = DockStyle.Fill,
            Multiline = true,
            ReadOnly = true,
            ScrollBars = ScrollBars.Both,
            WordWrap = false,
            Font = new Font("Cascadia Mono", 9, FontStyle.Regular),
            Text = text,
        };
        viewer.Controls.Add(content);
        viewer.ShowDialog(this);
    }

    private void InputOnExitRequested(object? sender, EventArgs e)
    {
        if (_closing || IsDisposed)
        {
            return;
        }
        if (InvokeRequired)
        {
            BeginInvoke((Action)(() => InputOnExitRequested(sender, e)));
            return;
        }
        ForceClose();
    }

    private void OnFormClosing(object? sender, FormClosingEventArgs eventArgs)
    {
        if (_firmwareUpdateApi?.FlashInProgress == true &&
            eventArgs.CloseReason is CloseReason.UserClosing or CloseReason.ApplicationExitCall)
        {
            eventArgs.Cancel = true;
            _forceClose = false;
            MessageBox.Show(
                this,
                "固件正在刷写，完成前不能退出控制软件。请通过状态接口确认任务结束。",
                "固件刷写进行中",
                MessageBoxButtons.OK,
                MessageBoxIcon.Warning);
            return;
        }
        if (!_forceClose && eventArgs.CloseReason == CloseReason.UserClosing && _automation.Settings.CloseToTray)
        {
            SaveWindowSize();
            eventArgs.Cancel = true;
            Hide();
            return;
        }

        try
        {
            SaveWindowSize();
        }
        catch (Exception exception)
        {
            Console.Error.WriteLine($"退出时保存窗口尺寸失败，将继续关闭：{exception.Message}");
        }
        _closing = true;
        _notifyIcon.Visible = false;
        _logFlushTimer.Stop();
        FlushPendingLogs();
        _cursorLock.Release();
        foreach (Form ownedForm in OwnedForms.ToArray())
        {
            try
            {
                ownedForm.Close();
                if (!ownedForm.IsDisposed)
                {
                    ownedForm.Dispose();
                }
            }
            catch (Exception exception)
            {
                Console.Error.WriteLine($"退出时关闭附属窗口失败，将继续关闭主窗口：{exception.Message}");
                ownedForm.Dispose();
            }
        }
        try
        {
            _input.Stop();
        }
        catch (Exception exception)
        {
            Console.Error.WriteLine($"退出时停止输入捕获失败，将继续关闭主窗口：{exception.Message}");
        }
    }

    protected override void OnFormClosed(FormClosedEventArgs e)
    {
        _notifyIcon.Visible = false;
        base.OnFormClosed(e);
        Application.ExitThread();
    }

    private void SaveWindowSize()
    {
        if (IsDisposed || _closing)
        {
            return;
        }

        int nonClientWidth = Math.Max(0, Width - ClientSize.Width);
        int nonClientHeight = Math.Max(0, Height - ClientSize.Height);
        int width;
        int height;
        if (WindowState == FormWindowState.Normal)
        {
            width = ClientSize.Width;
            height = ClientSize.Height;
        }
        else
        {
            width = RestoreBounds.Width - nonClientWidth;
            height = RestoreBounds.Height - nonClientHeight;
        }

        if (width <= 0 || height <= 0)
        {
            return;
        }
        _automation.Settings.WindowWidth = Math.Max(MinimumSize.Width, width);
        _automation.Settings.WindowHeight = Math.Max(MinimumSize.Height, height);
        _automation.SaveSettings();
    }

    private void RestoreFromTray()
    {
        Show();
        WindowState = FormWindowState.Normal;
        Activate();
        BringToFront();
    }

    private void ForceClose()
    {
        _forceClose = true;
        Close();
    }

    protected override void Dispose(bool disposing)
    {
        if (disposing)
        {
            _notifyIcon.Dispose();
        }
        base.Dispose(disposing);
    }

    private static Icon LoadApplicationIcon()
    {
        try
        {
            return Icon.ExtractAssociatedIcon(Application.ExecutablePath) ?? SystemIcons.Application;
        }
        catch
        {
            return SystemIcons.Application;
        }
    }

    private void CommitOutputSensitivityText()
    {
        if (!MouseOutputSensitivity.TryParse(_outputSensitivityTextBox.Text, out double value))
        {
            _outputSensitivityTextBox.Text = MouseOutputSensitivity.Format(_automation.Settings.OutputSensitivity);
            return;
        }

        ApplyOutputSensitivity(value, persist: true);
    }

    private void ApplyOutputSensitivity(double value, bool persist)
    {
        if (_closing || _updatingOutputSensitivity)
        {
            return;
        }

        double normalized = MouseOutputSensitivity.Clamp(value);
        _automation.Settings.OutputSensitivity = normalized;
        _input.ConfigureOutputSensitivity(normalized);
        _updatingOutputSensitivity = true;
        try
        {
            _outputSensitivityTrackBar.Value = MouseOutputSensitivity.ToTrackBarValue(normalized);
            _outputSensitivityTextBox.Text = MouseOutputSensitivity.Format(normalized);
        }
        finally
        {
            _updatingOutputSensitivity = false;
        }

        if (persist)
        {
            PersistOutputSensitivity();
        }
    }

    private void PersistOutputSensitivity()
    {
        if (_closing)
        {
            return;
        }

        try
        {
            _automation.SaveSettings();
        }
        catch (Exception exception)
        {
            AppendLog($"输出灵敏度保存失败：{exception.Message}");
        }
    }

    private void ApplyCursorLock()
    {
        if (!_enableCursorLock)
        {
            return;
        }

        Rectangle screenBounds = _captureSurface.RectangleToScreen(_captureSurface.ClientRectangle);
        Point center = new(screenBounds.Left + screenBounds.Width / 2, screenBounds.Top + screenBounds.Height / 2);
        try
        {
            _cursorLock.LockAt(center);
        }
        catch (Exception exception)
        {
            AppendLog($"鼠标锁定失败：{exception.Message}");
            _input.DisableForwarding();
        }
    }

    private void UpdateHomeShortcutLabel()
    {
        _homeShortcutLabel.Text = _automation.Settings.LegacySingleBoardFirmwareCompatibility
            ? "HOME：开启 / 关闭旧版实体键鼠转发    END：结束程序"
            : "HOME：切换 Host 状态（双板实体鼠标由 M→P 直通）    END：结束程序";
    }
}
