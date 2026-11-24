namespace OverBoardAgent.Editor;

/// <summary>Farben in der Konfiguration: "#RRGGBB" (fehlt oder leer: Akzentfarbe des Designs).</summary>
public static class ColorText
{
    /// <summary>Leer oder fehlend ist gültig (Akzentfarbe), sonst genau #RRGGBB.</summary>
    public static bool IsValid(string? text)
    {
        if (string.IsNullOrEmpty(text)) return true;
        return text.Length == 7 && text[0] == '#' && text.Skip(1).All(Uri.IsHexDigit);
    }

    /// <summary>Gross geschrieben, leere Texte werden zu null.</summary>
    public static string? Normalize(string? text)
    {
        text = text?.Trim();
        return string.IsNullOrEmpty(text) ? null : text.ToUpperInvariant();
    }

    /// <summary>Zahl 0xRRGGBB, oder null wenn nicht gesetzt/ungültig.</summary>
    public static uint? Parse(string? text) =>
        IsValid(text) && !string.IsNullOrEmpty(text) ? Convert.ToUInt32(text[1..], 16) : null;
}
