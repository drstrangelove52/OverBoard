using Avalonia;
using Avalonia.Controls;
using Avalonia.Layout;
using Avalonia.Media;
using Avalonia.Platform.Storage;
using OverBoardAgent.Core;
using OverBoardAgent.Platform;

namespace OverBoardAgent;

/// <summary>Dialog zum Anlegen und Bearbeiten einer Aktion. Gibt die gespeicherte Aktion zurück, bei Abbruch null.</summary>
public partial class ActionEditWindow : Window
{
    private readonly ActionStore _store;
    private readonly string? _originalId;
    private bool _idEditedByUser;
    private List<MacroStep> _steps = [];
    private readonly IReadOnlyList<(string Id, string Label)> _pcChoices;
    private IReadOnlyList<string> _entities = HaClient.Cached?.Select(e => e.Id).ToList() ?? [];

    private static string L(string de, string en) => Strings.Language == "en" ? en : de;

    public ActionEditWindow() : this(new ActionStore(), null) { }

    /// <param name="idLocked">Die Kennung wird auf Kacheln verwendet und darf nicht geändert werden (sonst zeigen die Kacheln ins Leere).</param>
    /// <param name="template">Nur bei einer neuen Aktion: Werte einer bestehenden Aktion übernehmen (Duplizieren).</param>
    /// <param name="pcChoices">Aktionen, die ein Makro aufrufen kann (Kennung ohne "pc:", Beschriftung).</param>
    public ActionEditWindow(ActionStore store, UserAction? existing, bool idLocked = false, UserAction? template = null,
        IReadOnlyList<(string Id, string Label)>? pcChoices = null)
    {
        InitializeComponent();
        _store = store;
        _pcChoices = pcChoices ?? [];
        _originalId = existing?.Id;

        Title = Strings.Get(existing == null ? "edit.title.new" : "edit.title.edit");
        NameLabel.Text = Strings.Get("edit.name");
        IdLabel.Text = Strings.Get("edit.id");
        KindLabel.Text = Strings.Get("edit.kind");
        TargetLabel.Text = Strings.Get("edit.target");
        TargetHint.Text = Strings.Get("edit.target.hint");
        BrowseButton.Content = Strings.Get("edit.browse");
        ArgsLabel.Text = Strings.Get("edit.args");
        KeysLabel.Text = Strings.Get("edit.keys");
        KeysHint.Text = Strings.Get("edit.keys.hint");
        SaveButton.Content = Strings.Get("edit.save");
        CancelButton.Content = Strings.Get("edit.cancel");

        KindBox.Items.Add(Strings.Get("edit.kind.open"));
        KindBox.Items.Add(Strings.Get("edit.kind.keys"));
        KindBox.Items.Add(L("Makro (mehrere Schritte nacheinander)", "Macro (several steps in a row)"));
        KindBox.SelectionChanged += (_, _) => UpdateKindPanels();

        if (existing != null)
        {
            NameBox.Text = existing.Name;
            IdBox.Text = existing.Id;
            _idEditedByUser = true;
            KindBox.SelectedIndex = KindIndex(existing.Kind);
            _steps = existing.Steps.Select(x => x.Clone()).ToList();
            TargetBox.Text = existing.Target;
            ArgsBox.Text = existing.Arguments;
            KeysBox.Text = existing.Keys;
        }
        else if (template != null)
        {
            // Kopie: alles übernehmen, Name mit Zusatz, eine freie Kennung (beim Ändern des Namens folgt sie nicht mehr)
            NameBox.Text = template.Name + Strings.Get("win.copy.suffix");
            IdBox.Text = store.FreeCopyId(template.Id);
            _idEditedByUser = true;
            KindBox.SelectedIndex = KindIndex(template.Kind);
            _steps = template.Steps.Select(x => x.Clone()).ToList();
            TargetBox.Text = template.Target;
            ArgsBox.Text = template.Arguments;
            KeysBox.Text = template.Keys;
        }
        else
        {
            KindBox.SelectedIndex = 0;
        }
        UpdateKindPanels();
        if (idLocked)
        {
            IdBox.IsEnabled = false;
            IdLabel.Text += "  " + Strings.Get("edit.id.locked");
        }

        // Die Kennung folgt dem Namen, bis sie von Hand geändert wird
        NameBox.TextChanged += (_, _) =>
        {
            if (!_idEditedByUser) IdBox.Text = ActionStore.SuggestId(NameBox.Text ?? "");
        };
        IdBox.TextChanged += (_, _) =>
        {
            if (IdBox.IsFocused) _idEditedByUser = true;
        };

        BrowseButton.Click += async (_, _) => await BrowseAsync();
        CancelButton.Click += (_, _) => Close(null);
        SaveButton.Click += (_, _) => Save();
    }

    private static int KindIndex(ActionKind kind) => kind switch { ActionKind.Keys => 1, ActionKind.Macro => 2, _ => 0 };

    private void UpdateKindPanels()
    {
        var index = KindBox.SelectedIndex;
        OpenPanel.IsVisible = index is 0 or -1;
        KeysPanel.IsVisible = index == 1;
        MacroPanel.IsVisible = index == 2;
        if (index == 2) BuildMacroPanel();
    }

    // ---- Makro-Schritte --------------------------------------------------------------------------

    private async Task LoadEntitiesAsync()
    {
        if (_entities.Count > 0 || string.IsNullOrWhiteSpace(Settings.HaUrl) || string.IsNullOrWhiteSpace(Settings.HaToken)) return;
        var (list, _) = await HaClient.FetchAsync(Settings.HaUrl, Settings.HaToken);
        if (list == null) return;
        _entities = list.Select(e => e.Id).Where(id => id.Split('.')[0] is "light" or "switch" or "fan" or "cover" or "media_player" or "scene" or "script" or "input_boolean" or "climate").ToList();
        if (MacroPanel.IsVisible) BuildMacroPanel();
    }

    private void BuildMacroPanel()
    {
        MacroPanel.Children.Clear();
        MacroPanel.Children.Add(new TextBlock
        {
            Text = L("Die Schritte laufen nacheinander, wenn die Taste gedrückt wird. Ein Schritt kann eine PC-Aktion (auch ein anderes Makro), "
                     + "eine Home-Assistant-Entität oder eine Pause sein.",
                     "The steps run one after another when the button is pressed. A step can be a PC action (also another macro), "
                     + "a Home Assistant entity or a pause."),
            FontSize = 12, Opacity = 0.65, TextWrapping = TextWrapping.Wrap,
        });

        var rows = new StackPanel { Spacing = 6 };
        for (var i = 0; i < _steps.Count; i++) rows.Children.Add(StepRow(i));
        if (_steps.Count == 0)
            rows.Children.Add(new TextBlock { Text = L("Noch keine Schritte.", "No steps yet."), Opacity = 0.55, Margin = new Thickness(0, 4) });
        MacroPanel.Children.Add(new ScrollViewer { Content = rows, MaxHeight = 360 });

        var add = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
        add.Children.Add(AddButton(L("+ PC-Aktion", "+ PC action"), () => new MacroStep { Type = "pc", Action = _pcChoices.FirstOrDefault().Id ?? "" }));
        add.Children.Add(AddButton(L("+ Home Assistant", "+ Home Assistant"), () => new MacroStep { Type = "ha", Service = "toggle" }));
        add.Children.Add(AddButton(L("+ Warten", "+ Wait"), () => new MacroStep { Type = "wait", Ms = 500 }));
        MacroPanel.Children.Add(add);
        _ = LoadEntitiesAsync();
    }

    private Button AddButton(string text, Func<MacroStep> create)
    {
        var b = new Button { Content = text };
        b.Click += (_, _) => { _steps.Add(create()); BuildMacroPanel(); };
        return b;
    }

    private Control StepRow(int index)
    {
        var step = _steps[index];
        var grid = new Grid { ColumnDefinitions = new ColumnDefinitions("28,*,Auto"), ColumnSpacing = 8 };
        grid.Children.Add(new TextBlock { Text = (index + 1) + ".", VerticalAlignment = VerticalAlignment.Center, Opacity = 0.7 });

        Control body;
        switch (step.Type)
        {
            case "ha":
            {
                var panel = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 6 };
                var entity = new AutoCompleteBox
                {
                    Text = step.Entity, ItemsSource = _entities, FilterMode = AutoCompleteFilterMode.Contains, MinimumPrefixLength = 1,
                    Width = 230, Watermark = "light.burotisch", MaxDropDownHeight = 260,
                };
                var service = new ComboBox { Width = 130 };
                service.Items.Add(L("Umschalten", "Toggle"));
                service.Items.Add(L("Einschalten", "Turn on"));
                service.Items.Add(L("Ausschalten", "Turn off"));
                service.SelectedIndex = step.Service switch { "turn_on" => 1, "turn_off" => 2, _ => 0 };
                var bright = new NumericUpDown { Minimum = 0, Maximum = 100, Increment = 10, FormatString = "0", Width = 120, Value = step.Brightness ?? 0 };
                ToolTip.SetTip(bright, L("Helligkeit in % beim Einschalten eines Lichts (0 = unverändert)", "Brightness in % when turning on a light (0 = unchanged)"));
                void UpdateBright() => bright.IsVisible = (entity.Text ?? "").StartsWith("light.", StringComparison.Ordinal) && service.SelectedIndex == 1;
                entity.TextChanged += (_, _) => { step.Entity = (entity.Text ?? "").Trim(); UpdateBright(); };
                service.SelectionChanged += (_, _) => { step.Service = service.SelectedIndex switch { 1 => "turn_on", 2 => "turn_off", _ => "toggle" }; UpdateBright(); };
                bright.ValueChanged += (_, _) => step.Brightness = bright.Value is { } v && v > 0 ? (int)v : null;
                UpdateBright();
                panel.Children.Add(new TextBlock { Text = "HA", VerticalAlignment = VerticalAlignment.Center, Width = 40, Opacity = 0.7 });
                panel.Children.Add(entity);
                panel.Children.Add(service);
                panel.Children.Add(bright);
                body = panel;
                break;
            }
            case "wait":
            {
                var panel = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 6 };
                var seconds = new NumericUpDown { Minimum = 0.1m, Maximum = 60, Increment = 0.5m, FormatString = "0.0", Width = 140, Value = step.Ms / 1000m };
                seconds.ValueChanged += (_, _) => step.Ms = (int)Math.Round((seconds.Value ?? 0.5m) * 1000);
                panel.Children.Add(new TextBlock { Text = L("Warten", "Wait"), VerticalAlignment = VerticalAlignment.Center, Width = 40, Opacity = 0.7 });
                panel.Children.Add(seconds);
                panel.Children.Add(new TextBlock { Text = L("Sekunden", "seconds"), VerticalAlignment = VerticalAlignment.Center, Opacity = 0.7 });
                body = panel;
                break;
            }
            default:
            {
                var panel = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 6 };
                var box = new ComboBox { Width = 400, MaxDropDownHeight = 360 };
                foreach (var (_, label) in _pcChoices) box.Items.Add(label);
                var known = _pcChoices.Select(c => c.Id).ToList();
                if (step.Action.Length > 0 && !known.Contains(step.Action)) { box.Items.Add(step.Action + " (?)"); known.Add(step.Action); }
                box.SelectedIndex = known.IndexOf(step.Action);
                box.SelectionChanged += (_, _) => { if (box.SelectedIndex >= 0) step.Action = known[box.SelectedIndex]; };
                panel.Children.Add(new TextBlock { Text = "PC", VerticalAlignment = VerticalAlignment.Center, Width = 40, Opacity = 0.7 });
                panel.Children.Add(box);
                body = panel;
                break;
            }
        }
        Grid.SetColumn(body, 1);
        grid.Children.Add(body);

        var tools = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 4 };
        tools.Children.Add(ToolButton("↑", index > 0, () => (_steps[index - 1], _steps[index]) = (_steps[index], _steps[index - 1])));
        tools.Children.Add(ToolButton("↓", index < _steps.Count - 1, () => (_steps[index + 1], _steps[index]) = (_steps[index], _steps[index + 1])));
        tools.Children.Add(ToolButton("✕", true, () => _steps.RemoveAt(index)));
        Grid.SetColumn(tools, 2);
        grid.Children.Add(tools);
        return grid;
    }

    private Button ToolButton(string text, bool enabled, Action apply)
    {
        var b = new Button { Content = text, IsEnabled = enabled, MinWidth = 32, Padding = new Thickness(6, 2) };
        b.Click += (_, _) => { apply(); BuildMacroPanel(); };
        return b;
    }

    private async Task BrowseAsync()
    {
        var files = await StorageProvider.OpenFilePickerAsync(new FilePickerOpenOptions { AllowMultiple = false });
        if (files.Count > 0) TargetBox.Text = files[0].TryGetLocalPath() ?? files[0].Path.ToString();
    }

    private void Fail(string text)
    {
        ErrorText.Text = text;
        ErrorText.IsVisible = true;
    }

    private void Save()
    {
        var name = (NameBox.Text ?? "").Trim();
        var id = (IdBox.Text ?? "").Trim();
        var kind = KindBox.SelectedIndex switch { 1 => ActionKind.Keys, 2 => ActionKind.Macro, _ => ActionKind.Open };
        var target = (TargetBox.Text ?? "").Trim().Trim('"');   // Anführungszeichen um den Pfad sind unnötig
        var keys = (KeysBox.Text ?? "").Trim();

        if (name.Length == 0) { Fail(Strings.Get("err.name")); return; }
        if (!ActionStore.IsValidId(id)) { Fail(Strings.Get("err.id.invalid")); return; }
        if (ActionStore.IsReserved(id)) { Fail(Strings.Get("err.id.reserved")); return; }
        if (id != _originalId && _store.Find(id) != null) { Fail(Strings.Get("err.id.exists")); return; }
        if (kind == ActionKind.Open && target.Length == 0) { Fail(Strings.Get("err.target")); return; }
        if (kind == ActionKind.Macro)
        {
            if (_steps.Count == 0) { Fail(L("Ein Makro braucht mindestens einen Schritt.", "A macro needs at least one step.")); return; }
            for (var i = 0; i < _steps.Count; i++)
            {
                var st = _steps[i];
                var where = L($"Schritt {i + 1}: ", $"Step {i + 1}: ");
                if (st.Type == "pc" && st.Action.Length == 0) { Fail(where + L("keine Aktion gewählt.", "no action chosen.")); return; }
                if (st.Type == "pc" && st.Action == id) { Fail(where + L("ein Makro kann sich nicht selbst aufrufen.", "a macro cannot call itself.")); return; }
                if (st.Type == "ha" && (st.Entity.IndexOf('.') <= 0 || st.Entity.Contains(' '))) { Fail(where + L("Entität fehlt oder ist ungültig (z. B. light.burotisch).", "entity missing or invalid (e.g. light.office).")); return; }
                if (st.Type == "wait" && st.Ms <= 0) { Fail(where + L("die Pause muss länger als 0 sein.", "the pause must be longer than 0.")); return; }
            }
        }
        if (kind == ActionKind.Keys)
        {
            if (KeySender.Parse(keys, out var error) == null) { Fail(Strings.Format("err.keys", error ?? "")); return; }
        }

        var action = new UserAction
        {
            Id = id,
            Name = name,
            Kind = kind,
            Target = kind == ActionKind.Open ? target : "",
            Arguments = kind == ActionKind.Open ? (ArgsBox.Text ?? "").Trim() : "",
            Keys = kind == ActionKind.Keys ? keys : "",
            Steps = kind == ActionKind.Macro ? _steps.Select(x => x.Clone()).ToList() : [],
        };
        _store.Save(action, _originalId);
        Close(action);
    }
}
