using System.Globalization;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace OverBoardAgent.Core;

/// <summary>
/// Sucht zu "Interpret - Titel" aus dem Radiostream das Albumcover. Erst Deezer, dann Apple (iTunes Search), beide ohne Anmeldung.
/// Gesendet werden nur Interpret und Titel des laufenden Lieds. Ein Treffer zählt nur, wenn Interpret und Titel zur Anfrage passen,
/// damit nicht das Cover eines ähnlich heissenden Lieds erscheint.
/// </summary>
public static class RadioCover
{
    private static readonly HttpClient Http = new() { Timeout = TimeSpan.FromSeconds(8) };
    private static readonly Dictionary<string, string?> Cache = [];

    static RadioCover()
    {
        Http.DefaultRequestHeaders.TryAddWithoutValidation("User-Agent", "OverBoard");
    }

    /// <summary>Zerlegt "Interpret - Titel". Null, wenn der Text nicht so aufgebaut ist (zum Beispiel Werbung, Moderation).</summary>
    public static (string Artist, string Title)? Split(string streamTitle)
    {
        var parts = streamTitle.Split([" - ", " – ", " — "], 2, StringSplitOptions.TrimEntries);
        if (parts.Length != 2 || parts[0].Length == 0 || parts[1].Length == 0) return null;
        return (parts[0], parts[1]);
    }

    private static readonly Regex Noise = new(
        @"\s*[\(\[][^\)\]]*(feat|ft\.|radio edit|edit|remaster|version|live|mix|remix|single|explicit)[^\)\]]*[\)\]]|\s+(feat\.?|ft\.?|featuring)\s.*$|\s+-\s+(radio edit|single version|remaster.*)$",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);

    private static string Clean(string text) => Noise.Replace(text, "").Trim();

    /// <summary>Kleinbuchstaben ohne Akzente, nur Buchstaben und Ziffern.</summary>
    private static string Norm(string text)
    {
        var sb = new StringBuilder();
        foreach (var c in text.Normalize(NormalizationForm.FormD))
        {
            if (CharUnicodeInfo.GetUnicodeCategory(c) == UnicodeCategory.NonSpacingMark) continue;
            if (char.IsLetterOrDigit(c)) sb.Append(char.ToLowerInvariant(c));
        }
        return sb.ToString();
    }

    /// <summary>Passen zwei Namen zusammen? Gleich oder einer enthält den anderen (zum Beispiel "AC/DC" und "ACDC", oder Zusätze am Titel).</summary>
    private static bool Similar(string wanted, string found)
    {
        var a = Norm(wanted);
        var b = Norm(found);
        if (a.Length == 0 || b.Length == 0) return false;
        return a == b || (a.Length >= 4 && b.Contains(a, StringComparison.Ordinal)) || (b.Length >= 4 && a.Contains(b, StringComparison.Ordinal));
    }

    /// <summary>Adresse eines Coverbilds zum Lied, oder null. Ergebnisse (auch "nichts gefunden") bleiben im Speicher.</summary>
    public static async Task<string?> FindAsync(string artist, string title, CancellationToken ct)
    {
        var a = Clean(artist);
        var t = Clean(title);
        if (a.Length == 0 || t.Length == 0) return null;
        var key = Norm(a) + "|" + Norm(t);
        lock (Cache)
            if (Cache.TryGetValue(key, out var cached)) return cached;

        string? url = null;
        try { url = await FromDeezerAsync(a, t, ct).ConfigureAwait(false); }
        catch (OperationCanceledException) { throw; }
        catch (Exception ex) { Log.Info($"Cover (Deezer): {ex.Message}"); }
        if (url == null)
        {
            try { url = await FromItunesAsync(a, t, ct).ConfigureAwait(false); }
            catch (OperationCanceledException) { throw; }
            catch (Exception ex) { Log.Info($"Cover (iTunes): {ex.Message}"); }
        }
        Log.Info(url != null ? $"Cover gefunden für '{a} - {t}'" : $"Kein Cover für '{a} - {t}'");
        lock (Cache)
        {
            if (Cache.Count > 300) Cache.Clear();
            Cache[key] = url;
        }
        return url;
    }

    private static async Task<string?> FromDeezerAsync(string artist, string title, CancellationToken ct)
    {
        // erst mit Feldern (genauer), dann als einfacher Suchtext
        foreach (var query in new[] { $"artist:\"{artist}\" track:\"{title}\"", $"{artist} {title}" })
        {
            using var doc = JsonDocument.Parse(await Http.GetStringAsync($"https://api.deezer.com/search?q={Uri.EscapeDataString(query)}&limit=5", ct).ConfigureAwait(false));
            if (!doc.RootElement.TryGetProperty("data", out var data)) continue;
            foreach (var hit in data.EnumerateArray())
            {
                var foundArtist = hit.TryGetProperty("artist", out var ar) && ar.TryGetProperty("name", out var an) ? an.GetString() ?? "" : "";
                var foundTitle = hit.TryGetProperty("title", out var tt) ? tt.GetString() ?? "" : "";
                if (!Similar(artist, foundArtist) || !Similar(title, foundTitle)) continue;
                if (hit.TryGetProperty("album", out var album))
                {
                    foreach (var size in new[] { "cover_big", "cover_medium", "cover" })
                        if (album.TryGetProperty(size, out var c) && c.GetString() is { Length: > 0 } cover) return cover;
                }
            }
        }
        return null;
    }

    private static async Task<string?> FromItunesAsync(string artist, string title, CancellationToken ct)
    {
        var term = Uri.EscapeDataString($"{artist} {title}");
        // zuerst der Katalog der Schweiz (viele Radiosender hier), dann der allgemeine
        foreach (var country in new[] { "CH", "US" })
        {
            using var doc = JsonDocument.Parse(await Http.GetStringAsync($"https://itunes.apple.com/search?term={term}&media=music&entity=song&limit=5&country={country}", ct).ConfigureAwait(false));
            if (!doc.RootElement.TryGetProperty("results", out var results)) continue;
            foreach (var hit in results.EnumerateArray())
            {
                var foundArtist = hit.TryGetProperty("artistName", out var an) ? an.GetString() ?? "" : "";
                var foundTitle = hit.TryGetProperty("trackName", out var tn) ? tn.GetString() ?? "" : "";
                if (!Similar(artist, foundArtist) || !Similar(title, foundTitle)) continue;
                if (hit.TryGetProperty("artworkUrl100", out var art) && art.GetString() is { Length: > 0 } small)
                    return small.Replace("100x100bb", "500x500bb", StringComparison.Ordinal);
            }
        }
        return null;
    }
}
