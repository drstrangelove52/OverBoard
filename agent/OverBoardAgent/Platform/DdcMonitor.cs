using System.Runtime.InteropServices;
using OverBoardAgent.Core;

namespace OverBoardAgent.Platform;

/// <summary>
/// Windows: Monitor über DDC/CI (dxva2) ansteuern. Gesetzt wird nur auf Monitoren, die den Code lesen können;
/// andere Monitore (Laptop-Display, Monitore ohne DDC/CI) bleiben unberührt.
/// </summary>
public sealed class DdcMonitor : IMonitorControl
{
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct PhysicalMonitor
    {
        public IntPtr Handle;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string Description;
    }

    private delegate bool MonitorEnumProc(IntPtr hMonitor, IntPtr hdc, IntPtr rect, IntPtr data);

    [DllImport("user32.dll")]
    private static extern bool EnumDisplayMonitors(IntPtr hdc, IntPtr clip, MonitorEnumProc callback, IntPtr data);

    [DllImport("dxva2.dll")]
    private static extern bool GetNumberOfPhysicalMonitorsFromHMONITOR(IntPtr hMonitor, out uint count);

    [DllImport("dxva2.dll")]
    private static extern bool GetPhysicalMonitorsFromHMONITOR(IntPtr hMonitor, uint count, [Out] PhysicalMonitor[] monitors);

    [DllImport("dxva2.dll")]
    private static extern bool DestroyPhysicalMonitors(uint count, PhysicalMonitor[] monitors);

    [DllImport("dxva2.dll")]
    private static extern bool GetVCPFeatureAndVCPFeatureReply(IntPtr handle, byte code, out uint type, out uint current, out uint max);

    [DllImport("dxva2.dll")]
    private static extern bool SetVCPFeature(IntPtr handle, byte code, uint value);

    // DDC/CI ist langsam und verträgt keine gleichzeitigen Aufrufe
    private readonly object _gate = new();

    public bool SetVcp(byte code, uint value)
    {
        lock (_gate)
        {
            var handled = 0;
            var failed = 0;
            // Direkt nach einer Umstellung (Bildformat, Eingang) synchronisiert der Monitor das Bild neu und antwortet
            // ein paar Sekunden lang nicht (Quellenwechsel bis etwa 5 s). Deshalb mehrere Versuche, bevor "kein Monitor" gemeldet wird.
            for (var attempt = 0; attempt < 15 && handled == 0; attempt++)
            {
                if (attempt > 0) Thread.Sleep(400);
                ForEachMonitor(handle =>
                {
                    if (!GetVCPFeatureAndVCPFeatureReply(handle, code, out _, out _, out _)) return;   // kennt den Code nicht
                    handled++;
                    if (!SetVCPFeature(handle, code, value))
                    {
                        failed++;
                        Log.Warn($"Monitor: Code 0x{code:X2} konnte nicht auf {value} gesetzt werden");
                    }
                });
            }
            if (handled == 0) Log.Warn($"Monitor: kein Monitor kennt den Code 0x{code:X2} (DDC/CI aus oder nicht unterstützt)");
            else Log.Info($"Monitor: Code 0x{code:X2} = {value} ({handled} Monitor(e))");
            return handled > 0 && failed == 0;
        }
    }

    public uint? GetVcp(byte code)
    {
        lock (_gate)
        {
            uint? result = null;
            ForEachMonitor(handle =>
            {
                if (result == null && GetVCPFeatureAndVCPFeatureReply(handle, code, out _, out var current, out _)) result = current;
            });
            return result;
        }
    }

    private static void ForEachMonitor(Action<IntPtr> action)
    {
        EnumDisplayMonitors(IntPtr.Zero, IntPtr.Zero, (hMonitor, _, _, _) =>
        {
            if (!GetNumberOfPhysicalMonitorsFromHMONITOR(hMonitor, out var count) || count == 0) return true;
            var monitors = new PhysicalMonitor[count];
            if (!GetPhysicalMonitorsFromHMONITOR(hMonitor, count, monitors)) return true;
            try
            {
                foreach (var m in monitors) action(m.Handle);
            }
            finally
            {
                DestroyPhysicalMonitors(count, monitors);
            }
            return true;
        }, IntPtr.Zero);
    }
}
