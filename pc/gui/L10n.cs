using System;
using System.Globalization;

namespace PicoIndexBridgeGui;

internal static class L10n
{
    internal static bool? ForceChinese { get; set; }

    public static bool IsChinese =>
        ForceChinese ?? CultureInfo.CurrentUICulture.TwoLetterISOLanguageName.Equals("zh", StringComparison.OrdinalIgnoreCase);

    public static string T(string zh, string en) => IsChinese ? zh : en;
}
