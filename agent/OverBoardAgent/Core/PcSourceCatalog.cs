namespace OverBoardAgent.Core;

/// <summary>Ein Wert des PCs, den eine Anzeige- oder Verlaufskachel zeigen kann (Quelle <c>pc:&lt;Id&gt;</c>).</summary>
/// <param name="Format">Darstellung auf dem Display (percent, onoff, mbit, text ...).</param>
/// <param name="Chart">Zahlenwert: auch für Verlaufskacheln geeignet.</param>
public sealed record PcSource(string Id, string De, string En, string Format, bool Chart);

/// <summary>Alle PC-Werte an einer Stelle: für die Befehlszeile (--list-sources, Prüfung) und den Editor (Quellenauswahl).</summary>
public static class PcSourceCatalog
{
    public static readonly IReadOnlyList<PcSource> All =
    [
        new("volume", "Lautstärke", "Volume", "percent", true),
        new("mute", "Stumm", "Muted", "onoff", false),
        new("mic_mute", "Mikrofon stumm", "Microphone muted", "onoff", false),
        new("monitor_usbc2", "Monitor: Quelle USBC2 aktiv", "Monitor: input USBC2 active", "onoff", false),
        new("monitor_hdmi1", "Monitor: Quelle HDMI1 aktiv", "Monitor: input HDMI1 active", "onoff", false),
        new("cpu", "CPU-Auslastung", "CPU load", "percent", true),
        new("ram", "Arbeitsspeicher", "Memory", "percent", true),
        new("net_down", "Netzwerk: Download", "Network: download", "mbit", true),
        new("net_up", "Netzwerk: Upload", "Network: upload", "mbit", true),
        new("gpu", "GPU-Auslastung", "GPU load", "percent", true),
        new("vram", "GPU-Speicher belegt", "GPU memory used", "text", false),
        new("disk_busy", "Datenträger: Auslastung", "Disk: activity", "percent", true),
        new("disk_rw", "Datenträger: Lesen / Schreiben", "Disk: read / write", "text", false),
        new("disk_used", "Systemlaufwerk: belegt", "System drive: used", "percent", true),
        new("disk_free", "Systemlaufwerk: frei", "System drive: free", "text", false),
        new("cpu_clock", "CPU-Takt", "CPU clock", "text", false),
        new("uptime", "Laufzeit seit dem Start", "Uptime", "text", false),
        new("battery", "Akku", "Battery", "percent", true),
    ];

    /// <summary>Feste Werte, dazu die Zustände der Sendertasten (<c>pc:radio_&lt;Kennung&gt;</c>, je Sender der Senderliste).</summary>
    public static bool Exists(string source) =>
        source.StartsWith("pc:", StringComparison.Ordinal) && (All.Any(s => "pc:" + s.Id == source) || source.StartsWith("pc:radio_", StringComparison.Ordinal));
}
