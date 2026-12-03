using System;
using System.Globalization;
using System.Linq;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;

namespace PicoIndexBridgeGui;

internal enum LinkMode { Loading, Offline, ApiUnavailable, HeadsetOffline, Idle, Handoff, Active }

internal sealed record VisualStatus(LinkMode Mode, string Label, string ShortLabel, string Description, uint Color)
{
    public static VisualStatus From(BridgeStatus? state, bool processRunning, bool starting)
    {
        if (starting)
            return new(LinkMode.Loading,
                L10n.T("正在连接", "Connecting"),
                L10n.T("连接中", "Connecting"),
                L10n.T("正在等待本机守护进程的状态接口。", "Waiting for the local daemon status API."),
                Palette.Loading);
        if (state is null)
            return processRunning
                ? new(LinkMode.ApiUnavailable,
                    L10n.T("状态暂不可用", "Status Unavailable"),
                    L10n.T("接口未就绪", "API Pending"),
                    L10n.T("守护进程正在运行，但状态接口暂未响应。", "Daemon is running, waiting for status API response."),
                    Palette.Warning)
                : new(LinkMode.Offline,
                    L10n.T("守护进程未运行", "Daemon Stopped"),
                    L10n.T("守护进程离线", "Offline"),
                    L10n.T("启动守护进程后，这里会显示设备与追踪状态。", "Start the daemon to view device and tracking status."),
                    Palette.Offline);
        if (state.VirtualActive == true)
            return new(LinkMode.Active,
                L10n.T("原生接管中", "Active"),
                L10n.T("活跃", "Active"),
                L10n.T("指虎输入正在通过 Bridge 发送至 PICO。", "Knuckles input is streaming to PICO via Bridge."),
                Palette.Active);
        if (state.SteamVr == true)
            return new(LinkMode.Handoff,
                L10n.T("SteamVR 交接中", "SteamVR Handoff"),
                "SteamVR",
                L10n.T("控制器已交给 SteamVR，Bridge 保持待命。", "Controllers handed off to SteamVR; Bridge standing by."),
                Palette.Handoff);
        if (state.HmdReachable == false)
            return new(LinkMode.HeadsetOffline,
                L10n.T("头显失联", "Headset Offline"),
                L10n.T("头显失联", "HMD Offline"),
                L10n.T("守护进程在线，正在等待 PICO 重新连接。", "Daemon is online, waiting for PICO headset to reconnect."),
                Palette.Warning);
        if (state.Align.MountValid == false)
            return new(LinkMode.Idle,
                L10n.T("待标定", "Uncalibrated"),
                L10n.T("待标定", "Uncalibrated"),
                state.Align.SpaceCalUncalibrated == true
                    ? L10n.T("检测到 SpaceCalibrator 配置，但尚未保存头戴相对标定；请关闭 Lock relative transform 并运行连续标定直至完成，退出 SteamVR 后会自动同步，当前仍可直接进 SteamVR。",
                             "SpaceCalibrator profile found without a saved relative mount; run Continuous Calibration with 'Lock relative transform' OFF until converged, then exit SteamVR (or reload). SteamVR still works.")
                    : (state.Align.MountSource is null && state.Align.SpaceCalUncalibrated is null
                        ? L10n.T("未检测到头戴 Tracker 标定，原生桌面暂无法锁定；仍可直接进 SteamVR。",
                                 "No head-tracker mount calibration found; PICO native tracking waits for calibration, SteamVR still works.")
                        : L10n.T("未检测到头戴 Tracker 标定（SpaceSync / SpaceCalibrator），原生桌面暂无法锁定；仍可直接进 SteamVR。",
                                 "No head-tracker mount calibration (SpaceSync / SpaceCalibrator) found; PICO native tracking waits for calibration, SteamVR still works.")),
                Palette.Warning);
        return new(LinkMode.Idle,
            L10n.T("待机在线", "Idle"),
            L10n.T("待机", "Idle"),
            L10n.T("守护进程在线，正在等待可用追踪。", "Daemon is online, waiting for active tracking."),
            Palette.Idle);
    }

    public SolidColorBrush Brush() => Palette.Brush(Color);

    public string Tooltip(BridgeStatus? state)
    {
        var left = state?.Devices.FirstOrDefault(d => TextFormat.RoleKey(d.Role) == "left")?.Battery;
        var right = state?.Devices.FirstOrDefault(d => TextFormat.RoleKey(d.Role) == "right")?.Battery;
        var rate = Mode == LinkMode.Active && state?.TxHz is { } hz ? $" {hz:0.#}Hz" : "";
        var batteries = left is null && right is null
            ? ""
            : L10n.T($" | 左 {TextFormat.Percent(left)} 右 {TextFormat.Percent(right)}",
                     $" | L {TextFormat.Percent(left)} R {TextFormat.Percent(right)}");
        return $"PicoIndexBridge · {ShortLabel}{rate}{batteries}";
    }
}

internal static class Palette
{
    // Restrained warm semantic tones from the shared Claude-style panels; Idle stays a dusty blue so every
    // state remains distinguishable on the 16 px tray lamp.
    public const uint Active = 0x6FA07A, Handoff = 0xA98BC6, Idle = 0x8DA5BA,
        Loading = 0xD6CFC3, Warning = 0xD9A05B, Offline = 0xD96B5B, Muted = 0x8A8378;

    public static SolidColorBrush Brush(uint rgb)
    {
        var brush = new SolidColorBrush(Color.FromRgb((byte)(rgb >> 16), (byte)(rgb >> 8), (byte)rgb));
        brush.Freeze();
        return brush;
    }

    public static SolidColorBrush Tint(uint rgb, byte alpha)
    {
        var brush = new SolidColorBrush(Color.FromArgb(alpha, (byte)(rgb >> 16), (byte)(rgb >> 8), (byte)rgb));
        brush.Freeze();
        return brush;
    }

    public static readonly SolidColorBrush Good = Brush(Active);
    public static readonly SolidColorBrush Warn = Brush(Warning);
    public static readonly SolidColorBrush Neutral = Brush(Muted);
}

internal static class TextFormat
{
    public const string Unknown = "—";
    public static string Number(double? n, string format, string suffix = "") =>
        n is { } value ? value.ToString(format, CultureInfo.CurrentCulture) + suffix : Unknown;
    public static string Seconds(double? n) => Number(n, "0.#", L10n.T(" 秒", " s"));
    public static string Percent(int? n) => n is { } value ? $"{value}%" : Unknown;
    public static string Flag(bool? value, string yes, string no) => value switch { true => yes, false => no, _ => Unknown };
    public static string Uptime(double? seconds)
    {
        if (seconds is not >= 0 or >= 3.16e10) return Unknown;
        var span = TimeSpan.FromSeconds(seconds.Value);
        return span.TotalDays >= 1
            ? L10n.T($"{span.Days} 天 {span.Hours:00}:{span.Minutes:00}:{span.Seconds:00}",
                     $"{span.Days}d {span.Hours:00}:{span.Minutes:00}:{span.Seconds:00}")
            : $"{span.Hours:00}:{span.Minutes:00}:{span.Seconds:00}";
    }

    public static string RoleKey(string? role) => role?.Trim().ToLowerInvariant().Replace('-', '_').Replace(' ', '_') switch
    {
        "head" or "head_tracker" or "headset_tracker" or "hmd" or "hmd_tracker" or "头戴_tracker" or "头戴tracker" => "head",
        "left" or "l" or "left_controller" or "controller_left" or "left_knuckles" or "knuckles_left" or "index_left" or "左指虎" => "left",
        "right" or "r" or "right_controller" or "controller_right" or "right_knuckles" or "knuckles_right" or "index_right" or "右指虎" => "right",
        "body" or "body_tracker" or "body_trackers" or "tracker" or "身体_tracker" or "身体tracker" => "body",
        _ => ""
    };

    public static string Role(string? role) => RoleKey(role) switch
    {
        "head" => L10n.T("头戴 Tracker", "Head Tracker"),
        "left" => L10n.T("左指虎", "Left Knuckles"),
        "right" => L10n.T("右指虎", "Right Knuckles"),
        "body" => L10n.T("身体 Tracker", "Body Tracker"),
        _ => role ?? L10n.T("未分类设备", "Other Device")
    };

    public static string Hands(int? mask) => mask switch
    {
        0 => L10n.T("无", "None"),
        1 => L10n.T("左手", "Left"),
        2 => L10n.T("右手", "Right"),
        3 => L10n.T("双手", "Both"),
        null => Unknown,
        _ => $"0x{mask:X}"
    };

    public static string Pair(string? pair) => pair?.ToLowerInvariant() switch
    {
        "interp" or "interpolate" or "interpolated" => L10n.T("插值", "Interpolated"),
        "nearest" => L10n.T("最近帧", "Nearest"),
        "coast" => L10n.T("惯性延续", "Coasting"),
        "none" => L10n.T("未配对", "None"),
        _ => pair ?? Unknown
    };

    public static string Focus(string? focus) => focus?.ToLowerInvariant() switch
    {
        "system_ui" => L10n.T("系统界面", "System UI"),
        "app" => L10n.T("应用内", "In App"),
        "unknown" => L10n.T("未知", "Unknown"),
        _ => focus ?? Unknown
    };

    public static string Takeover(string? mode) => mode switch
    {
        "Idle" => L10n.T("待命 (Idle)", "Idle"),
        "ClientMenu" => L10n.T("串流菜单 / 桌面", "Client Menu / Desktop"),
        "PicoMenu" => L10n.T("PICO 系统菜单", "PICO System UI"),
        "MenuPulse" => L10n.T("菜单按键脉冲", "Menu Pulse"),
        "HomeHold" => L10n.T("Home / 归中", "Home / Recenter"),
        "OverlayPulse" => L10n.T("性能浮窗脉冲", "Overlay Pulse"),
        _ => mode ?? Unknown
    };

    public static string ObserverSummary(BridgeStatus? status)
    {
        if (status is null) return Unknown;
        if (status.SteamVr != true) return L10n.T("SteamVR 未运行", "SteamVR Stopped");
        var obs = status.ObserverActive == true
            ? L10n.T("观察驱动在线", "Observer Online")
            : (status.OpenVrActive == true
                ? L10n.T("仅 OpenVR 回退", "OpenVR Fallback")
                : L10n.T("观察驱动未连接", "Observer Offline"));
        return $"{obs} · {Takeover(status.SteamVrTakeover)}";
    }

    public static string FocusAndHandSummary(BridgeStatus? status)
    {
        if (status is null) return Unknown;
        var sup = Flag(status.HandSuppressed, L10n.T("手追压制中", "Hands Suppressed"), L10n.T("手追未压制", "Hands Active"));
        return $"{Focus(status.FocusState)} · {sup}";
    }

    public static string PowerReason(string? reason) => reason?.ToLowerInvariant() switch
    {
        "pico_active" => L10n.T("PICO 原生使用中", "PICO native active"),
        "steamvr_handoff" => L10n.T("SteamVR 接管中", "SteamVR handoff"),
        "sustained_no_pose" or "no-pose" => L10n.T("头显持续无位姿", "Headset no-pose"),
        "prewear_input" => L10n.T("佩戴前设备唤醒", "Pre-wear device wake"),
        "hand_tracking" => L10n.T("已切回裸手追踪", "Switched to hand tracking"),
        "physical_pico" => L10n.T("原装手柄接管", "Physical PICO controllers"),
        "controller_idle" => L10n.T("指虎空闲超时", "Knuckles idle"),
        "controllers_offline" => L10n.T("指虎已离线", "Knuckles offline"),
        "headset_offline" => L10n.T("头显离线", "Headset offline"),
        "manual_sleep" or "manual_bs_sleep" => L10n.T("手动休眠（含设备关机）", "Manual sleep (devices off)"),
        "manual_wake" => L10n.T("手动唤醒", "Manual wake"),
        "external_ble_sleep" => L10n.T("检测到外部休眠", "External BLE sleep"),
        "external_ble_wake" => L10n.T("检测到外部唤醒", "External BLE wake"),
        "external_optical_wake" => L10n.T("检测到基站光扫频", "Optical base-station wake"),
        "no_optical_tracking" => L10n.T("无光学追踪，重试唤醒", "No optical tracking (retry wake)"),
        _ => reason ?? Unknown
    };

    public static string MountSourceLabel(string? source) => source?.ToLowerInvariant() switch
    {
        "spacesync" => "SpaceSync",
        "spacecalibrator" => "SpaceCalibrator",
        "manual" => L10n.T("手动", "Manual"),
        _ => ""
    };

    public static string MountSummary(Alignment? align)
    {
        string state;
        if (align?.MountValid == true)
        {
            var src = MountSourceLabel(align.MountSource);
            state = string.IsNullOrEmpty(src)
                ? L10n.T("已标定", "Calibrated")
                : L10n.T($"已标定（{src}）", $"Calibrated ({src})");
        }
        else if (align?.MountValid == false)
        {
            state = align.SpaceCalUncalibrated == true
                ? L10n.T("未标定（SpaceCalibrator 缺相对标定）", "Uncalibrated (SpaceCalibrator missing relative mount)")
                : L10n.T("未标定", "Uncalibrated");
        }
        else
        {
            state = Unknown;
        }
        return $"{state} · {L10n.T($"尺度 {Number(align?.HmdScale, "0.0000")}", $"Scale {Number(align?.HmdScale, "0.0000")}")}";
    }

    public static string Power(PowerState? power)
    {
        if (power is null) return Unknown;
        return (power.StateCode, power.State?.ToLowerInvariant().Replace("-", "_")) switch
        {
            (2, _) or (_, "grace" or "grace_countdown" or "gracecountdown" or "sleep_pending") =>
                power.SleepRemaining is { } t
                    ? L10n.T($"休眠倒计时 · {Seconds(t)}", $"Sleep Countdown · {Seconds(t)}")
                    : L10n.T("休眠倒计时", "Sleep Countdown"),
            (1, _) or (_, "awake" or "wake") => L10n.T("已唤醒", "Awake"),
            (0, _) or (_, "asleep" or "unknown_asleep" or "unknownasleep" or "sleep") => L10n.T("休眠 / 未唤醒", "Asleep / Standby"),
            _ when power.SleepRemaining is > 0 => L10n.T($"休眠倒计时 · {Seconds(power.SleepRemaining)}", $"Sleep Countdown · {Seconds(power.SleepRemaining)}"),
            _ => power.State ?? Unknown
        };
    }
}

// Cards share a row at desktop widths, and stack at a compact window width.
public sealed class AdaptiveCards : Panel
{
    private const double Gap = 16;
    private const double TwoColumnWidth = 770;
    private int Columns(double width) => width >= TwoColumnWidth ? 2 : 1;

    protected override Size MeasureOverride(Size available)
    {
        double width = double.IsFinite(available.Width) ? available.Width : TwoColumnWidth;
        int columns = Columns(width);
        double cell = Math.Max(0, (width - Gap * (columns - 1)) / columns);
        double height = 0;
        for (int start = 0; start < InternalChildren.Count; start += columns)
        {
            double row = 0;
            for (int i = start; i < Math.Min(start + columns, InternalChildren.Count); ++i)
            {
                InternalChildren[i].Measure(new Size(cell, double.PositiveInfinity));
                row = Math.Max(row, InternalChildren[i].DesiredSize.Height);
            }
            height += row + (start == 0 ? 0 : Gap);
        }
        return new Size(width, height);
    }

    protected override Size ArrangeOverride(Size final)
    {
        int columns = Columns(final.Width);
        double cell = Math.Max(0, (final.Width - Gap * (columns - 1)) / columns);
        double y = 0;
        for (int start = 0; start < InternalChildren.Count; start += columns)
        {
            int end = Math.Min(start + columns, InternalChildren.Count);
            double row = 0;
            for (int i = start; i < end; ++i) row = Math.Max(row, InternalChildren[i].DesiredSize.Height);
            for (int i = start; i < end; ++i)
                InternalChildren[i].Arrange(new Rect((i - start) * (cell + Gap), y, cell, row));
            y += row + Gap;
        }
        return final;
    }
}
