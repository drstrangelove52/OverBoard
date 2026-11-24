namespace OverBoardAgent.Core;

/// <summary>Eine fest eingebaute Aktion: immer vorhanden, wird mit pc:&lt;Kennung&gt; aufgerufen.</summary>
/// <param name="Keys">Tastenkombination, die gesendet wird (oder null).</param>
/// <param name="System">Systembefehl der Plattform (oder null). Beide null: von Hand in AgentCore umgesetzt.</param>
/// <param name="Confirm">Gefährlich (z. B. Herunterfahren): der Editor stellt die Taste auf "Antippen und bestätigen".</param>
/// <param name="Vcp">Monitor-Einstellungen per DDC/CI: MCCS-Code und Wert, der Reihe nach gesetzt (oder null).</param>
public sealed record BuiltinAction(string Id, string De, string En, string? Keys = null, string? System = null, bool Confirm = false, (byte Code, uint Value)[]? Vcp = null);

public static class BuiltinActions
{
    public static readonly IReadOnlyList<BuiltinAction> All =
    [
        // Audio
        new("volume.up", "Lauter", "Volume up"),
        new("volume.down", "Leiser", "Volume down"),
        new("mute.toggle", "Stumm schalten", "Toggle mute"),
        new("mic.toggle", "Mikrofon stumm", "Toggle microphone mute"),
        // Medien
        new("media.playpause", "Medien: Wiedergabe / Pause", "Media: play / pause", Keys: "MediaPlayPause"),
        new("media.next", "Medien: Nächster Titel", "Media: next track", Keys: "MediaNext"),
        new("media.prev", "Medien: Vorheriger Titel", "Media: previous track", Keys: "MediaPrev"),
        new("media.stop", "Medien: Stopp", "Media: stop", Keys: "MediaStop"),
        // Radio (Radio-Player im Programm)
        new("radio.toggle", "Radio: Start / Stopp", "Radio: play / stop"),
        new("radio.next", "Radio: nächster Sender", "Radio: next station"),
        new("radio.prev", "Radio: vorheriger Sender", "Radio: previous station"),
        // Monitor (DDC/CI). Werte des Philips 49B2U6900: Bildformat = MCCS 0x86, ermittelt am Gerät durch Vergleich mit SmartControl.
        new("monitor.format.wide", "Monitor: Bildformat Wide", "Monitor: picture format Wide", Vcp: [(0x86, 8)]),
        new("monitor.format.169", "Monitor: Bildformat 16:9", "Monitor: picture format 16:9", Vcp: [(0x86, 4)]),
        new("monitor.format.43", "Monitor: Bildformat 4:3", "Monitor: picture format 4:3", Vcp: [(0x86, 2)]),
        new("monitor.format.11", "Monitor: Bildformat 1:1", "Monitor: picture format 1:1", Vcp: [(0x86, 1)]),
        // Monitor-Eingang = MCCS 0x60. Gemessen am Philips 49B2U6900 mit SmartControl (HDMI1 = 0x11, USBC2 = 0x16).
        // Weitere Quellen (DP1, HDMI2, USBC1) sind noch nicht gemessen und fehlen deshalb.
        new("monitor.input.hdmi1", "Monitor: Quelle HDMI1", "Monitor: input HDMI1", Vcp: [(0x60, 0x11)]),
        new("monitor.input.usbc2", "Monitor: Quelle USBC2", "Monitor: input USBC2", Vcp: [(0x60, 0x16)]),
        // Kombinationen: erst die Quelle, dann das Bildformat (das Format gehört zur Quelle und gilt erst nach dem Umschalten)
        new("monitor.preset.usbc2-wide", "Monitor: USBC2 mit Wide", "Monitor: USBC2 with Wide", Vcp: [(0x60, 0x16), (0x86, 8)]),
        new("monitor.preset.hdmi1-169", "Monitor: HDMI1 mit 16:9", "Monitor: HDMI1 with 16:9", Vcp: [(0x60, 0x11), (0x86, 4)]),
        // Monitor-Netz = MCCS 0xD6 (am Philips 49B2U6900 gemessen): 1 = an, 4 = Standby, 5 = ganz aus.
        // Standby lässt sich per 1 wieder wecken. Bei "ganz aus" antwortet der Monitor nicht mehr, wieder an nur mit dem Einschaltknopf.
        new("monitor.power.on", "Monitor: einschalten (aus Standby)", "Monitor: power on (from standby)", Vcp: [(0xD6, 1)]),
        new("monitor.power.standby", "Monitor: Standby", "Monitor: standby", Vcp: [(0xD6, 4)]),
        new("monitor.power.off", "Monitor: ganz ausschalten", "Monitor: power off", Confirm: true, Vcp: [(0xD6, 5)]),
        // Fenster
        new("desktop.show", "Desktop anzeigen", "Show desktop", Keys: "Win+D"),
        new("taskview", "Aufgabenansicht", "Task view", Keys: "Win+Tab"),
        new("app.switch", "Programm wechseln", "Switch app", Keys: "Alt+Tab"),
        new("window.minimize", "Fenster minimieren", "Minimise window", Keys: "Win+Down"),
        new("window.close", "Fenster schliessen", "Close window", Keys: "Alt+F4", Confirm: true),
        new("taskmgr", "Task-Manager", "Task manager", Keys: "Ctrl+Shift+Esc"),
        // Bearbeiten
        new("edit.copy", "Kopieren", "Copy", Keys: "Ctrl+C"),
        new("edit.paste", "Einfügen", "Paste", Keys: "Ctrl+V"),
        new("edit.undo", "Rückgängig", "Undo", Keys: "Ctrl+Z"),
        new("edit.selectall", "Alles auswählen", "Select all", Keys: "Ctrl+A"),
        // System
        new("lock", "PC sperren", "Lock PC"),
        new("screen.off", "Bildschirm ausschalten", "Turn screen off", System: "screen.off"),
        new("sleep", "Ruhezustand", "Sleep", System: "sleep", Confirm: true),
        new("restart", "Neu starten", "Restart", System: "restart", Confirm: true),
        new("shutdown", "Herunterfahren", "Shut down", System: "shutdown", Confirm: true),
    ];

    public static BuiltinAction? Find(string id) => All.FirstOrDefault(a => a.Id == id);
    public static bool IsBuiltin(string id) => Find(id) != null;
}
