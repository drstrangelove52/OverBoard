using System.IO.Ports;
using System.Text;
using System.Text.Json;

namespace OverBoardAgent.Core;

/// <summary>
/// Verbindung zum OverBoard-Gerät über USB (serielle Schnittstelle). Sucht das Gerät selbst, baut die Verbindung
/// auf (hello), hält sie mit ping/pong am Leben und verbindet bei Unterbrechung automatisch neu.
/// </summary>
public sealed class DeviceLink : IDisposable
{
    private const int PingIntervalMs = 2000;
    private const int TimeoutMs = 6000;

    private readonly string _pcName = Environment.MachineName;
    private readonly string _appVersion;
    private readonly CancellationTokenSource _cts = new();
    private readonly object _txLock = new();
    private SerialPort? _port;

    public DeviceLink(string appVersion) => _appVersion = appVersion;

    public bool IsConnected => _port != null;
    public DeviceInfo? Device { get; private set; }

    /// <summary>Verbindungen des Geräts (WLAN, Home Assistant, MQTT), vom Gerät alle paar Sekunden gemeldet. Null ohne Verbindung.</summary>
    public DeviceStatus? Status { get; private set; }

    /// <summary>Das Gerät hat einen geänderten Verbindungszustand gemeldet.</summary>
    public event Action? StatusChanged;

    /// <summary>Verbindung steht (true, mit Geräteinfo) oder ist weg (false).</summary>
    public event Action<bool, DeviceInfo?>? ConnectionChanged;
    /// <summary>Das Gerät hat eine Aktion ausgelöst (nur die Kennung).</summary>
    public event Action<string>? ActionReceived;

    public void Start() => Task.Run(() => RunAsync(_cts.Token));

    public void Send(string line)
    {
        var port = _port;
        if (port == null) return;
        if (_otaBusy && !line.StartsWith("{\"t\":\"ota_", StringComparison.Ordinal)) return;   // beim Firmware-Update ist das Gerät nur dafür da
        try
        {
            lock (_txLock) port.Write(line + "\n");
        }
        catch (Exception ex)
        {
            Log.Warn($"Senden fehlgeschlagen: {ex.Message}");
        }
    }

    // Beim Senden eines Bildes (Logo, Cover) werden Zustände zurückgehalten: Jede Zustandsmeldung lässt das Gerät die Anzeige neu zeichnen,
    // und dabei gehen Stücke des Bildes verloren (der USB-Empfang läuft über). Nach dem Bild kommt der jeweils neueste Wert.
    private readonly Dictionary<string, string> _heldStates = [];
    private int _holdStates;

    public void HoldStates(bool hold)
    {
        if (hold)
        {
            Interlocked.Increment(ref _holdStates);
            return;
        }
        if (Interlocked.Decrement(ref _holdStates) > 0) return;
        KeyValuePair<string, string>[] held;
        lock (_heldStates)
        {
            held = [.. _heldStates];
            _heldStates.Clear();
        }
        foreach (var (id, value) in held) Send(Protocol.State(id, value));
    }

    public void SendState(string id, string value)
    {
        if (Volatile.Read(ref _holdStates) > 0)
        {
            lock (_heldStates) _heldStates[id] = value;
            return;
        }
        Send(Protocol.State(id, value));
    }

    // ---- Bild (Senderlogo, Cover): das Gerät bestätigt mit img_ack, ob es das Bild übernommen hat ----

    private volatile TaskCompletionSource<bool>? _imgAck;

    /// <summary>Vor dem Senden eines Bildes aufrufen: die nächste Bestätigung des Geräts wird erwartet.</summary>
    public void ExpectImageAck() => _imgAck = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);

    /// <summary>True: Gerät hat das Bild übernommen. False: es hat es verworfen. Null: keine Antwort (ältere Firmware).</summary>
    public async Task<bool?> WaitImageAckAsync(int timeoutMs)
    {
        var ack = _imgAck;
        if (ack == null) return null;
        var done = await Task.WhenAny(ack.Task, Task.Delay(timeoutMs)).ConfigureAwait(false);
        return done == ack.Task ? ack.Task.Result : null;
    }

    private async Task RunAsync(CancellationToken ct)
    {
        while (!ct.IsCancellationRequested)
        {
            var (port, info) = TryConnect();
            if (port == null)
            {
                await SafeDelay(2000, ct);
                continue;
            }

            _port = port;
            Device = info;
            Log.Info($"Verbunden mit {port.PortName}: {info?.Device} Firmware {info?.Firmware}");
            ConnectionChanged?.Invoke(true, info);
            try
            {
                await SessionAsync(port, ct);
            }
            catch (Exception ex) when (ex is not OperationCanceledException)
            {
                Log.Warn($"Verbindung unterbrochen: {ex.Message}");
            }
            finally
            {
                _port = null;
                Device = null; Status = null;
                try { port.Close(); } catch { /* schon weg */ }
                port.Dispose();
                Log.Info("Verbindung beendet");
                ConnectionChanged?.Invoke(false, null);
            }
        }
    }

    private (SerialPort?, DeviceInfo?) TryConnect()
    {
        foreach (var name in PortFinder.Find())
        {
            SerialPort? port = null;
            try
            {
                port = new SerialPort(name, 115200)
                {
                    DtrEnable = true,          // ohne DTR sendet das Gerät nichts
                    NewLine = "\n",
                    Encoding = new UTF8Encoding(false),
                    ReadTimeout = 500,
                    WriteTimeout = 1000,
                };
                port.Open();
                port.DiscardInBuffer();
                port.Write(Protocol.Hello(_pcName, _appVersion) + "\n");

                var deadline = DateTime.UtcNow.AddMilliseconds(2500);
                while (DateTime.UtcNow < deadline)
                {
                    string line;
                    try { line = port.ReadLine(); }
                    catch (TimeoutException) { continue; }
                    var info = ParseHello(line);
                    if (info != null) return (port, info);
                }
                Log.Info($"{name}: keine hello-Antwort, ist es ein anderes Gerät?");
            }
            catch (Exception ex)
            {
                Log.Info($"{name}: {ex.Message}");
            }
            try { port?.Dispose(); } catch { /* ignorieren */ }
        }
        return (null, null);
    }

    private static DeviceInfo? ParseHello(string line)
    {
        try
        {
            using var doc = JsonDocument.Parse(line);
            var root = doc.RootElement;
            if (root.GetProperty("t").GetString() != "hello") return null;
            if (root.GetProperty("dev").GetString() != "overboard") return null;
            return new DeviceInfo("overboard",
                root.TryGetProperty("fw", out var fw) ? fw.GetString() ?? "" : "",
                root.TryGetProperty("w", out var w) ? w.GetInt32() : 0,
                root.TryGetProperty("h", out var h) ? h.GetInt32() : 0,
                root.TryGetProperty("lang", out var l) ? l.GetString() ?? "" : "",
                root.TryGetProperty("v", out var pv) && pv.ValueKind == JsonValueKind.Number ? pv.GetInt32() : 1,
                root.TryGetProperty("ota", out var ota) && ota.ValueKind == JsonValueKind.True);
        }
        catch
        {
            return null;
        }
    }

    private async Task SessionAsync(SerialPort port, CancellationToken ct)
    {
        var lastRx = DateTime.UtcNow;
        var lastPing = DateTime.MinValue;
        var reader = Task.Run(() =>
        {
            while (!ct.IsCancellationRequested && port.IsOpen)
            {
                string line;
                try { line = port.ReadLine(); }
                catch (TimeoutException) { continue; }
                lastRx = DateTime.UtcNow;
                HandleLine(line);
            }
        }, ct);

        while (!ct.IsCancellationRequested)
        {
            if (reader.IsFaulted || reader.IsCompleted) throw new IOException("Lesen beendet");
            if ((DateTime.UtcNow - lastPing).TotalMilliseconds >= PingIntervalMs)
            {
                Send(Protocol.Ping());
                lastPing = DateTime.UtcNow;
            }
            if ((DateTime.UtcNow - lastRx).TotalMilliseconds > TimeoutMs)
                throw new TimeoutException("keine Antwort vom Gerät");
            await SafeDelay(250, ct);
        }
    }

    private void HandleLine(string line)
    {
        try
        {
            using var doc = JsonDocument.Parse(line);
            var root = doc.RootElement;
            switch (root.GetProperty("t").GetString())
            {
                case "act":
                {
                    var id = root.GetProperty("id").GetString();
                    if (!string.IsNullOrEmpty(id)) ActionReceived?.Invoke(id);
                    break;
                }
                // Konfiguration vom Gerät (auf cfg_get)
                case "cfg_begin":
                    _getBuf = new byte[root.GetProperty("size").GetInt32()];
                    _getGot = 0;
                    _getCrc = root.GetProperty("crc").GetUInt32();
                    break;
                case "cfg_data":
                {
                    var off = root.GetProperty("off").GetInt32();
                    var data = Convert.FromBase64String(root.GetProperty("d").GetString() ?? "");
                    if (_getBuf != null && off == _getGot && off + data.Length <= _getBuf.Length)
                    {
                        data.CopyTo(_getBuf, off);
                        _getGot += data.Length;
                    }
                    break;
                }
                case "cfg_end":
                    if (_getBuf != null && _getGot == _getBuf.Length && Crc32.Compute(_getBuf) == _getCrc)
                        _cfgGet?.TrySetResult(Encoding.UTF8.GetString(_getBuf));
                    else
                        _cfgGet?.TrySetException(new IOException("Übertragung vom Gerät unvollständig oder beschädigt"));
                    _getBuf = null;
                    break;
                // Antworten auf eine Konfiguration, die wir senden
                case "cfg_ack":
                    _cfgAck?.TrySetResult(root.GetProperty("off").GetInt32());
                    break;
                case "cfg_result":
                {
                    var ok = root.GetProperty("ok").GetBoolean();
                    var error = root.TryGetProperty("error", out var e) ? e.GetString() : null;
                    _cfgResult?.TrySetResult((ok, error));
                    if (!ok) _cfgAck?.TrySetException(new IOException(error ?? "Das Gerät hat die Konfiguration abgelehnt"));
                    break;
                }
                case "img_ack":                         // Senderlogo/Cover: fertig übernommen (ok) oder vom Gerät verworfen
                {
                    var imgOk = root.TryGetProperty("ok", out var okEl) && okEl.GetBoolean();
                    if (!imgOk) Log.Warn($"Bild vom Gerät verworfen: {line}");        // Grund (why) und freier Speicher (psram)
                    _imgAck?.TrySetResult(imgOk);
                }
                    break;
                case "ota_ack":
                    _otaAck?.TrySetResult(root.GetProperty("off").GetInt32());
                    break;
                case "ota_result":
                {
                    var ok = root.GetProperty("ok").GetBoolean();
                    var error = root.TryGetProperty("error", out var e) ? e.GetString() : null;
                    _otaResult?.TrySetResult((ok, error));
                    if (!ok) _otaAck?.TrySetException(new IOException(error ?? "Das Gerät hat das Update abgelehnt"));
                    break;
                }
                case "creds_result":
                {
                    var ok = root.GetProperty("ok").GetBoolean();
                    var error = root.TryGetProperty("error", out var e) ? e.GetString() : null;
                    _haResult?.TrySetResult((ok, error));
                    break;
                }
                case "status":
                {
                    var status = new DeviceStatus(root.GetProperty("wifi").GetBoolean(), root.GetProperty("ha").GetBoolean(), root.GetProperty("mqtt").GetBoolean());
                    if (Status != status)
                    {
                        Status = status;
                        StatusChanged?.Invoke();
                    }
                    break;
                }
                // "pong" und "hello" brauchen nichts weiter: jede Nachricht zählt als Lebenszeichen
            }
        }
        catch (Exception ex)
        {
            Log.Warn($"Nachricht nicht lesbar: {ex.Message}");
        }
    }

    // ---- Konfiguration holen, senden, zurücksetzen --------------------------------------------

    private const int ChunkBytes = 450;                 // Rohbytes je Stück (Base64 ergibt 600 Zeichen)
    private const int MaxConfigBytes = 48 * 1024;

    private TaskCompletionSource<string>? _cfgGet;
    private byte[]? _getBuf;
    private int _getGot;
    private uint _getCrc;
    private TaskCompletionSource<int>? _cfgAck;
    private TaskCompletionSource<(bool Ok, string? Error)>? _cfgResult;

    private TaskCompletionSource<(bool Ok, string? Error)>? _haResult;

    /// <summary>Überträgt Zugangsdaten (WLAN, Home Assistant, MQTT) ans Gerät, das sie im Flash speichert. <paramref name="line"/> ist die creds_set-Nachricht.</summary>
    public async Task<(bool Ok, string? Error)> SendCredentialsAsync(string line, CancellationToken ct = default)
    {
        if (!IsConnected) return (false, "Kein Gerät verbunden");
        if (Encoding.UTF8.GetByteCount(line) > 1000) return (false, "Zugangsdaten zu lang");
        var tcs = new TaskCompletionSource<(bool Ok, string? Error)>(TaskCreationOptions.RunContinuationsAsynchronously);
        _haResult = tcs;
        Send(line);
        try { return await WaitAsync(tcs.Task, 10000, ct); }
        catch (TimeoutException ex) { return (false, ex.Message); }
    }

    private static async Task<T> WaitAsync<T>(Task<T> task, int timeoutMs, CancellationToken ct)
    {
        var winner = await Task.WhenAny(task, Task.Delay(timeoutMs, ct));
        if (winner != task) throw new TimeoutException("keine Antwort vom Gerät");
        return await task;
    }

    /// <summary>Holt die aktuelle Konfiguration (JSON) vom Gerät.</summary>
    public async Task<string> GetConfigAsync(CancellationToken ct = default)
    {
        if (!IsConnected) throw new InvalidOperationException("Kein Gerät verbunden");
        var tcs = new TaskCompletionSource<string>(TaskCreationOptions.RunContinuationsAsynchronously);
        _cfgGet = tcs;
        _getBuf = null;
        Send("{\"t\":\"cfg_get\"}");
        return await WaitAsync(tcs.Task, 8000, ct);
    }

    private async Task SendWaitAckAsync(string line, int expectedOffset, CancellationToken ct)
    {
        var ack = new TaskCompletionSource<int>(TaskCreationOptions.RunContinuationsAsynchronously);
        _cfgAck = ack;
        Send(line);
        var offset = await WaitAsync(ack.Task, 3000, ct);
        if (offset != expectedOffset) throw new IOException($"Unerwartete Bestätigung ({offset} statt {expectedOffset})");
    }

    /// <summary>
    /// Sendet eine Konfiguration (JSON) in Stücken mit Bestätigung je Stück. Das Gerät prüft sie, speichert sie
    /// und wendet sie an. Gibt Ok=false mit dem Fehlertext des Geräts zurück, wenn es sie ablehnt.
    /// </summary>
    public async Task<(bool Ok, string? Error)> SetConfigAsync(string json, CancellationToken ct = default)
    {
        if (!IsConnected) throw new InvalidOperationException("Kein Gerät verbunden");
        var bytes = Encoding.UTF8.GetBytes(json);
        if (bytes.Length > MaxConfigBytes) return (false, $"Konfiguration zu gross ({bytes.Length} Bytes, höchstens {MaxConfigBytes})");

        var result = new TaskCompletionSource<(bool Ok, string? Error)>(TaskCreationOptions.RunContinuationsAsynchronously);
        _cfgResult = result;
        try
        {
            await SendWaitAckAsync($"{{\"t\":\"cfg_begin\",\"size\":{bytes.Length},\"crc\":{Crc32.Compute(bytes)}}}", 0, ct);
            for (var offset = 0; offset < bytes.Length; offset += ChunkBytes)
            {
                var n = Math.Min(ChunkBytes, bytes.Length - offset);
                var b64 = Convert.ToBase64String(bytes, offset, n);
                await SendWaitAckAsync($"{{\"t\":\"cfg_data\",\"off\":{offset},\"d\":\"{b64}\"}}", offset + n, ct);
            }
            Send("{\"t\":\"cfg_end\"}");
            return await WaitAsync(result.Task, 15000, ct);
        }
        catch (IOException ex)
        {
            return (false, ex.Message);
        }
        catch (TimeoutException ex)
        {
            return (false, ex.Message);
        }
    }

    // ---- Firmware-Update per USB ----------------------------------------------------------------

    private const int OtaChunkBytes = 600;              // Rohbytes je Stück (Base64 800 Zeichen, bleibt unter der Zeilengrenze von 1024)
    private volatile bool _otaBusy;
    private TaskCompletionSource<int>? _otaAck;

    private TaskCompletionSource<(bool Ok, string? Error)>? _otaResult;

    /// <summary>
    /// Überträgt ein Firmware-Abbild (overboard.bin) in den freien Programmplatz des Geräts, das danach neu startet.
    /// Meldet sich die neue Firmware nicht beim Programm, kehrt das Gerät von selbst zur alten zurück.
    /// <paramref name="progress"/> bekommt 0 bis 100.
    /// </summary>
    public async Task<(bool Ok, string? Error)> UpdateFirmwareAsync(byte[] image, IProgress<int>? progress = null, CancellationToken ct = default)
    {
        if (!IsConnected) return (false, "Kein Gerät verbunden");
        if (Device is { Ota: false }) return (false, "Diese Firmware kann nicht per USB aktualisiert werden (erst einmal über UART installieren)");
        var sha = Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(image)).ToLowerInvariant();
        var result = new TaskCompletionSource<(bool Ok, string? Error)>(TaskCreationOptions.RunContinuationsAsynchronously);
        _otaResult = result;
        _otaBusy = true;
        try
        {
            await OtaStepAsync($"{{\"t\":\"ota_begin\",\"size\":{image.Length},\"sha\":\"{sha}\"}}", 0, 8000, ct);
            for (var offset = 0; offset < image.Length; offset += OtaChunkBytes)
            {
                var n = Math.Min(OtaChunkBytes, image.Length - offset);
                var b64 = Convert.ToBase64String(image, offset, n);
                await OtaStepAsync($"{{\"t\":\"ota_data\",\"off\":{offset},\"d\":\"{b64}\"}}", offset + n, 5000, ct);
                progress?.Report((int)((long)(offset + n) * 100 / image.Length));
            }
            Send("{\"t\":\"ota_end\"}");
            return await WaitAsync(result.Task, 20000, ct);
        }
        catch (Exception ex) when (ex is IOException or TimeoutException)
        {
            Send("{\"t\":\"ota_abort\"}");
            return (false, ex.Message);
        }
        finally
        {
            _otaBusy = false;
        }
    }

    private async Task OtaStepAsync(string line, int expectedOffset, int timeoutMs, CancellationToken ct)
    {
        var ack = new TaskCompletionSource<int>(TaskCreationOptions.RunContinuationsAsynchronously);
        _otaAck = ack;
        Send(line);
        var offset = await WaitAsync(ack.Task, timeoutMs, ct);
        if (offset != expectedOffset) throw new IOException($"Unerwartete Bestätigung ({offset} statt {expectedOffset})");
    }

    /// <summary>Setzt die Konfiguration des Geräts auf die eingebaute Standardkonfiguration zurück.</summary>
    public async Task<(bool Ok, string? Error)> ResetConfigAsync(CancellationToken ct = default)
    {
        if (!IsConnected) throw new InvalidOperationException("Kein Gerät verbunden");
        var result = new TaskCompletionSource<(bool Ok, string? Error)>(TaskCreationOptions.RunContinuationsAsynchronously);
        _cfgResult = result;
        Send("{\"t\":\"cfg_reset\"}");
        try { return await WaitAsync(result.Task, 15000, ct); }
        catch (TimeoutException ex) { return (false, ex.Message); }
    }

    private static async Task SafeDelay(int ms, CancellationToken ct)
    {
        try { await Task.Delay(ms, ct); }
        catch (OperationCanceledException) { /* beim Beenden */ }
    }

    public void Dispose()
    {
        _cts.Cancel();
        try { _port?.Close(); } catch { /* ignorieren */ }
        _cts.Dispose();
    }
}
