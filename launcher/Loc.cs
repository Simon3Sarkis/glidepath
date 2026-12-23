using System.Globalization;
using System.IO;
using System.Reflection;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Data;
using System.Windows.Documents;

namespace GlidepathManager;

/// <summary>
/// GLIDEPATH 0.7.2: the app in other languages. Translations are keyed by the English text itself
/// (Assets\lang\&lt;code&gt;.json, embedded), so the code and XAML keep plain English.
///   • XAML text is translated as each element loads (one class handler for every FrameworkElement).
///   • Text set from code goes through <see cref="T"/>; text built with $"..{x}.." is matched against
///     templates ("Update to v{0}") and its pieces are translated too.
/// Missing translations show the English text.
/// </summary>
public static class Loc
{
    public sealed record Language(string Code, string Name);

    public static readonly Language[] Languages =
    {
        new("en", "English"),
        new("de", "Deutsch"),
        new("es", "Español"),
        new("fr", "Français"),
        new("pt-BR", "Português (Brasil)"),
        new("ru", "Русский"),
        new("ja", "日本語"),
        new("ko", "한국어"),
        new("zh-Hans", "简体中文"),
    };

    public static string Current { get; private set; } = "en";
    public static bool IsEnglish => Current == "en";

    /// <summary>The culture dates are shown in (the app's language, not only Windows').</summary>
    public static CultureInfo Culture { get; private set; } = CultureInfo.CurrentCulture;

    /// <summary>"Wednesday 9 December, 00:07" in the app's language; short = "Wed 9 Dec"; time = add the time of day.</summary>
    public static string Date(DateTime d, bool shortForm = false, bool time = true)
    {
        var c = Culture;
        string md = c.DateTimeFormat.MonthDayPattern;            // "d MMMM", "MMMM d", "M月d日", "MMMM d일"
        if (shortForm) md = md.Replace("MMMM", "MMM");
        string s = d.ToString(shortForm ? "ddd" : "dddd", c) + " " + d.ToString(md, c);
        return time ? s + ", " + d.ToString(c.DateTimeFormat.ShortTimePattern, c) : s;
    }

    static Dictionary<string, string> _map = new(StringComparer.Ordinal);
    static List<Template> _templates = new();
    static List<Block> _blocks = new();
    // what T gave before: a window asks again for all its texts at every change of its layout
    static readonly System.Collections.Concurrent.ConcurrentDictionary<string, string> _done = new(StringComparer.Ordinal);
    static bool _cjk;

    sealed record Template(string Key, string Translation, string[] Literals, Regex Pattern, int LiteralLength);
    /// <summary>A text with line breaks in it: how many lines, what its first line begins with, its template when it has {0} pieces.</summary>
    sealed record Block(string Key, string Translation, int Lines, string Start, Template? Template);

    /// <summary>"auto" or empty = the Windows display language when the app has it, else English.</summary>
    public static string Resolve(string? setting)
    {
        if (!string.IsNullOrWhiteSpace(setting) && setting != "auto" && Languages.Any(l => l.Code == setting)) return setting;
        var ui = CultureInfo.CurrentUICulture;
        if (ui.Name.StartsWith("zh", StringComparison.OrdinalIgnoreCase))
            return ui.Name.Contains("Hant") || ui.Name.EndsWith("TW") || ui.Name.EndsWith("HK") ? "en" : "zh-Hans";
        if (ui.Name.StartsWith("pt", StringComparison.OrdinalIgnoreCase)) return "pt-BR";
        var two = ui.TwoLetterISOLanguageName;
        return Languages.Any(l => l.Code == two) ? two : "en";
    }

    public static void Init(string? setting)
    {
        Current = Resolve(setting);
        _cjk = Current is "ja" or "zh-Hans";
        _map = new(StringComparer.Ordinal);
        _templates = new();
        _blocks = new();
        _done.Clear();
        if (Current != "en")
        {
            try { Load(Current); }
            catch { _map.Clear(); }
            try
            {
                var culture = CultureInfo.GetCultureInfo(Current);
                CultureInfo.DefaultThreadCurrentUICulture = culture;
                Thread.CurrentThread.CurrentUICulture = culture;
            }
            catch { }
        }
        // dates follow the app's language; Windows' own regional format when it's the same language
        try
        {
            var lang = CultureInfo.GetCultureInfo(Current);
            Culture = CultureInfo.CurrentCulture.TwoLetterISOLanguageName == lang.TwoLetterISOLanguageName ? CultureInfo.CurrentCulture : lang;
        }
        catch { Culture = CultureInfo.CurrentCulture; }
        // texts used inside control templates (the On/Off of the switches)
        Application.Current.Resources["Loc.On"] = T("On");
        Application.Current.Resources["Loc.Off"] = T("Off");
        // menus live in their own popup windows
        EventManager.RegisterClassHandler(typeof(ContextMenu), ContextMenu.OpenedEvent, new RoutedEventHandler((s, _) => { if (s is ContextMenu m) ApplyTree(m); }));
    }

    static void Load(string code)
    {
        var asm = Assembly.GetExecutingAssembly();
        var opts = new JsonSerializerOptions { AllowTrailingCommas = true, ReadCommentHandling = JsonCommentHandling.Skip };
        // lang.en.json lists every English text; translations are keyed by Id(english) (tools\extract_strings.py)
        var english = new Dictionary<string, string>(StringComparer.Ordinal);
        using (var st = asm.GetManifestResourceStream("lang.en.json"))
            if (st != null)
                foreach (var en in JsonSerializer.Deserialize<List<string>>(st, opts) ?? new())
                    english.TryAdd(Id(en), en);
        void Add(Dictionary<string, string>? d)
        {
            if (d == null) return;
            foreach (var (k, v) in d)
                if (!string.IsNullOrEmpty(v)) _map[english.TryGetValue(k, out var en) ? en : k] = v;
        }
        // a language can be split over several files: lang.ko.1.json, lang.ko.2.json, ...
        foreach (var name in asm.GetManifestResourceNames()
                                .Where(n => n.StartsWith($"lang.{code}.", StringComparison.Ordinal) && n.EndsWith(".json"))
                                .OrderBy(n => n, StringComparer.Ordinal))
        {
            using var st = asm.GetManifestResourceStream(name)!;
            Add(JsonSerializer.Deserialize<Dictionary<string, string>>(st, opts));
        }
        // a translation file beside the exe (lang\ko.json, same format) wins: lets players fix or add translations
        string extra = Path.Combine(AppContext.BaseDirectory, "lang", code + ".json");
        if (File.Exists(extra))
            Add(JsonSerializer.Deserialize<Dictionary<string, string>>(File.ReadAllText(extra), opts));
        // Many texts are pieces that code puts together: "Couldn't save the settings: " + the reason, or a question + "\n\n" +
        // more. Splitting such a whole into lines and sentences drops the spaces and line breaks at the edges, so each
        // piece is known without them too.
        foreach (var (k, v) in _map.ToList())
            if (k.Trim() is { Length: > 1 } bare && bare.Length != k.Length && bare.Any(char.IsLetter)) _map.TryAdd(bare, v.Trim());
        foreach (var (k, v) in _map)
        {
            var tp = MakeTemplate(k, v);
            if (tp != null) _templates.Add(tp);
            if (k.Contains('\n') && k.Length == k.Trim().Length)
                _blocks.Add(new Block(k, v, k.Count(c => c == '\n') + 1, (tp?.Literals[0] ?? k).Split('\n')[0], tp));
        }
        _templates = _templates.OrderByDescending(t => t.LiteralLength).ThenByDescending(t => t.Key.Length).ToList();   // "Run {0}: {1}" before "Run {0}"
        _blocks = _blocks.OrderByDescending(b => b.Lines).ThenByDescending(b => b.Key.Length).ToList();
    }

    static Template? MakeTemplate(string k, string v)
    {
        if (!Regex.IsMatch(k, @"\{\d+\}")) return null;
        var lits = Regex.Split(k, @"\{\d+\}");
        int litLen = lits.Sum(l => l.Count(char.IsLetter));
        if (litLen < 3 || k == "{0} and {1}") return null;   // "{0} {1}" would match everything, the other one "Ratchet and Clank"
        // a piece can be empty in the long texts with line breaks ("…from the game's folder.{1}")
        string piece = k.Contains('\n') ? "(.*?)" : "(.+?)";
        var sb = new StringBuilder("^");
        foreach (var p in Regex.Split(k, @"(\{\d+\})"))
            sb.Append(Regex.IsMatch(p, @"^\{\d+\}$") ? piece : Regex.Escape(p));
        sb.Append('$');
        return new Template(k, v, lits, new Regex(sb.ToString(), RegexOptions.Singleline | RegexOptions.CultureInvariant, TimeSpan.FromMilliseconds(50)), litLen);
    }

    /// <summary>A text's id in the translation files: the first 10 hex digits of the SHA-1 of the English text.</summary>
    public static string Id(string english) =>
        Convert.ToHexString(System.Security.Cryptography.SHA1.HashData(Encoding.UTF8.GetBytes(english)))[..10].ToLowerInvariant();

    /// <summary>The text in the app's language (English when there's no translation).</summary>
    public static string T(string? en)
    {
        if (string.IsNullOrEmpty(en) || _map.Count == 0) return en ?? "";
        if (_map.TryGetValue(en, out var known) || _done.TryGetValue(en, out known)) return known;
        if (_done.Count > 5000) _done.Clear();
        return _done[en] = Translate(en, 0);
    }

    /// <summary>Texts in the app's language, one after the other: Japanese and Chinese have no space between sentences.</summary>
    public static string Join(params string[] texts) => string.Join(_cjk ? "" : " ", texts.Where(t => t.Length > 0));

    /// <summary>string.Format with a translated format string ("{0} games" → "{0}개 게임").</summary>
    public static string F(string en, params object?[] args)
    {
        try { return string.Format(CultureInfo.CurrentCulture, T(en), args); }
        catch (FormatException) { return string.Format(CultureInfo.CurrentCulture, en, args); }
    }

    static readonly Regex EnglishWords = new(@"\b[a-z]{2,}\s+[a-z]{2,}\b", RegexOptions.CultureInvariant);
    // where one sentence ends and the next begins; stricter than the split in Translate, so "Cronos: The New Dawn" and
    // "S.T.A.L.K.E.R. 2: Heart of Chornobyl" are one piece
    static readonly Regex SentenceEnd = new(@"[.!?…](?!(?<=\b\d{1,2}\.)\s+(?:Jan|Feb|Mär|Apr|Mai|Jun|Jul|Aug|Sep|Okt|Nov|Dez))\s+[A-Z“(•]", RegexOptions.CultureInvariant);   // "Mi 23. Dez" is a German date

    static string Translate(string? s, int depth)
    {
        if (string.IsNullOrEmpty(s) || _map.Count == 0) return s ?? "";
        if (_map.TryGetValue(s, out var t)) return t;
        if (depth > 3 || !s.Any(char.IsLetter)) return s;

        string trimmed = s.Trim();
        if (trimmed.Length != s.Length && trimmed.Length > 0 && _map.TryGetValue(trimmed, out t))
            return s[..s.IndexOf(trimmed[0])] + t + s[(s.LastIndexOf(trimmed[^1]) + 1)..];

        // several lines: one text as a whole, else the longest known text that starts at a line, else each line on its own
        if (s.Contains('\n'))
        {
            if (s.Contains('\r')) return Translate(s.Replace("\r\n", "\n").Replace("\r", ""), depth).Replace("\n", "\r\n");
            foreach (var b in _blocks)
                if (b.Template != null && Match(b.Template, s, depth, false) is { } whole) return whole;
            var lines = s.Split('\n');
            var translated = new List<string>();
            for (int i = 0; i < lines.Length;)
            {
                string? found = null;
                int used = 1;
                foreach (var b in _blocks)
                {
                    if (i + b.Lines > lines.Length || !lines[i].StartsWith(b.Start, StringComparison.Ordinal)) continue;
                    string run = string.Join("\n", lines, i, b.Lines);
                    found = b.Template != null ? Match(b.Template, run, depth, false) : run == b.Key ? b.Translation : null;
                    if (found != null) { used = b.Lines; break; }
                }
                translated.Add(found ?? Translate(lines[i], depth + 1));
                i += used;
            }
            return string.Join("\n", translated);
        }
        // a bullet or similar prefix
        foreach (var prefix in new[] { "• ", "- ", "· " })
            if (s.StartsWith(prefix) && _map.TryGetValue(s[prefix.Length..], out t)) return prefix + t;

        // a text built with $"...{x}..."
        string? Filled(string built, bool onePiece)
        {
            foreach (var tp in _templates)
                if ((onePiece || tp.LiteralLength >= 8) && Match(tp, built, depth, onePiece) is { } filled) return filled;
            return null;
        }
        if (Filled(s, true) is { } text) return text;

        // several sentences glued together
        var sentences = Regex.Split(s, @"(?<=[.!?:)])\s+(?=[A-Z“""'(•0-9])");
        if (sentences.Length > 1)
        {
            var done = new List<string>();
            bool changed = false, all = true;
            for (int i = 0; i < sentences.Length;)
            {
                // the longest run of sentences that is one text of its own ("A. B." with " C." added in code)
                int j = sentences.Length;
                string? run = null;
                for (; j > i + 1; j--)
                {
                    string several = string.Join(" ", sentences[i..j]);
                    if (_map.TryGetValue(several, out run) || (j - i < sentences.Length && (run = Filled(several, true)) != null)) break;
                }
                if (run != null) { done.Add(run); changed = true; i = j; continue; }
                // one word without a full stop is a name's last part, not a sentence: "AMD Radeon(TM) Graphics" splits after "(TM)"
                if (!sentences[i].Trim().Contains(' ') && !sentences[i].EndsWith('.')) { done.Add(sentences[i]); i++; continue; }
                string one = Translate(sentences[i], depth + 1);
                if (one != sentences[i]) changed = true; else all = false;
                done.Add(one); i++;
            }
            string joined = string.Join(_cjk ? "" : " ", done);
            if (changed && all) return joined;
            // a piece that is several sentences itself, such as an error message
            if (Filled(s, false) is { } longer) return longer;
            if (changed) return joined;
        }
        return s;
    }

    /// <summary>A text built with $"...{x}..." in the app's language, its pieces translated too; null when it isn't this one.
    /// onePiece: no piece may hold the end of one sentence and the start of the next.</summary>
    static string? Match(Template tp, string s, int depth, bool onePiece)
    {
        if (tp.Literals[0].Length > 0 && !s.StartsWith(tp.Literals[0], StringComparison.Ordinal)) return null;
        if (tp.Literals[^1].Length > 0 && !s.EndsWith(tp.Literals[^1], StringComparison.Ordinal)) return null;
        System.Text.RegularExpressions.Match m;
        try { m = tp.Pattern.Match(s); } catch (RegexMatchTimeoutException) { return null; }
        if (!m.Success) return null;
        if (onePiece && m.Groups.Cast<Group>().Skip(1).Any(g => SentenceEnd.IsMatch(g.Value))) return null;
        // "Changed: {0}." would take the sentence behind it along
        if (tp.Literals[^1].Trim() is "." or "!" or "?" && SentenceEnd.IsMatch(m.Groups[^1].Value)) return null;
        var args = new object[m.Groups.Count - 1];
        for (int i = 1; i < m.Groups.Count; i++)
        {
            string g = m.Groups[i].Value;
            args[i - 1] = Translate(g, depth + 1);
            // a short pattern like "{0} and {1}" must not swallow a whole English sentence:
            // a piece that stays untranslated and still reads as words ("is installed") means a wrong match
            if (tp.LiteralLength < 8 && (string)args[i - 1] == g && EnglishWords.IsMatch(g)) return null;
        }
        // the placeholders are numbered in English order; Groups follow the English text left to right
        var order = Regex.Matches(tp.Key, @"\{(\d+)\}").Select(x => int.Parse(x.Groups[1].Value)).ToArray();
        var byIndex = new object[order.Length == 0 ? 0 : order.Max() + 1];
        for (int i = 0; i < order.Length && i < args.Length; i++) byIndex[order[i]] = args[i];
        try { return string.Format(CultureInfo.CurrentCulture, tp.Translation, byIndex); }
        catch (FormatException) { return s; }
    }

    // ------------------------------------------------------------------ XAML text, translated as it loads

    /// <summary>Keeps a window translated: once it loads, and again shortly after its layout changes
    /// (a new tab, a template, items being shown). Each pass only touches texts that aren't translated yet.</summary>
    public static void Attach(Window w)
    {
        if (_map.Count == 0) return;
        var timer = new System.Windows.Threading.DispatcherTimer(System.Windows.Threading.DispatcherPriority.Background) { Interval = TimeSpan.FromMilliseconds(120) };
        timer.Tick += (_, _) => { timer.Stop(); ApplyTree(w); };
        w.Loaded += (_, _) => ApplyTree(w);
        w.LayoutUpdated += (_, _) => { if (!timer.IsEnabled) timer.Start(); };
    }

    /// <summary>Translates every element under <paramref name="root"/> (visual and logical children).</summary>
    public static void ApplyTree(DependencyObject root)
    {
        if (_map.Count == 0) return;
        var stack = new Stack<DependencyObject>();
        var seen = new HashSet<DependencyObject>();
        stack.Push(root);
        while (stack.Count > 0)
        {
            var d = stack.Pop();
            if (!seen.Add(d)) continue;
            if (d is FrameworkElement fe)
            {
                Apply(fe);
                if (fe.ContextMenu != null) stack.Push(fe.ContextMenu);
                if (fe.ToolTip is DependencyObject tipObj) stack.Push(tipObj);
            }
            if (d is System.Windows.Media.Visual || d is System.Windows.Media.Media3D.Visual3D)
            {
                int n = System.Windows.Media.VisualTreeHelper.GetChildrenCount(d);
                for (int i = 0; i < n; i++) stack.Push(System.Windows.Media.VisualTreeHelper.GetChild(d, i));
            }
            foreach (var c in LogicalTreeHelper.GetChildren(d))
                if (c is DependencyObject dc) stack.Push(dc);
        }
    }

    /// <summary>False for text a style or template trigger sets (overwriting it would stop the trigger).</summary>
    static bool Settable(DependencyObject d, DependencyProperty p)
    {
        if (BindingOperations.IsDataBound(d, p)) return false;
        var src = DependencyPropertyHelper.GetValueSource(d, p);
        if (src.IsExpression) return false;
        return src.BaseValueSource is BaseValueSource.Local or BaseValueSource.Default or BaseValueSource.ParentTemplate or BaseValueSource.Unknown;
    }

    static string? Changed(string? s)
    {
        if (string.IsNullOrEmpty(s)) return null;
        var t = T(s);
        return ReferenceEquals(t, s) || t == s ? null : t;
    }

    static bool Bound(DependencyObject d, DependencyProperty p) => BindingOperations.IsDataBound(d, p);

    /// <summary>Translates one element's own text (not its children: they get their own Loaded).</summary>
    public static void Apply(FrameworkElement fe)
    {
        string? t;
        switch (fe)
        {
            case TextBlock tb when Settable(tb, TextBlock.TextProperty):
                if (tb.Inlines.Count > 1)
                {
                    foreach (var run in tb.Inlines.OfType<Run>())
                        if (Settable(run, Run.TextProperty) && (t = Changed(run.Text)) != null) run.Text = t;
                }
                else if ((t = Changed(tb.Text)) != null) tb.Text = t;
                break;
            case HeaderedItemsControl hi when hi.Header is string h && Settable(hi, HeaderedItemsControl.HeaderProperty):
                if ((t = Changed(h)) != null) hi.Header = t;
                break;
            case HeaderedContentControl hc when hc.Header is string h2 && Settable(hc, HeaderedContentControl.HeaderProperty):
                if ((t = Changed(h2)) != null) hc.Header = t;
                break;
            case ContentControl cc when cc.Content is string c && Settable(cc, ContentControl.ContentProperty):
                if ((t = Changed(c)) != null) cc.Content = t;
                break;
        }
        if (fe is Window w && Settable(w, Window.TitleProperty) && (t = Changed(w.Title)) != null) w.Title = t;
        if (fe.ToolTip is string tip && Settable(fe, FrameworkElement.ToolTipProperty)) { if ((t = Changed(tip)) != null) fe.ToolTip = t; }
        else if (fe.ToolTip is ToolTip tt && tt.Content is string ttc && (t = Changed(ttc)) != null) tt.Content = t;
        // the (!) buttons carry "Title|Explanation|Footer"
        if (fe is Button b && b.Tag is string tag && tag.Contains('|') && Settable(b, FrameworkElement.TagProperty))
        {
            var nt = string.Join("|", tag.Split('|').Select(T));
            if (nt != tag) b.Tag = nt;
        }
        if (fe is ComboBox cb)
            foreach (var it in cb.Items) if (it is ComboBoxItem ci && ci.Content is string cs && (t = Changed(cs)) != null) ci.Content = t;
        if (fe is DataGrid dg)
            foreach (var col in dg.Columns) if (col.Header is string ch && (t = Changed(ch)) != null) col.Header = t;
        var name = System.Windows.Automation.AutomationProperties.GetName(fe);
        if ((t = Changed(name)) != null) System.Windows.Automation.AutomationProperties.SetName(fe, t);
    }

    /// <summary>A message box with the text and title translated.</summary>
    public static MessageBoxResult Box(Window owner, string text, string title, MessageBoxButton buttons = MessageBoxButton.OK, MessageBoxImage icon = MessageBoxImage.None) =>
        MessageBox.Show(owner, T(text), T(title), buttons, icon);
}
