using System.Text.Json;
using System.Text.Json.Serialization;
using System.Text.RegularExpressions;

namespace OverBoardAgent.Core;

public enum ActionKind
{
    /// <summary>Programm, Datei, Ordner oder Adresse öffnen (wie "Ausführen" in Windows).</summary>
    Open,
    /// <summary>Tastenkombination senden, z. B. Win+Shift+S.</summary>
    Keys,
    /// <summary>Makro: mehrere Schritte nacheinander (PC-Aktionen, Home Assistant, Warten).</summary>
    Macro,
}

/// <summary>Ein Schritt eines Makros. Type: "pc" (Aktion mit Kennung), "ha" (Home-Assistant-Entität schalten), "wait" (Pause).</summary>
public sealed class MacroStep
{
    public string Type { get; set; } = "pc";
    /// <summary>pc: Kennung der Aktion ohne "pc:" (eingebaut, eigene oder Sendertaste).</summary>
    public string Action { get; set; } = "";
    /// <summary>ha: Entität, z. B. light.burotisch.</summary>
    public string Entity { get; set; } = "";
    /// <summary>ha: turn_on, turn_off oder toggle.</summary>
    public string Service { get; set; } = "toggle";
    /// <summary>ha, nur beim Einschalten von Lichtern: Helligkeit in Prozent (leer = unverändert).</summary>
    public int? Brightness { get; set; }
    /// <summary>wait: Pause in Millisekunden.</summary>
    public int Ms { get; set; } = 500;

    public MacroStep Clone() => new() { Type = Type, Action = Action, Entity = Entity, Service = Service, Brightness = Brightness, Ms = Ms };
}

/// <summary>Eine selbst definierte Aktion. Das Gerät ruft sie nur über die Kennung auf (pc:&lt;Kennung&gt;).</summary>
public sealed class UserAction
{
    public string Id { get; set; } = "";
    public string Name { get; set; } = "";
    public ActionKind Kind { get; set; } = ActionKind.Open;
    public string Target { get; set; } = "";
    public string Arguments { get; set; } = "";
    public string Keys { get; set; } = "";
    /// <summary>Nur bei Makros: die Schritte in ihrer Reihenfolge.</summary>
    public List<MacroStep> Steps { get; set; } = [];
}

/// <summary>Speichert die Aktionen in %APPDATA%\OverBoardAgent\actions.json.</summary>
public sealed partial class ActionStore
{
    public static IEnumerable<string> ReservedIds => BuiltinActions.All.Select(a => a.Id);

    private static readonly JsonSerializerOptions Json = new()
    {
        WriteIndented = true,
        Converters = { new JsonStringEnumConverter() },
    };

    private readonly string _path = Path.Combine(Settings.DataDir, "actions.json");
    private readonly List<UserAction> _items = [];
    private readonly object _gate = new();

    public event Action? Changed;

    public ActionStore() => Load();

    public IReadOnlyList<UserAction> Items
    {
        get { lock (_gate) return _items.ToList(); }
    }

    public UserAction? Find(string id)
    {
        lock (_gate) return _items.FirstOrDefault(a => a.Id == id);
    }

    [GeneratedRegex("^[a-z0-9][a-z0-9._-]{0,22}$")]
    private static partial Regex IdPattern();

    public static bool IsValidId(string id) => IdPattern().IsMatch(id);
    public static bool IsReserved(string id) => BuiltinActions.IsBuiltin(id);

    /// <summary>Kennungsvorschlag aus dem Namen: Kleinbuchstaben, Umlaute umgeschrieben, Rest wird "-".</summary>
    public static string SuggestId(string name)
    {
        var s = name.Trim().ToLowerInvariant()
            .Replace("ä", "ae").Replace("ö", "oe").Replace("ü", "ue").Replace("ß", "ss");
        s = Regex.Replace(s, "[^a-z0-9]+", "-").Trim('-');
        return s.Length > 23 ? s[..23].TrimEnd('-') : s;
    }

    /// <summary>Freie Kennung für eine Kopie: "netflix" wird zu "netflix-2", "netflix-3" … (höchstens 23 Zeichen, nicht reserviert).</summary>
    public string FreeCopyId(string id)
    {
        var stem = System.Text.RegularExpressions.Regex.Replace(id, "-[0-9]+$", "");
        for (var n = 2; n < 1000; n++)
        {
            var suffix = "-" + n;
            var baseLen = Math.Min(stem.Length, 23 - suffix.Length);
            var candidate = stem[..baseLen].TrimEnd('-', '.', '_') + suffix;
            if (IsValidId(candidate) && !IsReserved(candidate) && Find(candidate) == null) return candidate;
        }
        return "";
    }

    /// <summary>Speichert eine neue oder geänderte Aktion. <paramref name="originalId"/> ist die bisherige Kennung beim Bearbeiten.</summary>
    public void Save(UserAction action, string? originalId)
    {
        lock (_gate)
        {
            var index = originalId == null ? -1 : _items.FindIndex(a => a.Id == originalId);
            if (index >= 0) _items[index] = action;
            else _items.Add(action);
            Write();
        }
        Changed?.Invoke();
    }

    public void Remove(string id)
    {
        lock (_gate)
        {
            _items.RemoveAll(a => a.Id == id);
            Write();
        }
        Changed?.Invoke();
    }

    // Einträge, die diese Version nicht versteht (zum Beispiel eine neuere Art von Aktion): bleiben beim Speichern erhalten
    private readonly List<JsonElement> _unreadable = [];

    private void Load()
    {
        try
        {
            if (!File.Exists(_path)) return;
            // Jeder Eintrag für sich: ein unbekannter darf nicht die ganze Liste kosten
            foreach (var element in JsonSerializer.Deserialize<List<JsonElement>>(File.ReadAllText(_path), Json) ?? [])
            {
                try
                {
                    var action = element.Deserialize<UserAction>(Json);
                    if (action != null && IsValidId(action.Id) && !IsReserved(action.Id)) _items.Add(action);
                }
                catch (JsonException ex)
                {
                    _unreadable.Add(element.Clone());
                    Log.Warn($"Aktion nicht lesbar, wird übersprungen: {ex.Message}");
                }
            }
            Log.Info($"{_items.Count} Aktionen geladen");
        }
        catch (Exception ex)
        {
            Log.Warn($"actions.json nicht lesbar: {ex.Message}");
            // Die Datei beiseite legen, bevor das nächste Speichern sie überschreibt
            try { File.Copy(_path, _path + ".defekt", true); } catch { /* egal */ }
        }
    }

    private void Write()
    {
        try
        {
            Directory.CreateDirectory(Settings.DataDir);
            var all = _items.Select(a => JsonSerializer.SerializeToElement(a, Json))
                .Concat(_unreadable.Where(u => !_items.Any(a => HasId(u, a.Id))));
            File.WriteAllText(_path, JsonSerializer.Serialize(all.ToList(), Json));
        }
        catch (Exception ex)
        {
            Log.Error($"actions.json nicht speicherbar: {ex.Message}");
        }
    }

    private static bool HasId(JsonElement element, string id) =>
        element.ValueKind == JsonValueKind.Object && element.EnumerateObject()
            .Any(p => p.Name.Equals("id", StringComparison.OrdinalIgnoreCase) && p.Value.ValueKind == JsonValueKind.String && p.Value.GetString() == id);
}
