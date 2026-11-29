using System.Text.Json;
using System.Text.RegularExpressions;

namespace OverBoardAgent.Core;

/// <summary>
/// Findet das Logo eines Senders, wenn keins eingetragen ist: aus dem Verzeichnis radio-browser.info (Logo und Webseite zur Stream-Adresse),
/// aus der Webseite im Stream (Kopfzeile icy-url) und von dort aus dem Seitenkopf (apple-touch-icon, og:image, icon).
/// Ein Kandidat zählt nur, wenn er sich laden und als Bild lesen lässt.
/// </summary>
public static class RadioLogoFinder
{
    private static readonly string[] Servers = ["de1.api.radio-browser.info", "de2.api.radio-browser.info", "nl1.api.radio-browser.info", "at1.api.radio-browser.info"];
    private static readonly HttpClient Http = new() { Timeout = TimeSpan.FromSeconds(10) };

    static RadioLogoFinder()
    {
        // manche Seiten antworten unbekannten Programmen nicht
        Http.DefaultRequestHeaders.TryAddWithoutValidation("User-Agent", "Mozilla/5.0 (compatible; OverBoard)");
    }

    public static async Task<string?> FindAsync(Station station, string theme, CancellationToken ct)
    {
        var candidates = new List<string>();
        var homepages = new List<string>();

        // 1. Verzeichnis: Logo und Webseite zur Stream-Adresse
        try
        {
            var (favicon, homepage) = await LookupDirectoryAsync(station.Url, ct).ConfigureAwait(false);
            if (favicon != null) candidates.Add(favicon);
            if (homepage != null) homepages.Add(homepage);
        }
        catch (OperationCanceledException) { throw; }
        catch (Exception ex) { Log.Info($"Logo-Suche (Verzeichnis): {ex.Message}"); }

        // 2. Webseite aus den Kopfzeilen des Streams
        try
        {
            var icy = await IcyUrlAsync(station.Url, ct).ConfigureAwait(false);
            if (icy != null) homepages.Add(icy);
        }
        catch (OperationCanceledException) { throw; }
        catch (Exception ex) { Log.Info($"Logo-Suche (Stream): {ex.Message}"); }

        // 3. Seitenkopf der Webseiten
        foreach (var page in homepages.Distinct())
        {
            try { candidates.AddRange(await IconsFromPageAsync(page, ct).ConfigureAwait(false)); }
            catch (OperationCanceledException) { throw; }
            catch (Exception ex) { Log.Info($"Logo-Suche ({page}): {ex.Message}"); }
        }

        foreach (var url in candidates.Distinct())
        {
            if (ct.IsCancellationRequested) return null;
            if (await RadioLogo.LoadAsync(url, theme).ConfigureAwait(false) != null) return url;
        }
        return null;
    }

    private static async Task<(string? Favicon, string? Homepage)> LookupDirectoryAsync(string streamUrl, CancellationToken ct)
    {
        foreach (var server in Servers)
        {
            try
            {
                var json = await Http.GetStringAsync($"https://{server}/json/stations/byurl?url={Uri.EscapeDataString(streamUrl)}", ct).ConfigureAwait(false);
                using var doc = JsonDocument.Parse(json);
                foreach (var e in doc.RootElement.EnumerateArray())
                {
                    string S(string n) => e.TryGetProperty(n, out var v) && v.ValueKind == JsonValueKind.String ? v.GetString() ?? "" : "";
                    var favicon = S("favicon");
                    var homepage = S("homepage");
                    if (favicon.Length > 0 || homepage.Length > 0)
                        return (favicon.Length > 0 ? favicon : null, homepage.StartsWith("http", StringComparison.OrdinalIgnoreCase) ? homepage : null);
                }
                return (null, null);
            }
            catch (Exception ex) when (ex is not OperationCanceledException) { /* nächster Server */ }
        }
        return (null, null);
    }

    private static async Task<string?> IcyUrlAsync(string streamUrl, CancellationToken ct)
    {
        using var request = new HttpRequestMessage(HttpMethod.Get, streamUrl);
        request.Headers.TryAddWithoutValidation("Icy-MetaData", "1");
        using var response = await Http.SendAsync(request, HttpCompletionOption.ResponseHeadersRead, ct).ConfigureAwait(false);   // nur die Kopfzeilen, kein Ton
        if (response.Headers.TryGetValues("icy-url", out var values))
        {
            var url = values.FirstOrDefault()?.Trim();
            if (!string.IsNullOrEmpty(url))
            {
                if (!url.StartsWith("http", StringComparison.OrdinalIgnoreCase)) url = "http://" + url;
                return url;
            }
        }
        return null;
    }

    private static readonly Regex LinkTag = new(@"<link\b[^>]*>", RegexOptions.IgnoreCase | RegexOptions.Compiled);
    private static readonly Regex MetaTag = new(@"<meta\b[^>]*>", RegexOptions.IgnoreCase | RegexOptions.Compiled);

    private static string? Attr(string tag, string name)
    {
        var m = Regex.Match(tag, name + "\\s*=\\s*(?:\"([^\"]*)\"|'([^']*)'|([^\\s>]+))", RegexOptions.IgnoreCase);
        return m.Success ? (m.Groups[1].Success ? m.Groups[1].Value : m.Groups[2].Success ? m.Groups[2].Value : m.Groups[3].Value) : null;
    }

    private static async Task<List<string>> IconsFromPageAsync(string pageUrl, CancellationToken ct)
    {
        using var response = await Http.GetAsync(pageUrl, HttpCompletionOption.ResponseHeadersRead, ct).ConfigureAwait(false);
        if (!response.IsSuccessStatusCode) return [];
        var baseUri = response.RequestMessage?.RequestUri ?? new Uri(pageUrl);
        // nur der Anfang der Seite (Kopfbereich), höchstens 300 kB
        await using var stream = await response.Content.ReadAsStreamAsync(ct).ConfigureAwait(false);
        var buffer = new byte[300_000];
        var total = 0;
        while (total < buffer.Length)
        {
            var n = await stream.ReadAsync(buffer.AsMemory(total), ct).ConfigureAwait(false);
            if (n == 0) break;
            total += n;
        }
        var html = System.Text.Encoding.UTF8.GetString(buffer, 0, total);
        var end = html.IndexOf("</head>", StringComparison.OrdinalIgnoreCase);
        if (end > 0) html = html[..end];

        var scored = new List<(int Score, string Url)>();
        string? Resolve(string? href)
        {
            if (string.IsNullOrWhiteSpace(href)) return null;
            return Uri.TryCreate(baseUri, System.Net.WebUtility.HtmlDecode(href.Trim()), out var u) && (u.Scheme == "http" || u.Scheme == "https") ? u.ToString() : null;
        }

        foreach (Match m in LinkTag.Matches(html))
        {
            var rel = (Attr(m.Value, "rel") ?? "").ToLowerInvariant();
            if (!rel.Contains("icon")) continue;
            var url = Resolve(Attr(m.Value, "href"));
            if (url == null || url.EndsWith(".svg", StringComparison.OrdinalIgnoreCase)) continue;
            var size = 0;
            var sizes = Attr(m.Value, "sizes");
            if (sizes != null && int.TryParse(sizes.Split('x', 'X')[0], out var px)) size = px;
            // Apple-Symbole (meist 180 px, quadratisch, deckend) vor normalen Symbolen
            scored.Add(((rel.Contains("apple-touch-icon") ? 1000 : 0) + size, url));
        }
        foreach (Match m in MetaTag.Matches(html))
        {
            var key = (Attr(m.Value, "property") ?? Attr(m.Value, "name") ?? "").ToLowerInvariant();
            if (key is not ("og:image" or "twitter:image")) continue;
            var url = Resolve(Attr(m.Value, "content"));
            if (url != null && !url.EndsWith(".svg", StringComparison.OrdinalIgnoreCase)) scored.Add((500, url));
        }
        return scored.OrderByDescending(s => s.Score).Select(s => s.Url).ToList();
    }
}
