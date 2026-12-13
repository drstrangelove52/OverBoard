using System.Net.WebSockets;
using System.Text;
using System.Text.Json;

namespace OverBoardAgent.Core;

/// <summary>Eine Home-Assistant-Entität für die Auswahlliste im Editor.</summary>
public sealed record HaEntity(string Id, string Name, string State, string Unit, string DeviceClass)
{
    public string Display => Name.Length > 0 && Name != Id ? $"{Name}  ·  {Id}" : Id;
    public string StateText => Unit.Length > 0 ? $"{State} {Unit}" : State;
}

/// <summary>Liest die Entitäten aus Home Assistant und schaltet sie für Makros (WebSocket-Schnittstelle, Zugriffstoken).</summary>
public static class HaClient
{
    private static List<HaEntity>? _cache;
    public static IReadOnlyList<HaEntity>? Cached => _cache;

    /// <summary>"homeassistant.local", "http://host:8123" oder "https://…" → WebSocket-Adresse.</summary>
    public static Uri? ToSocketUri(string? input)
    {
        if (string.IsNullOrWhiteSpace(input)) return null;
        var s = input.Trim();
        if (!s.Contains("://", StringComparison.Ordinal)) s = "http://" + s;
        if (!Uri.TryCreate(s, UriKind.Absolute, out var u)) return null;
        var secure = u.Scheme is "https" or "wss";
        var port = u.IsDefaultPort ? (secure ? 443 : 8123) : u.Port;   // ohne Port: Home-Assistant-Standard 8123
        return new UriBuilder(secure ? "wss" : "ws", u.Host, port, "/api/websocket").Uri;
    }

    private static async Task<JsonDocument> ReceiveAsync(ClientWebSocket ws, CancellationToken ct)
    {
        var buffer = new byte[16 * 1024];
        using var ms = new MemoryStream();
        WebSocketReceiveResult r;
        do
        {
            r = await ws.ReceiveAsync(buffer, ct);
            if (r.MessageType == WebSocketMessageType.Close) throw new IOException("Verbindung von Home Assistant geschlossen");
            ms.Write(buffer, 0, r.Count);
        } while (!r.EndOfMessage);
        ms.Position = 0;
        return await JsonDocument.ParseAsync(ms, cancellationToken: ct);
    }

    private static Task SendAsync(ClientWebSocket ws, object message, CancellationToken ct) =>
        ws.SendAsync(JsonSerializer.SerializeToUtf8Bytes(message), WebSocketMessageType.Text, true, ct);

    /// <summary>
    /// Ruft einen Dienst für eine Entität auf (zum Beispiel light.turn_on mit Helligkeit). Gleicher Weg wie das Display (WebSocket,
    /// call_service), daher genügt ein Benutzer ohne Administratorrechte. Gibt null zurück oder den Fehlertext.
    /// </summary>
    public static async Task<string?> CallServiceAsync(string? url, string? token, string entityId, string service, int? brightnessPct, CancellationToken ct = default)
    {
        var uri = ToSocketUri(url);
        if (uri == null) return Strings.Get("ha.err.url");
        if (string.IsNullOrWhiteSpace(token)) return Strings.Get("ha.err.token");
        var dot = entityId.IndexOf('.');
        if (dot <= 0) return "Entität ungültig: " + entityId;
        var domain = entityId[..dot];
        // Schalten über den Bereich der Entität; "homeassistant" kann es für alle Arten (Schalter, Szenen, Skripte …)
        var serviceDomain = domain is "light" or "switch" or "fan" or "cover" or "media_player" or "climate" or "input_boolean" ? domain : "homeassistant";
        if (domain is "scene" or "script") { serviceDomain = domain; service = "turn_on"; }
        try
        {
            using var timeout = CancellationTokenSource.CreateLinkedTokenSource(ct);
            timeout.CancelAfter(TimeSpan.FromSeconds(10));
            using var ws = new ClientWebSocket();
            await ws.ConnectAsync(uri, timeout.Token);
            using (var hello = await ReceiveAsync(ws, timeout.Token))
                if (hello.RootElement.GetProperty("type").GetString() != "auth_required") return Strings.Get("ha.err.protocol");
            await SendAsync(ws, new { type = "auth", access_token = token.Trim() }, timeout.Token);
            using (var auth = await ReceiveAsync(ws, timeout.Token))
                if (auth.RootElement.GetProperty("type").GetString() != "auth_ok") return Strings.Get("ha.err.invalid");

            var data = new Dictionary<string, object>();
            if (brightnessPct is { } b && domain == "light" && service == "turn_on") data["brightness_pct"] = Math.Clamp(b, 1, 100);
            await SendAsync(ws, new { id = 1, type = "call_service", domain = serviceDomain, service, target = new { entity_id = entityId }, service_data = data }, timeout.Token);
            using var result = await ReceiveAsync(ws, timeout.Token);
            try { await ws.CloseAsync(WebSocketCloseStatus.NormalClosure, "", CancellationToken.None); } catch { /* egal */ }
            if (result.RootElement.TryGetProperty("success", out var ok) && ok.GetBoolean()) return null;
            var message = result.RootElement.TryGetProperty("error", out var e) && e.TryGetProperty("message", out var m) ? m.GetString() : null;
            return message ?? Strings.Get("ha.err.protocol");
        }
        catch (OperationCanceledException)
        {
            return Strings.Get("ha.err.timeout");
        }
        catch (Exception ex)
        {
            return Strings.Format("ha.err.connect", ex.Message);
        }
    }

    /// <summary>Holt alle Entitäten. Fehler werden als Text zurückgegeben (deutsch/englisch je nach Sprache).</summary>
    public static async Task<(List<HaEntity>? Entities, string? Error)> FetchAsync(string? url, string? token, CancellationToken ct = default)
    {
        var uri = ToSocketUri(url);
        if (uri == null) return (null, Strings.Get("ha.err.url"));
        if (string.IsNullOrWhiteSpace(token)) return (null, Strings.Get("ha.err.token"));
        try
        {
            using var timeout = CancellationTokenSource.CreateLinkedTokenSource(ct);
            timeout.CancelAfter(TimeSpan.FromSeconds(20));
            using var ws = new ClientWebSocket();
            await ws.ConnectAsync(uri, timeout.Token);

            using (var hello = await ReceiveAsync(ws, timeout.Token))
                if (hello.RootElement.GetProperty("type").GetString() != "auth_required")
                    return (null, Strings.Get("ha.err.protocol"));
            await SendAsync(ws, new { type = "auth", access_token = token.Trim() }, timeout.Token);
            using (var auth = await ReceiveAsync(ws, timeout.Token))
            {
                var type = auth.RootElement.GetProperty("type").GetString();
                if (type == "auth_invalid") return (null, Strings.Get("ha.err.invalid"));
                if (type != "auth_ok") return (null, Strings.Get("ha.err.protocol"));
            }

            await SendAsync(ws, new { id = 1, type = "get_states" }, timeout.Token);
            using var result = await ReceiveAsync(ws, timeout.Token);
            var root = result.RootElement;
            if (!root.TryGetProperty("success", out var ok) || !ok.GetBoolean())
                return (null, Strings.Get("ha.err.protocol"));

            var list = new List<HaEntity>();
            foreach (var e in root.GetProperty("result").EnumerateArray())
            {
                var id = e.GetProperty("entity_id").GetString() ?? "";
                var state = e.TryGetProperty("state", out var st) ? st.GetString() ?? "" : "";
                string name = "", unit = "", dc = "";
                if (e.TryGetProperty("attributes", out var attr) && attr.ValueKind == JsonValueKind.Object)
                {
                    if (attr.TryGetProperty("friendly_name", out var fn)) name = fn.GetString() ?? "";
                    if (attr.TryGetProperty("unit_of_measurement", out var un)) unit = un.GetString() ?? "";
                    if (attr.TryGetProperty("device_class", out var d)) dc = d.GetString() ?? "";
                }
                if (id.Length > 0) list.Add(new HaEntity(id, name, state, unit, dc));
            }
            list.Sort((a, b) => string.Compare(a.Id, b.Id, StringComparison.Ordinal));
            _cache = list;
            try { await ws.CloseAsync(WebSocketCloseStatus.NormalClosure, "", CancellationToken.None); } catch { /* egal */ }
            return (list, null);
        }
        catch (OperationCanceledException)
        {
            return (null, Strings.Get("ha.err.timeout"));
        }
        catch (Exception ex)
        {
            Log.Warn($"Home Assistant: {ex.Message}");
            return (null, Strings.Format("ha.err.connect", ex.Message));
        }
    }
}
