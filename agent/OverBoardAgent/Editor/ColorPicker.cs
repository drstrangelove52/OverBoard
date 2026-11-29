using Avalonia;
using Avalonia.Controls;
using Avalonia.Layout;
using Avalonia.Media;

namespace OverBoardAgent.Editor;

/// <summary>
/// Farbwahl für Kacheln, Seiten und Ruhemodus-Werte: Farbfelder, "Standard" (Akzentfarbe des Designs) und Hex-Eingabe.
/// Meldet nur gültige Farben (#RRGGBB) oder null für Standard.
/// </summary>
public sealed class ColorPicker : StackPanel
{
    /// <summary>Kräftige Farben, die auf dunklem Grund gut stehen (die Farben der Entwürfe zuerst).</summary>
    public static readonly string[] Palette =
    [
        "#FFC857", "#FFB300", "#FF8A65", "#EF5350", "#F48FB1", "#BA68C8",
        "#7C9BFF", "#64B5F6", "#4DD0E1", "#4DB6AC", "#6FD98A", "#B0BEC5",
    ];

    private readonly TextBox _hex = new() { Watermark = "#RRGGBB", Width = 110, MaxLength = 7 };
    private readonly Button _default = new();
    private readonly Action<string?> _changed;
    private bool _quiet;

    public ColorPicker(Action<string?> changed)
    {
        _changed = changed;
        Spacing = 6;
        var swatches = new WrapPanel();
        foreach (var hex in Palette)
        {
            var b = new Button
            {
                Width = 26, Height = 26, Margin = new Thickness(0, 0, 6, 6), Padding = new Thickness(0),
                CornerRadius = new CornerRadius(6), Background = new SolidColorBrush(Color.Parse(hex)),
            };
            ToolTip.SetTip(b, hex);
            var value = hex;
            b.Click += (_, _) => { Set(value); _changed(value); };
            swatches.Children.Add(b);
        }
        Children.Add(swatches);
        var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
        row.Children.Add(_hex);
        row.Children.Add(_default);
        Children.Add(row);
        _default.Click += (_, _) => { Set(null); _changed(null); };
        _hex.TextChanged += (_, _) =>
        {
            if (_quiet) return;
            var text = _hex.Text?.Trim() ?? "";
            if (text.Length == 0) _changed(null);
            else if (ColorText.IsValid(text)) _changed(ColorText.Normalize(text));
        };
    }

    public void SetLabels(string defaultText) => _default.Content = defaultText;

    /// <summary>Aktuell eingetragene Farbe (#RRGGBB) oder null für Standard.</summary>
    public string? Value => ColorText.IsValid(_hex.Text?.Trim()) ? ColorText.Normalize(_hex.Text) : null;

    /// <summary>Anzeige setzen, ohne eine Änderung zu melden.</summary>
    public void Set(string? color)
    {
        _quiet = true;
        try { _hex.Text = color ?? ""; }
        finally { _quiet = false; }
    }
}
