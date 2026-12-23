using System.Text.Json;
using System.Text.RegularExpressions;
using GlidepathManager;

/// <summary>
/// Loc.T with every text of the app in every language. Until 0.8.0 the questions before uninstalling or clearing a game and
/// every "Couldn't ...: " message came out in English whatever the language: Loc looked for the lines and sentences of a
/// joined text without the line breaks and spaces they are stored with.
/// </summary>
static class Texts
{
    // names where the texts have names, numbers where they have numbers
    static readonly string[] Samples = { "Cronos", "0.8.1", "12", "1.5 GB", "7", "8", "9", "10", "11", "13", "14", "15", "16", "17", "18", "19" };
    static string Fill(string text) => Regex.Replace(text, @"\{(\d+)\}", m => Samples[int.Parse(m.Groups[1].Value)]);

    public static void Run(Action<bool, string> check, ref int runs)
    {
        _ = new System.Windows.Application();
        var asm = typeof(Loc).Assembly;
        Dictionary<string, string> Read(string name) => JsonSerializer.Deserialize<Dictionary<string, string>>(asm.GetManifestResourceStream(name)!)!;
        var english = JsonSerializer.Deserialize<List<string>>(asm.GetManifestResourceStream("lang.en.json")!)!
            // "{0} GB" and "{0} and {1}" and the like only ever go through Loc.F
            .Where(e => e != "{0} and {1}").Where(e => !e.Contains('{') || Regex.Replace(e, @"\{\d+\}", "").Count(char.IsLetter) >= 3).ToList();
        foreach (var lang in Loc.Languages.Select(l => l.Code).Where(c => c != "en"))
        {
            Loc.Init(lang);
            var map = asm.GetManifestResourceNames().Where(n => n.StartsWith($"lang.{lang}.")).SelectMany(Read).ToDictionary(p => p.Key, p => p.Value);
            string Tr(string e) => Fill(map[Loc.Id(e)]);
            var known = english.Where(e => map.ContainsKey(Loc.Id(e))).ToList();
            check(known.Count > 1300, $"{lang}: only {known.Count} texts are translated");
            string between = lang is "ja" or "zh-Hans" ? "" : " ";
            void Same(string s, string want, string what, ref int n)
            {
                n++; string got = Loc.T(s);
                check(got.Trim() == want.Trim(), $"{lang}, {what}: {s.Replace("\n", "/")} -> {got.Replace("\n", "/")}");
            }
            foreach (var e in known) Same(Fill(e), Tr(e), "alone", ref runs);
            // a beginning with a reason or another text behind it (the reason comes from Windows and stays as it is)
            foreach (var e in known.Where(e => e.EndsWith(": ") || e.EndsWith(". ")))
                Same(Fill(e) + "Access to the path is denied.", Tr(e).Trim() + between + "Access to the path is denied.", "beginning", ref runs);
            // a text with line breaks and a list behind it
            foreach (var e in known.Where(e => e.Trim().Contains('\n') || e.EndsWith('\n')))
                Same(Fill(e).TrimEnd('\n') + "\n\u2022 Mod A\n\u2022 Mod B", Tr(e).TrimEnd('\n') + "\n\u2022 Mod A\n\u2022 Mod B", "with a list", ref runs);
            // a German date has a full stop in the middle: "Mi 23. Dez, 14:05"
            const string tuned = "Your last session before tuning ({0}) against the first one after ({1}): ";
            foreach (var e in known.Where(e => e.StartsWith(tuned)))
                for (int month = 1; month <= 12; month++)
                {
                    string day = Loc.Date(new DateTime(2026, month, 23, 14, 5, 0), shortForm: true);
                    string With(string t) => Fill(t.Replace("{0}", day).Replace("{1}", day));
                    Same(With(e) + "If you played similar parts of the game both times, undo the tuning.", With(map[Loc.Id(e)]).Trim() + between +
                         map[Loc.Id("If you played similar parts of the game both times, undo the tuning. ")].Trim(), "with a date", ref runs);
                }
            // any two texts one after the other
            var sentences = known.Where(e => Regex.IsMatch(e, @"^[A-Z][^\n]*[.!?]$")).ToList();
            var random = new Random(7);
            for (int i = 0; i < 1500; i++)
            {
                string a = sentences[random.Next(sentences.Count)], b = sentences[random.Next(sentences.Count)];
                Same(Fill(a) + " " + Fill(b), Tr(a).Trim() + between + Tr(b).Trim(), "two texts", ref runs);
            }
        }
    }
}
