using System.Diagnostics;
using System.Globalization;
using System.Runtime.InteropServices;
using OverBoardAgent.Core;

namespace OverBoardAgent.Platform;

/// <summary>
/// Zusätzliche Messwerte über Windows-Leistungsindikatoren und System-APIs, alle ohne Administratorrechte:
/// GPU-Auslastung und -Speicher, Datenträger (belegt, frei, Auslastung, Tempo), CPU-Takt, Laufzeit, Akku.
/// Jeder Wert wird einzeln gemessen: fehlt ein Zähler auf diesem PC, fehlt nur dieser Wert.
/// </summary>
public sealed class PerfMetrics
{
    // ---- GPU (alle Hersteller): wie im Task-Manager die höchste Auslastung über die Engine-Arten (3D, Copy, Video …) ----
    private PerformanceCounterCategory? _gpuEngine, _gpuMemory;
    private Dictionary<string, CounterSample> _gpuPrev = [];
    private PerformanceCounter? _diskBusy, _diskRead, _diskWrite, _clock;
    private bool _initialised;

    [StructLayout(LayoutKind.Sequential)]
    private struct PowerStatus
    {
        public byte AcLineStatus, BatteryFlag, BatteryLifePercent, SystemStatusFlag;
        public int BatteryLifeTime, BatteryFullLifeTime;
    }

    [DllImport("kernel32.dll")]
    private static extern bool GetSystemPowerStatus(out PowerStatus status);

    private static string Num(double v, string format) => v.ToString(format, CultureInfo.InvariantCulture);

    private void Init()
    {
        _initialised = true;
        try { _gpuEngine = new PerformanceCounterCategory("GPU Engine"); } catch (Exception ex) { Log.Info($"Messwert GPU: {ex.Message}"); }
        try { _gpuMemory = new PerformanceCounterCategory("GPU Adapter Memory"); } catch (Exception ex) { Log.Info($"Messwert GPU-Speicher: {ex.Message}"); }
        _diskBusy = Counter("PhysicalDisk", "% Disk Time", "_Total");
        _diskRead = Counter("PhysicalDisk", "Disk Read Bytes/sec", "_Total");
        _diskWrite = Counter("PhysicalDisk", "Disk Write Bytes/sec", "_Total");
        _clock = Counter("Processor Information", "Processor Frequency", "_Total");
    }

    private static PerformanceCounter? Counter(string category, string name, string instance)
    {
        try
        {
            var c = new PerformanceCounter(category, name, instance, readOnly: true);
            c.NextValue();                                   // der erste Wert ist immer 0
            return c;
        }
        catch (Exception ex)
        {
            Log.Info($"Messwert {category}/{name}: {ex.Message}");
            return null;
        }
    }

    /// <summary>Alle Werte, die sich messen liessen (Kennung wie im Protokoll, ohne "pc:"). Wird einmal pro Sekunde gerufen.</summary>
    public Dictionary<string, string> Sample(bool slow)
    {
        if (!_initialised) Init();
        var values = new Dictionary<string, string>();

        try
        {
            if (slow && _gpuEngine != null) SampleGpu(values);
        }
        catch (Exception ex) { Log.Info($"GPU-Messung: {ex.Message}"); _gpuEngine = null; }

        try
        {
            if (slow && _gpuMemory != null) SampleGpuMemory(values);
        }
        catch (Exception ex) { Log.Info($"GPU-Speicher-Messung: {ex.Message}"); _gpuMemory = null; }

        // Datenträger-Auslastung und Tempo
        if (_diskBusy != null) Try(() => values["disk_busy"] = Math.Clamp((int)Math.Round(_diskBusy.NextValue()), 0, 100).ToString());
        if (_diskRead != null && _diskWrite != null)
            Try(() => values["disk_rw"] = $"{Num(_diskRead.NextValue() / 1_000_000.0, "0.0")} / {Num(_diskWrite.NextValue() / 1_000_000.0, "0.0")} MB/s");

        // Systemlaufwerk: belegt (Prozent) und frei
        Try(() =>
        {
            var root = Path.GetPathRoot(Environment.SystemDirectory) ?? "C:\\";
            var drive = new DriveInfo(root);
            if (!drive.IsReady) return;
            var used = 100.0 * (drive.TotalSize - drive.AvailableFreeSpace) / drive.TotalSize;
            values["disk_used"] = Math.Clamp((int)Math.Round(used), 0, 100).ToString();
            var freeGb = drive.AvailableFreeSpace / 1_073_741_824.0;
            values["disk_free"] = freeGb >= 1000 ? $"{Num(freeGb / 1024.0, "0.00")} TB" : $"{Num(freeGb, "0")} GB";
        });

        // CPU-Takt (aktuell, Mittelwert über alle Kerne)
        if (_clock != null) Try(() => values["cpu_clock"] = $"{Num(_clock.NextValue() / 1000.0, "0.00")} GHz");

        // Laufzeit seit dem Start
        var up = TimeSpan.FromMilliseconds(Environment.TickCount64);
        values["uptime"] = up.TotalDays >= 1 ? $"{(int)up.TotalDays} d {up.Hours} h" : $"{up.Hours} h {up.Minutes} min";

        // Akku (nur Geräte mit Akku)
        if (GetSystemPowerStatus(out var power) && power.BatteryLifePercent <= 100 && (power.BatteryFlag & 128) == 0)
            values["battery"] = power.BatteryLifePercent.ToString();

        return values;
    }

    private static void Try(Action action)
    {
        try { action(); }
        catch { /* Zähler fehlt oder ist gerade nicht lesbar: der Wert fehlt */ }
    }

    private void SampleGpu(Dictionary<string, string> values)
    {
        var data = _gpuEngine!.ReadCategory();
        if (!data.Contains("Utilization Percentage")) return;
        var current = new Dictionary<string, CounterSample>();
        var byType = new Dictionary<string, double>();
        foreach (InstanceData inst in data["Utilization Percentage"].Values)
        {
            current[inst.InstanceName] = inst.Sample;
            if (!_gpuPrev.TryGetValue(inst.InstanceName, out var prev)) continue;
            var value = CounterSample.Calculate(prev, inst.Sample);
            var typeAt = inst.InstanceName.LastIndexOf("engtype_", StringComparison.Ordinal);
            var type = typeAt >= 0 ? inst.InstanceName[(typeAt + 8)..] : "?";
            byType[type] = byType.GetValueOrDefault(type) + value;
        }
        _gpuPrev = current;
        if (byType.Count > 0) values["gpu"] = Math.Clamp((int)Math.Round(byType.Values.Max()), 0, 100).ToString();
    }

    private void SampleGpuMemory(Dictionary<string, string> values)
    {
        var data = _gpuMemory!.ReadCategory();
        if (!data.Contains("Dedicated Usage")) return;
        double bytes = 0;
        foreach (InstanceData inst in data["Dedicated Usage"].Values) bytes += inst.RawValue;
        values["vram"] = $"{Num(bytes / 1_073_741_824.0, "0.0")} GB";
    }
}
