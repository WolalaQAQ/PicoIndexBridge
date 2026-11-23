using System;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
using Forms = System.Windows.Forms;

namespace PicoIndexBridgeGui;

internal static class TrayIcon
{
    public static Icon Draw(uint color)
    {
        int size = Math.Max(16, Forms.SystemInformation.SmallIconSize.Width);
        using var bitmap = new Bitmap(size, size, PixelFormat.Format32bppArgb);
        using (var canvas = Graphics.FromImage(bitmap))
        {
            canvas.SmoothingMode = SmoothingMode.AntiAlias;
            canvas.ScaleTransform(size / 32f, size / 32f);
            using var disk = new SolidBrush(Color.FromArgb(28, 58, 85));
            using var edge = new Pen(Color.FromArgb(102, 153, 191), 1.6f);
            using var trace = new Pen(Color.FromArgb(179, 234, 251), 2.8f)
                { StartCap = LineCap.Round, EndCap = LineCap.Round, LineJoin = LineJoin.Round };
            using var outline = new SolidBrush(Color.FromArgb(10, 23, 38));
            using var lamp = new SolidBrush(Color.FromArgb((byte)(color >> 16), (byte)(color >> 8), (byte)color));
            canvas.FillEllipse(disk, 1.4f, 1.4f, 27, 27);
            canvas.DrawEllipse(edge, 1.4f, 1.4f, 27, 27);
            canvas.DrawLines(trace, [new Point(5, 15), new Point(10, 15), new Point(13, 9),
                new Point(17, 21), new Point(20, 15), new Point(24, 15)]);
            canvas.FillEllipse(outline, 19, 19, 13, 13);
            canvas.FillEllipse(lamp, 21, 21, 9, 9);
        }
        IntPtr handle = bitmap.GetHicon();
        try
        {
            using var borrowed = Icon.FromHandle(handle);
            return (Icon)borrowed.Clone();
        }
        finally { DestroyIcon(handle); }
    }

    [DllImport("user32.dll")]
    private static extern bool DestroyIcon(IntPtr handle);
}
