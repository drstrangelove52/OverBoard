namespace OverBoardAgent.Platform;

/// <summary>
/// Monitor über DDC/CI steuern (MCCS-Codes, "VCP"). Was ein Wert bedeutet, steht in <c>MonitorActions</c>;
/// die Schnittstelle kennt nur Code und Wert.
/// </summary>
public interface IMonitorControl
{
    /// <summary>Setzt den Code auf allen Monitoren, die ihn kennen. False, wenn keiner ihn kennt oder das Setzen scheiterte.</summary>
    bool SetVcp(byte code, uint value);

    /// <summary>Liest den aktuellen Wert (erster Monitor, der den Code kennt), sonst null.</summary>
    uint? GetVcp(byte code);
}
