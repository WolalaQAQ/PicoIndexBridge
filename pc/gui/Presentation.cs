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
            return new(LinkMode.Loading, "正在连接", "连接中", "正在等待本机守护进程的状态接口。", Palette.Loading);
        if (state is null)
            return processRunning
                ? new(LinkMode.ApiUnavailable, "状态暂不可用", "接口未就绪",
                    "守护进程正在运行，但状态接口暂未响应。", Palette.Warning)
                : new(LinkMode.Offline, "守护进程未运行", "守护进程离线",
                    "启动守护进程后，这里会显示设备与追踪状态。", Palette.Offline);
        if (state.VirtualActive == true)
            return new(LinkMode.Active, "原生接管中", "活跃", "指虎输入正在通过 Bridge 发送至 PICO。", Palette.Active);
        if (state.SteamVr == true)
            return new(LinkMode.Handoff, "SteamVR 交接中", "SteamVR", "控制器已交给 SteamVR，Bridge 保持待命。", Palette.Handoff);
        if (state.HmdReachable == false)
            return new(LinkMode.HeadsetOffline, "头显失联", "头显失联", "守护进程在线，正在等待 PICO 重新连接。", Palette.Warning);
        return new(LinkMode.Idle, "待机在线", "待机", "守护进程在线，正在等待可用追踪。", Palette.Idle);
    }

    public SolidColorBrush Brush() => Palette.Brush(Color);

    public string Tooltip(BridgeStatus? state)
    {
        var left = state?.Devices.FirstOrDefault(d => TextFormat.RoleKey(d.Role) == "left")?.Battery;
        var right = state?.Devices.FirstOrDefault(d => TextFormat.RoleKey(d.Role) == "right")?.Battery;
        var rate = Mode == LinkMode.Active && state?.TxHz is { } hz ? $" {hz:0.#}Hz" : "";
        var batteries = left is null && right is null ? "" : $" | 左 {TextFormat.Percent(left)} 右 {TextFormat.Percent(right)}";
        return $"PicoIndexBridge · {ShortLabel}{rate}{batteries}";
    }
}

internal static class Palette
{
    public const uint Active = 0x22E568, Handoff = 0xA855F7, Idle = 0x00D8FF,
        Loading = 0xE2E8F0, Warning = 0xF59E0B, Offline = 0xEF4444;

    public static SolidColorBrush Brush(uint rgb)
    {
        var brush = new SolidColorBrush(Color.FromRgb((byte)(rgb >> 16), (byte)(rgb >> 8), (byte)rgb));
        brush.Freeze();
        return brush;
    }

    public static readonly SolidColorBrush Good = Brush(Active);
    public static readonly SolidColorBrush Warn = Brush(Warning);
    public static readonly SolidColorBrush Neutral = Brush(0x94A3B8);
}

internal static class TextFormat
{
    public const string Unknown = "—";
    public static string Number(double? n, string format, string suffix = "") =>
        n is { } value ? value.ToString(format, CultureInfo.CurrentCulture) + suffix : Unknown;
    public static string Seconds(double? n) => Number(n, "0.#", " 秒");
    public static string Percent(int? n) => n is { } value ? $"{value}%" : Unknown;
    public static string Flag(bool? value, string yes, string no) => value switch { true => yes, false => no, _ => Unknown };
    public static string Uptime(double? seconds)
    {
        if (seconds is not >= 0 or >= 3.16e10) return Unknown;
        var span = TimeSpan.FromSeconds(seconds.Value);
        return span.TotalDays >= 1 ? $"{span.Days} 天 {span.Hours:00}:{span.Minutes:00}:{span.Seconds:00}" :
            $"{span.Hours:00}:{span.Minutes:00}:{span.Seconds:00}";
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
        "head" => "头戴 Tracker", "left" => "左指虎", "right" => "右指虎", "body" => "身体 Tracker",
        _ => role ?? "未分类设备"
    };

    public static string Hands(int? mask) => mask switch
    {
        0 => "无", 1 => "左手", 2 => "右手", 3 => "双手", null => Unknown, _ => $"0x{mask:X}"
    };

    public static string Pair(string? pair) => pair?.ToLowerInvariant() switch
    {
        "interp" or "interpolate" or "interpolated" => "插值",
        "nearest" => "最近帧",
        "coast" => "惯性延续",
        "none" => "未配对",
        _ => pair ?? Unknown
    };

    public static string Power(PowerState? power)
    {
        if (power is null) return Unknown;
        return (power.StateCode, power.State?.ToLowerInvariant().Replace("-", "_")) switch
        {
            (2, _) or (_, "grace" or "grace_countdown" or "gracecountdown" or "sleep_pending") =>
                power.SleepRemaining is { } t ? $"休眠倒计时 · {Seconds(t)}" : "休眠倒计时",
            (1, _) or (_, "awake" or "wake") => "已唤醒",
            (0, _) or (_, "asleep" or "unknown_asleep" or "unknownasleep" or "sleep") => "休眠 / 未唤醒",
            _ when power.SleepRemaining is > 0 => $"休眠倒计时 · {Seconds(power.SleepRemaining)}",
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
