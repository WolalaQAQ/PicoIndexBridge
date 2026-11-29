using System;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.IO;
using System.Runtime.InteropServices;
using System.Windows.Interop;
using System.Windows.Threading;
using Microsoft.Win32.SafeHandles;

namespace PicoIndexBridgeGui;

internal readonly record struct TrayMenuItem(string Text, Action? Invoke, bool Enabled = true, bool Checked = false);

internal sealed class TrayIcon : IDisposable
{
    internal const string WindowName = "PicoIndexBridge.Tray";
    internal const uint IconId = 1;
    private const uint Add = 0, Modify = 1, Delete = 2, SetVersion = 4;
    private const uint AppearanceFlags = 0x01 | 0x02 | 0x04 | 0x80; // MESSAGE, ICON, TIP, SHOWTIP
    private const int Callback = 0x8001, WmClose = 0x0010, WmContextMenu = 0x007B;
    private const int LeftUp = 0x0202, LeftDouble = 0x0203, RightUp = 0x0205, Select = 0x0400, KeySelect = 0x0401;
    private readonly HwndSource window;
    private readonly DispatcherTimer retry;
    private readonly uint taskbarCreated;
    private readonly Action toggle;
    private readonly Action hide;
    private readonly Func<TrayMenuItem[]> getMenu;
    private OwnedIcon? currentIcon;
    private uint color;
    private uint appliedColor;
    private string tooltip = "";
    private string appliedTip = "";
    private bool started, registered, mayExist, version4, menuOpen, disposed;
    private long lastToggle = -10000;

    internal IntPtr Handle => window.Handle;

    public TrayIcon(Action toggle, Action hide, Func<TrayMenuItem[]> getMenu)
    {
        this.toggle = toggle;
        this.hide = hide;
        this.getMenu = getMenu;
        taskbarCreated = RegisterWindowMessage("TaskbarCreated");
        // A hidden top-level HWND, not HWND_MESSAGE: Explorer broadcasts TaskbarCreated.
        window = new HwndSource(new HwndSourceParameters(WindowName) { WindowStyle = 0, Width = 1, Height = 1 });
        window.AddHook(HandleMessage);
        retry = new DispatcherTimer(DispatcherPriority.Background, window.Dispatcher) { Interval = TimeSpan.FromSeconds(2) };
        retry.Tick += (_, _) => Apply();
    }

    public void Start()
    {
        if (disposed || started) return;
        started = true;
        Apply();
    }

    public void Appearance(uint rgb, string tip)
    {
        color = rgb;
        tooltip = tip.Length > 127 ? tip[..127] : tip;
        if (started && !retry.IsEnabled) Apply();
    }

    public void Notify(string text)
    {
        if (!registered || disposed) return;
        var packet = Packet(0x10); // NIF_INFO
        packet.InfoTitle = "PicoIndexBridge";
        packet.Info = text.Length > 255 ? text[..255] : text;
        packet.InfoFlags = 1; // NIIF_INFO
        if (!Send(Modify, ref packet, "NIM_MODIFY balloon", logSuccess: false))
        {
            registered = false;
            retry.Start();
        }
    }

    private void Apply()
    {
        if (disposed || !started) return;
        bool newColor = currentIcon is null || color != appliedColor;
        if (registered && !newColor && tooltip == appliedTip)
        {
            retry.Stop();
            return;
        }
        var replacement = newColor ? Draw(color) : null;
        try
        {
            var packet = Packet(AppearanceFlags);
            packet.Icon = (replacement ?? currentIcon!).DangerousGetHandle();
            packet.Tooltip = tooltip;
            if (registered)
            {
                if (!Send(Modify, ref packet, "NIM_MODIFY", logSuccess: newColor))
                {
                    // Keep the old HICON until Explorer accepts its replacement.
                    registered = false;
                    retry.Start();
                    return;
                }
            }
            else
            {
                if (!Send(Add, ref packet, "NIM_ADD"))
                {
                    retry.Start();
                    return;
                }
                mayExist = registered = true;
                var settings = Packet(0);
                settings.Version = 4; // NOTIFYICON_VERSION_4
                version4 = Send(SetVersion, ref settings, "NIM_SETVERSION");
            }
            if (replacement is not null)
            {
                currentIcon?.Dispose();
                currentIcon = replacement;
                replacement = null;
            }
            appliedColor = color;
            appliedTip = tooltip;
            retry.Stop();
        }
        finally { replacement?.Dispose(); }
    }

    private NotificationData Packet(uint flags) => new()
    {
        Size = (uint)Marshal.SizeOf<NotificationData>(),
        Hwnd = window.Handle,
        Id = IconId,
        Flags = flags,
        CallbackMessage = Callback
    };

    private static bool Send(uint message, ref NotificationData packet, string name, bool logSuccess = true)
    {
        bool ok = Shell_NotifyIcon(message, ref packet);
        int code = Marshal.GetLastPInvokeError();
        // Shell_NotifyIcon does not promise an extended error; 0 on false is logged as-is.
        if (logSuccess || !ok)
            TrayLog.Write($"{name}={(ok ? "true" : "false")} last_error={code} (0x{(uint)code:X8}) hwnd=0x{packet.Hwnd:X} id={packet.Id}");
        return ok;
    }

    private IntPtr HandleMessage(IntPtr hwnd, int message, IntPtr wparam, IntPtr lparam, ref bool handled)
    {
        if (disposed) return 0;
        if (taskbarCreated != 0 && (uint)message == taskbarCreated)
        {
            registered = mayExist = version4 = false;
            TrayLog.Write("TaskbarCreated: re-registering");
            Apply();
        }
        else if (message == WmClose)
        {
            handled = true;
            hide();
        }
        else if (message == Callback)
        {
            int data = unchecked((int)lparam.ToInt64());
            if (version4 && (uint)(data >> 16 & 0xffff) != IconId) return 0;
            handled = true;
            switch (data & 0xffff)
            {
                case LeftUp:
                case LeftDouble:
                case Select:
                case KeySelect:
                    long now = Environment.TickCount64;
                    if (now - lastToggle > GetDoubleClickTime())
                    {
                        lastToggle = now;
                        window.Dispatcher.InvokeAsync(toggle);
                    }
                    break;
                case WmContextMenu:
                case RightUp when !version4:
                    window.Dispatcher.InvokeAsync(ShowMenu);
                    break;
            }
        }
        return 0;
    }

    private void ShowMenu()
    {
        if (disposed || menuOpen || !GetCursorPos(out var cursor)) return;
        IntPtr menu = CreatePopupMenu();
        if (menu == 0) return;
        menuOpen = true;
        try
        {
            var items = getMenu();
            for (int i = 0; i < items.Length; ++i)
            {
                var item = items[i];
                if (item.Invoke is null) AppendMenu(menu, 0x0800, 0, null); // MF_SEPARATOR
                else
                {
                    uint flags = (item.Enabled ? 0u : 0x0003u) | (item.Checked ? 0x0008u : 0u);
                    AppendMenu(menu, flags, (nuint)(i + 1), item.Text);
                }
            }
            SetForegroundWindow(window.Handle);
            uint selected = TrackPopupMenuEx(menu, 0x0100 | 0x0080 | 2, cursor.X, cursor.Y, window.Handle, 0);
            PostMessage(window.Handle, 0, 0, 0); // Let Windows dismiss the menu after a foreground change.
            if (selected > 0 && selected <= items.Length && items[(int)selected - 1] is { Enabled: true, Invoke: { } action })
                window.Dispatcher.InvokeAsync(action);
        }
        finally
        {
            DestroyMenu(menu);
            menuOpen = false;
        }
    }

    public void Dispose()
    {
        if (disposed) return;
        disposed = true;
        retry.Stop();
        if (mayExist && Handle != 0)
        {
            var packet = Packet(0);
            if (!Send(Delete, ref packet, "NIM_DELETE"))
                Send(Delete, ref packet, "NIM_DELETE retry");
        }
        window.Dispose();
        currentIcon?.Dispose();
    }

    internal static OwnedIcon Draw(uint color)
    {
        using var bitmap = Render(color, Math.Max(32, GetSystemMetrics(49))); // SM_CXSMICON
        return new OwnedIcon(bitmap.GetHicon());
    }

    internal static Bitmap Render(uint color, int size)
    {
        var bitmap = new Bitmap(size, size, PixelFormat.Format32bppArgb);
        using var canvas = Graphics.FromImage(bitmap);
        canvas.SmoothingMode = SmoothingMode.AntiAlias;
        canvas.ScaleTransform(size / 32f, size / 32f);
        using var disk = new SolidBrush(Color.FromArgb(0x12, 0x18, 0x22));
        using var lamp = new SolidBrush(Color.FromArgb(unchecked((int)(0xFF000000 | color))));
        using var edge = new Pen(lamp.Color, 2.2f);
        using var body = new SolidBrush(Color.FromArgb(0xEC, 0xF4, 0xFC));
        using var handle = new Pen(Color.FromArgb(0xD8, 0xE6, 0xF4), 3.2f)
            { StartCap = LineCap.Round, EndCap = LineCap.Round };
        using var bow = new Pen(Color.FromArgb(0xF0, 0xF7, 0xFF), 2.1f)
            { StartCap = LineCap.Round, EndCap = LineCap.Round, LineJoin = LineJoin.Round };
        canvas.FillEllipse(disk, 1.5f, 1.5f, 28, 28);
        canvas.DrawEllipse(edge, 1.5f, 1.5f, 28, 28);
        // Valve Index Left Knuckles silhouette: sweeping tracking bow on the left,
        // angled grip & top faceplate on the right, unobstructed by the bottom-right status lamp.
        canvas.DrawLine(handle, 19.6f, 10.6f, 16.2f, 23.8f);
        canvas.FillEllipse(body, 16.6f, 6.2f, 6.8f, 5.2f);
        using var arcPath = new GraphicsPath();
        arcPath.AddBezier(18.0f, 5.6f, 6.4f, 6.8f, 4.8f, 19.2f, 15.8f, 24.4f);
        canvas.DrawPath(bow, arcPath);
        canvas.FillEllipse(disk, 16.0f, 16.0f, 15, 15);
        canvas.FillEllipse(lamp, 18.0f, 18.0f, 11, 11);
        return bitmap;
    }

    internal sealed class OwnedIcon : SafeHandleZeroOrMinusOneIsInvalid
    {
        public OwnedIcon(IntPtr hicon) : base(true) => SetHandle(hicon);
        protected override bool ReleaseHandle() => DestroyIcon(handle);
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    internal struct NotificationData
    {
        public uint Size;
        public IntPtr Hwnd;
        public uint Id, Flags, CallbackMessage;
        public IntPtr Icon;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string? Tooltip;
        public uint State, StateMask;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string? Info;
        public uint Version;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)] public string? InfoTitle;
        public uint InfoFlags;
        public Guid ItemGuid;
        public IntPtr BalloonIcon;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct CursorPoint { public int X, Y; }

    [DllImport("shell32.dll", EntryPoint = "Shell_NotifyIconW", SetLastError = true)]
    private static extern bool Shell_NotifyIcon(uint message, ref NotificationData data);
    [DllImport("user32.dll", EntryPoint = "RegisterWindowMessageW", CharSet = CharSet.Unicode)]
    private static extern uint RegisterWindowMessage(string message);
    [DllImport("user32.dll")] private static extern bool DestroyIcon(IntPtr icon);
    [DllImport("user32.dll")] private static extern int GetSystemMetrics(int index);
    [DllImport("user32.dll")] private static extern uint GetDoubleClickTime();
    [DllImport("user32.dll")] private static extern bool GetCursorPos(out CursorPoint point);
    [DllImport("user32.dll")] private static extern bool SetForegroundWindow(IntPtr hwnd);
    [DllImport("user32.dll", EntryPoint = "PostMessageW")] private static extern bool PostMessage(IntPtr hwnd, int message, IntPtr wparam, IntPtr lparam);
    [DllImport("user32.dll")] private static extern IntPtr CreatePopupMenu();
    [DllImport("user32.dll", EntryPoint = "AppendMenuW", CharSet = CharSet.Unicode)]
    private static extern bool AppendMenu(IntPtr menu, uint flags, nuint id, string? text);
    [DllImport("user32.dll")] private static extern uint TrackPopupMenuEx(IntPtr menu, uint flags, int x, int y, IntPtr owner, IntPtr parameters);
    [DllImport("user32.dll")] private static extern bool DestroyMenu(IntPtr menu);
}

internal static class TrayLog
{
    internal static readonly string LogDirectory = Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "PicoIndexBridge", "logs");

    public static void Write(string text)
    {
        try
        {
            Directory.CreateDirectory(LogDirectory);
            var path = Path.Combine(LogDirectory, "pib_gui.log");
            var info = new FileInfo(path);
            if (info.Exists && info.Length >= 256 * 1024)
                File.Move(path, path + ".previous", overwrite: true);
            File.AppendAllText(path, $"{DateTimeOffset.Now:O} gui_pid={Environment.ProcessId} {text}{Environment.NewLine}");
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { }
    }
}
