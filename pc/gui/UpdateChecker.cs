using System;
using System.Net.Http;
using System.Net.Http.Headers;
using System.Reflection;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;

namespace PicoIndexBridgeGui;

internal enum UpdateStatus { UpToDate, UpdateAvailable, Error }

internal sealed record UpdateCheckResult(
    UpdateStatus Status,
    Version Current,
    Version? Latest,
    string? TagName,
    string? ReleaseUrl,
    string? Error);

internal static class UpdateChecker
{
    public const string LatestReleaseApiUrl = "https://api.github.com/repos/WolalaQAQ/PicoIndexBridge/releases/latest";
    public const string AllowedReleaseUrlPrefix = "https://github.com/WolalaQAQ/PicoIndexBridge/releases/";

    public static Version CurrentVersion()
    {
        var v = typeof(UpdateChecker).Assembly.GetName().Version;
        if (v is null) return new Version(1, 0, 0);
        return new Version(Math.Max(0, v.Major), Math.Max(0, v.Minor), Math.Max(0, v.Build));
    }

    public static string FormatVersion(Version v) =>
        $"{Math.Max(0, v.Major)}.{Math.Max(0, v.Minor)}.{Math.Max(0, v.Build)}";

    public static bool TryParseStableTagVersion(string? tag, out Version version)
    {
        version = new Version(0, 0, 0);
        if (string.IsNullOrWhiteSpace(tag)) return false;
        var s = tag.Trim();
        if (s.StartsWith("v", StringComparison.OrdinalIgnoreCase)) s = s[1..];
        if (s.Contains('-') || s.Contains('+')) return false;
        var parts = s.Split('.');
        if (parts.Length is < 2 or > 3) return false;
        if (!int.TryParse(parts[0], out int major) || major < 0 ||
            !int.TryParse(parts[1], out int minor) || minor < 0)
            return false;
        int patch = 0;
        if (parts.Length >= 3 && (!int.TryParse(parts[2], out patch) || patch < 0))
            return false;
        version = new Version(major, minor, patch);
        return true;
    }

    public static UpdateCheckResult ParseReleaseJson(string json, Version current)
    {
        try
        {
            using var doc = JsonDocument.Parse(json);
            var root = doc.RootElement;
            if (root.ValueKind != JsonValueKind.Object)
                return new(UpdateStatus.Error, current, null, null, null,
                    L10n.T("更新接口返回格式异常。", "Unexpected update response format."));

            if (root.Bool("draft") == true || root.Bool("prerelease") == true)
                return new(UpdateStatus.UpToDate, current, current, null, null, null);

            var tag = root.Text("tag_name");
            if (!TryParseStableTagVersion(tag, out var latest))
                return new(UpdateStatus.Error, current, null, tag, null,
                    L10n.T("无法解析最新版本号。", "Unable to parse latest release version."));

            var url = root.Text("html_url");
            if (url is null || !url.StartsWith(AllowedReleaseUrlPrefix, StringComparison.OrdinalIgnoreCase))
                url = "https://github.com/WolalaQAQ/PicoIndexBridge/releases/latest";

            return latest > current
                ? new(UpdateStatus.UpdateAvailable, current, latest, tag, url, null)
                : new(UpdateStatus.UpToDate, current, latest, tag, url, null);
        }
        catch (Exception e) when (e is JsonException or InvalidOperationException)
        {
            return new(UpdateStatus.Error, current, null, null, null, e.Message);
        }
    }

    public static async Task<UpdateCheckResult> CheckLatestAsync(
        CancellationToken cancel,
        HttpMessageHandler? handler = null,
        Version? currentOverride = null)
    {
        var current = currentOverride ?? CurrentVersion();
        using var client = handler is null
            ? new HttpClient(new SocketsHttpHandler { ConnectTimeout = TimeSpan.FromSeconds(5) })
            : new HttpClient(handler, disposeHandler: false);
        client.Timeout = Timeout.InfiniteTimeSpan;
        client.MaxResponseContentBufferSize = 256 * 1024;

        using var request = new HttpRequestMessage(HttpMethod.Get, LatestReleaseApiUrl);
        request.Headers.UserAgent.Add(new ProductInfoHeaderValue("PicoIndexBridge", FormatVersion(current)));
        request.Headers.Accept.Add(new MediaTypeWithQualityHeaderValue("application/vnd.github+json"));

        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancel);
        deadline.CancelAfter(TimeSpan.FromSeconds(8));
        try
        {
            using var response = await client.SendAsync(request, deadline.Token).ConfigureAwait(false);
            if (!response.IsSuccessStatusCode)
            {
                return new(UpdateStatus.Error, current, null, null, null,
                    L10n.T($"GitHub API 返回 HTTP {(int)response.StatusCode}。",
                           $"GitHub API returned HTTP {(int)response.StatusCode}."));
            }
            string body = await response.Content.ReadAsStringAsync(deadline.Token).ConfigureAwait(false);
            return ParseReleaseJson(body, current);
        }
        catch (OperationCanceledException) when (cancel.IsCancellationRequested)
        {
            throw;
        }
        catch (Exception e) when (e is HttpRequestException or TaskCanceledException or OperationCanceledException or System.IO.IOException)
        {
            return new(UpdateStatus.Error, current, null, null, null,
                L10n.T("无法连接 GitHub 检查更新，请检查网络。", "Unable to reach GitHub for update check."));
        }
    }
}
