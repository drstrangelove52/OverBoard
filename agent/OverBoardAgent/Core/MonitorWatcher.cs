using OverBoardAgent.Platform;

namespace OverBoardAgent.Core;

/// <summary>
/// Meldet dem Gerät, welche Monitor-Quelle gerade aktiv ist (Zustände <c>monitor_usbc2</c>, <c>monitor_hdmi1</c> = on/off),
/// damit die passenden Tasten leuchten. Fragt den Monitor alle <see cref="PollSeconds"/> Sekunden ab, ausser der PC ist weg
/// oder das Gerät nicht verbunden. Nach einer eigenen Umstellung gilt sofort der neue Zustand, gelesen wird erst wieder,
/// wenn der Monitor sich neu synchronisiert hat.
/// </summary>
public sealed class MonitorWatcher : IDisposable
{
    public const int PollSeconds = 5;
    private const int SettleSeconds = 6;   // so lange antwortet der Monitor nach einem Quellenwechsel unter Umständen nicht

    /// <summary>Zustandskennung, MCCS-Code und Wert (gemessen am Philips 49B2U6900).</summary>
    public static readonly (string Id, byte Code, uint Value)[] Sources =
    [
        ("monitor_usbc2", 0x60, 0x16),
        ("monitor_hdmi1", 0x60, 0x11),
    ];

    private readonly IMonitorControl _monitor;
    private readonly Func<bool> _isAway;
    private readonly Func<bool> _isConnected;
    private readonly Action<string, string> _send;
    private readonly CancellationTokenSource _cts = new();
    private readonly Dictionary<string, string> _last = [];
    private readonly object _gate = new();
    private long _settleUntil;
    private Task? _loop;

    public MonitorWatcher(IMonitorControl monitor, Func<bool> isAway, Func<bool> isConnected, Action<string, string> send)
    {
        _monitor = monitor;
        _isAway = isAway;
        _isConnected = isConnected;
        _send = send;
    }

    public void Start() => _loop ??= Task.Run(LoopAsync);

    /// <summary>Alle bekannten Zustände nochmals ans Gerät schicken (nach neuer Verbindung).</summary>
    public void Resend()
    {
        KeyValuePair<string, string>[] snapshot;
        lock (_gate) snapshot = [.. _last];
        foreach (var (id, value) in snapshot) _send(id, value);
    }

    /// <summary>Der Agent hat selbst umgestellt: neuen Zustand sofort melden und die Abfrage kurz aussetzen.</summary>
    public void Applied(byte code, uint value)
    {
        if (!Sources.Any(s => s.Code == code)) return;
        Interlocked.Exchange(ref _settleUntil, Environment.TickCount64 + SettleSeconds * 1000);
        Report(code, value);
    }

    private async Task LoopAsync()
    {
        while (!_cts.IsCancellationRequested)
        {
            try { await Task.Delay(TimeSpan.FromSeconds(PollSeconds), _cts.Token); }
            catch (OperationCanceledException) { return; }

            if (_isAway() || !_isConnected() || Environment.TickCount64 < Interlocked.Read(ref _settleUntil)) continue;
            try
            {
                foreach (var code in Sources.Select(s => s.Code).Distinct())
                    if (_monitor.GetVcp(code) is { } value) Report(code, value);   // keine Antwort: letzter Zustand bleibt
            }
            catch (Exception ex)
            {
                Log.Warn($"Monitor-Abfrage: {ex.Message}");
            }
        }
    }

    private void Report(byte code, uint value)
    {
        foreach (var (id, c, v) in Sources.Where(s => s.Code == code))
        {
            var state = value == v ? "on" : "off";
            lock (_gate)
            {
                if (_last.TryGetValue(id, out var old) && old == state) continue;
                _last[id] = state;
            }
            _send(id, state);
        }
    }

    public void Dispose() => _cts.Cancel();
}
