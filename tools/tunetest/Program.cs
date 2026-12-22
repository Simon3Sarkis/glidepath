using System.IO;
// "Tune for my PC" tried on every profile with every size of graphics card, without starting a game.
//   dotnet run --project tools/tunetest -- <repo folder> [-v]
// Checks: limits only ever go down, they fit the card, a second tune changes nothing, engine settings
// (and shader or queue settings) that are off in a tested setup stay off, the big engine pools go below 12 GB, and the 24 GB PC the profiles
// were tuned on keeps its memory settings.
using GlidepathManager.Models;
using GlidepathManager.Services;

string repo = Path.GetFullPath(args[0]); bool verbose = args.Contains("-v");
string tmp = Path.Combine(Path.GetTempPath(), "glidepath-tunetest-" + Environment.ProcessId);
int bad = 0, runs = 0;
void Check(bool ok, string what) { if (!ok) { bad++; Console.WriteLine("  FAIL " + what); } }

// name, video memory, RAM, most one block / startup reserve / pool may be (MB; 0 = not limited by the tune)
var cards = new (string Name, ulong Vram, ulong Ram, int Block, int Start, int Pool)[]
{
    ("2 GB",  1990, 8000, 128, 128, 768),   ("4 GB",  4010, 16000, 128, 128, 768),
    ("6 GB",  5990, 16200, 128, 128, 1024), ("8 GB",  8010, 16200, 128, 256, 1536),
    ("8 GB + 32 GB RAM", 8188, 32500, 128, 256, 1536),
    ("10 GB", 10050, 32500, 128, 256, 2048), ("11 GB", 11100, 32500, 128, 256, 2048),
    ("12 GB", 12010, 32500, 256, 768, 3072), ("16 GB", 16070, 32500, 0, 1024, 0),
    ("24 GB", 24138, 64700, 0, 0, 0),        ("unknown", 0, 32500, 0, 0, 0),
};
string[] memKeys = { "BlockMB", "PrewarmBlocks", "MaxPoolMB" };
string[] big = { "r.RenderTargetPoolMin", "RHI.TransientAllocator.TextureCacheSize", "RHI.TransientAllocator.BufferCacheSize", "r.Nanite.Streaming.NumInitialRootPages" };

int Num(Dictionary<string, string> ini, string key) =>
    int.Parse(ini.TryGetValue("Fix:" + key, out var v) && v.Length > 0 ? v : SettingCatalog.Find("Fix", key)?.Default ?? throw new Exception("no default for " + key));

foreach (string profile in Directory.GetFiles(Path.Combine(repo, "profiles"), "*.ini", SearchOption.AllDirectories).Append(Path.Combine(repo, "glidepath.default.ini")))
foreach (bool tested in new[] { true, false })
foreach (var card in cards)
{
    runs++;
    string name = Path.GetFileNameWithoutExtension(profile), at = $"{name} on {card.Name}{(tested ? "" : " (no tested setup)")}";
    string dir = Path.Combine(tmp, "Binaries", "Win64"); Directory.CreateDirectory(dir);
    string iniPath = Path.Combine(dir, "glidepath.ini"); File.Copy(profile, iniPath, true);
    var g = new GameEntry { Id = "t", Name = name, Engine = "UE5", ExeName = "T.exe", BinDir = dir, Spec = tested ? new ProfileSpec() : null, HasRecipesInstalled = true };
    var hw = new HardwareInfo { VramMB = card.Vram, RamMB = card.Ram, LogicalProcessors = 16 };
    var before = IniService.Read(iniPath);
    var lines = EngineTweaksService.ReadSection(iniPath, EngineTweaksService.Section);
    var plan = OptimizerService.Plan(g, hw, before, null, null, tested ? lines : null);
    var after = new Dictionary<string, string>(before, StringComparer.OrdinalIgnoreCase);
    foreach (var c in plan.Changes) after[$"{c.Section}:{c.Key}"] = c.Value;

    foreach (string k in memKeys)
    {
        int b = Num(before, k), a = Num(after, k);
        Check(a == b || a < b || (k == "MaxPoolMB" && b == 0), $"{at}: {k} went up, {b} to {a}");
        if (card.Vram == 0 || card.Vram > 20000) Check(a == b, $"{at}: {k} changed, {b} to {a}");
    }
    int block = Num(after, "BlockMB"), start = block * Num(after, "PrewarmBlocks"), pool = Num(after, "MaxPoolMB");
    if (card.Block > 0) Check(block <= card.Block, $"{at}: blocks of {block} MB");
    if (card.Start > 0) Check(start <= card.Start, $"{at}: {start} MB reserved at startup");
    if (card.Pool > 0) Check(pool > 0 && pool <= card.Pool, $"{at}: pool limit {pool} MB");

    foreach (string k in new[] { "Fix:RaiseCopyQueue", "Shaders:Record", "Shaders:Preload", "Shaders:Hold", "Shaders:Ahead", "FrameRate:TimerResolution" })
    {
        var built = SettingCatalog.Find(k.Split(':')[0], k.Split(':')[1])?.Default;   // no line = the built-in value
        if (tested && (before.GetValueOrDefault(k) ?? built) == "0") Check((after.GetValueOrDefault(k) ?? built) == "0", $"{at}: turned on {k}, off in the tested setup");
    }
    bool on = before.TryGetValue("UE:Enabled", out var e) && e.Trim() != "0", off = !on;   // a setup without the line has them off
    if (tested && off) Check(plan.EngineLines == null, $"{at}: turned the engine settings on");
    var engine = plan.EngineLines ?? (on ? lines : new List<string>());
    if (card.Vram is > 0 and < 11500)
    {
        Check(!engine.Any(l => big.Any(k => l.StartsWith(k + "=", StringComparison.OrdinalIgnoreCase))), $"{at}: kept a big engine pool");
        foreach (string l in engine.Where(l => l.StartsWith("r.Streaming.PoolSize="))) Check(int.Parse(l.Split('=')[1]) <= (int)card.Vram / 4 || l.EndsWith("=1000"), $"{at}: {l}");
    }
    // (memory not known + the high-end set = the safe set, which fits any card)
    if (tested && on && (card.Vram > 20000 || card.Vram == 0 && !EngineTweaksService.SameSettings(lines, EngineTweaksService.HighEnd.Lines))) Check(plan.EngineLines == null, $"{at}: changed the tested engine settings");
    // nothing but the pools may go missing from a game's own engine settings
    if (tested && on && plan.EngineLines != null && !EngineTweaksService.SameSettings(plan.EngineLines, EngineTweaksService.AnyPc.Lines))
        Check(lines.Count - plan.EngineLines.Count <= 7, $"{at}: lost {lines.Count - plan.EngineLines.Count} engine settings");

    // tuning again: nothing left to do
    var ini = new IniService(new AppPaths());
    ini.Write(g, plan.Changes.Select(c => (c.Section, c.Key, c.Value)));
    if (plan.EngineLines != null) { ini.Write(g, new[] { ("UE", "Enabled", "1") }); ini.ReplaceSection(g, EngineTweaksService.Section, plan.EngineLines); }
    var again = OptimizerService.Plan(g, hw, IniService.Read(iniPath), null, null, tested ? lines : null);
    Check(again.Count == 0, $"{at}: a second tune still changes {string.Join(", ", again.Changes.Select(c => c.Key + "=" + c.Value))}{(again.EngineLines != null ? " engine settings" : "")}");

    if (verbose && tested)
        Console.WriteLine($"{at}: {string.Join(", ", plan.Changes.Select(c => c.Key + "=" + c.Value))}{(plan.EngineLines != null ? $" | engine: {plan.EngineLabel} ({plan.EngineReason}), {lines.Count} -> {plan.EngineLines.Count}" : "")}");
}

// ---- installing: the real install into an empty folder, then the memory limits, like the Manager does
var paths = new AppPaths(); var files = new IniService(paths);
Check(Path.GetFullPath(paths.ProfilesDir).Equals(Path.Combine(repo, "profiles"), StringComparison.OrdinalIgnoreCase), "profiles folder is " + paths.ProfilesDir);
string inst = Path.Combine(tmp, "install", "Binaries", "Win64");
string[] engineKeys = { "UE.SystemSettings" };
foreach (string profile in Directory.GetFiles(Path.Combine(repo, "profiles"), "*.ini", SearchOption.AllDirectories))
foreach (var card in cards)
{
    runs++;
    string at = $"install {Path.GetFileNameWithoutExtension(profile)} on {card.Name}";
    if (Directory.Exists(inst)) Directory.Delete(inst, true);
    Directory.CreateDirectory(inst);
    var g = new GameEntry { Id = "t", Name = "t", Engine = "UE5", ExeName = "T.exe", BinDir = inst, Spec = new ProfileSpec() };
    var hw = new HardwareInfo { VramMB = card.Vram, RamMB = card.Ram, LogicalProcessors = 16 };
    files.InstallOrUpdate(g, Path.GetRelativePath(paths.ProfilesDir, profile), overwriteIni: true);
    string ip = IniService.IniPath(g); string written = File.ReadAllText(ip);
    Check(written == File.ReadAllText(profile), $"{at}: the install didn't write the profile");
    var was = IniService.Read(ip);
    bool fits = OptimizerService.FitsCard(g, hw, was);
    int n = OptimizerService.FitNewSettings(files, g, hw, profile);
    if (was.GetValueOrDefault("Glidepath:Enabled") != "0") Check(fits == (n == 0), $"{at}: the Overview says it {(fits ? "fits" : "doesn't fit")}, but {n} settings changed");
    Check(OptimizerService.FitsCard(g, hw, IniService.Read(ip)), $"{at}: the Overview still says the memory use is too high");
    var now = IniService.Read(ip);
    if (card.Vram is 0 or > 20000) Check(n == 0 && File.ReadAllText(ip) == written, $"{at}: changed {n} settings");
    // only the three memory limits and the engine section may differ
    foreach (string k in was.Keys.Union(now.Keys).Where(k => !memKeys.Contains(k.Split(':')[1]) && !engineKeys.Contains(k.Split(':')[0])))
        Check(was.GetValueOrDefault(k) == now.GetValueOrDefault(k), $"{at}: {k} went from {was.GetValueOrDefault(k)} to {now.GetValueOrDefault(k)}");
    if (was.GetValueOrDefault("Glidepath:Enabled") == "0") { Check(n == 0, $"{at}: changed the everything-off setup"); continue; }
    if (Num(now, "Suballocate") != 0)
    {
        int block = Num(now, "BlockMB"), start = block * Num(now, "PrewarmBlocks"), pool = Num(now, "MaxPoolMB");
        if (card.Block > 0) Check(block <= card.Block, $"{at}: blocks of {block} MB");
        if (card.Start > 0) Check(start <= card.Start, $"{at}: {start} MB reserved at startup");
        if (card.Pool > 0) Check(pool > 0 && pool <= card.Pool, $"{at}: pool limit {pool} MB");
        Check(OptimizerService.VramLimits(hw, now).Count == 0, $"{at}: tuning afterwards still has memory limits to set");
    }
    else Check(n == 0, $"{at}: changed a setup that doesn't touch memory");
    var el = EngineTweaksService.ReadSection(ip, EngineTweaksService.Section);
    if (now.TryGetValue("UE:Enabled", out var ue) && ue != "0")
        Check(EngineTweaksService.SameSettings(el, EngineTweaksService.FitToCard(EngineTweaksService.ReadSection(profile, EngineTweaksService.Section), hw)), $"{at}: engine settings don't fit the card");
    else Check(EngineTweaksService.SameSettings(el, EngineTweaksService.ReadSection(profile, EngineTweaksService.Section)), $"{at}: touched engine settings that are off");
    Check(OptimizerService.FitNewSettings(files, g, hw, null) == 0, $"{at}: a second pass changes more");
    // an update later keeps everything
    string kept = File.ReadAllText(ip); files.InstallOrUpdate(g, null, overwriteIni: false);
    Check(File.ReadAllText(ip) == kept, $"{at}: an update changed the settings");
}
// what the player set before installing stays, the rest is sized
{
    runs++;
    string profile = Path.Combine(repo, "profiles", "Khazan", "Khazan.ini");
    var g = new GameEntry { Id = "t", Name = "t", Engine = "UE5", ExeName = "T.exe", BinDir = inst, Spec = new ProfileSpec() };
    File.Copy(profile, IniService.IniPath(g), true);
    files.Write(g, new[] { ("Fix", "MaxPoolMB", "5000") });
    OptimizerService.FitNewSettings(files, g, new HardwareInfo { VramMB = 8010, RamMB = 16000 }, profile);
    var v = IniService.Read(IniService.IniPath(g));
    Check(v["Fix:MaxPoolMB"] == "5000" && v["Fix:BlockMB"] == "128" && v["Fix:PrewarmBlocks"] == "2", $"own setting before install: {v["Fix:MaxPoolMB"]} {v["Fix:BlockMB"]} {v["Fix:PrewarmBlocks"]}");
}
if (args.Contains("-show"))
{
    var g = new GameEntry { Id = "t", Name = "t", Engine = "UE5", ExeName = "T.exe", BinDir = inst, Spec = new ProfileSpec() };
    string profile = Path.Combine(repo, "profiles", "BlackMythWukong", "BlackMythWukong.ini");
    File.Copy(profile, IniService.IniPath(g), true);
    OptimizerService.FitNewSettings(files, g, new HardwareInfo { VramMB = 8010, RamMB = 16000 });
    var a = File.ReadAllLines(profile); var b = File.ReadAllLines(IniService.IniPath(g));
    for (int i = 0; i < Math.Min(a.Length, b.Length); i++) if (a[i] != b[i]) Console.WriteLine($"  {a[i]}   ->   {b[i]}");
    Console.WriteLine($"  lines: {a.Length} -> {b.Length}");
}

// a session that ran out of video memory: the pool shrinks on small cards, tested setup or not; on 24 GB it stays a tip
foreach (var (vram, start, want) in new (ulong, string, string)[] { (8010, "0", "1536"), (12010, "0", "2048"), (12010, "3072", "2048"), (16070, "0", "2048"), (24138, "0", "0") })
{
    var g = new GameEntry { Id = "t", Name = "t", Engine = "DX12", ExeName = "T.exe", BinDir = tmp, Spec = new ProfileSpec() };
    var ini = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase) { ["Fix:MaxPoolMB"] = start, ["Fix:BlockMB"] = "128" };
    var group = new StutterGroup(); group.Changes.Add(new("Fix", "MaxPoolMB", "2048", "test"));
    var report = new StutterReport { HasData = true }; report.Groups.Add(group);
    var plan = OptimizerService.Plan(g, new HardwareInfo { VramMB = vram, RamMB = 32500, LogicalProcessors = 16 }, ini, report, null);
    var got = plan.Changes.Where(c => c.Key == "MaxPoolMB").Select(c => c.Value).ToList();
    Check((got.Count == 0 && want == start) || (got.Count == 1 && got[0] == want), $"full card, {vram} MB, limit {start}: got {string.Join("+", got)}, want {want}");
    runs++;
}
// ---- settings files: what is read, kept and shared
{
    string dir = Path.Combine(tmp, "files"); Directory.CreateDirectory(dir);
    var g = new GameEntry { Id = "t", Name = "t", Engine = "DX12", ExeName = "T.exe", BinDir = dir };
    string ip = IniService.IniPath(g);
    void Case(bool ok, string what) { runs++; Check(ok, "files: " + what); }

    File.WriteAllText(ip, "[Fix]\r\nBlockMB = 128\r\nBlockMB = 256\r\n[Shaders]\r\nAsync = 1\r\n[Fix]\r\nBlockMB = 64\r\nMaxPoolMB = 999\r\n");
    var r = IniService.Read(ip);
    [System.Runtime.InteropServices.DllImport("kernel32.dll")] static extern int GetPrivateProfileIntA(string s, string k, int d, string f);
    Case(r["Fix:BlockMB"] == "128" && GetPrivateProfileIntA("Fix", "BlockMB", 0, ip) == 128, "a key in the file twice: the first counts, as in Windows");
    Case(r.ContainsKey("Fix:MaxPoolMB") == (GetPrivateProfileIntA("Fix", "MaxPoolMB", 0, ip) != 0), "a section in the file twice: read as Windows reads it");
    files.Write(g, new[] { ("Fix", "MaxPoolMB", "4096") });
    Case(GetPrivateProfileIntA("Fix", "MaxPoolMB", 0, ip) == 4096, "a written setting is the one the DLL reads");
    Case(!File.Exists(ip + ".new"), "no half-written file left");

    // saving before installing starts from the chosen setup
    foreach (string setup in new[] { "Generic-UE5.ini", Path.Combine(paths.ProfilesDir, "LiesOfP", "LiesOfP.ini") })
    {
        File.Delete(ip);
        files.Write(g, new[] { ("FrameRate", "MaxFps", "90") }, setup);
        var want = IniService.Read(Path.Combine(paths.ProfilesDir, setup)); var got = IniService.Read(ip);
        Case(got["FrameRate:MaxFps"] == "90" && want.All(kv => kv.Key == "FrameRate:MaxFps" || got[kv.Key] == kv.Value), $"saving before installing keeps the chosen setup ({Path.GetFileName(setup)})");
    }

    // settings kept before a setup change: newest first, the player's own never lost
    foreach (string v in new[] { "own", "A", "B" }) { File.WriteAllText(ip, v); IniService.KeepBeforeSetup(ip); }
    File.WriteAllText(ip, "C");
    foreach (string v in new[] { "B", "A", "own" }) { IniService.UndoSetup(ip); Case(File.ReadAllText(ip) == v, $"undo brings back {v}, got {File.ReadAllText(ip)}"); }
    Case(!File.Exists(ip + ".before-pack"), "nothing left to undo");

    // a pack from another player
    string shared = PackService.SanitizeIni("[Fix]\nSuballocate = 1\n[UE.Symbols]\nGWarn = 0x1234\n[UE.Commands]\nquit = 1\n[Input]\nMode = play\n[UE]\nEnabled = 1\nConfigFolder = ..\\..\\..\\..\\..\\..\\Windows\n" +
                                           "[Environment]\nPATH = x\nMIMALLOC_PURGE_DELAY = -1\n[Shaders]\nRayTracingRecipe = ..\\..\\x.bin\nAsync = 1\n[Diagnostics]\nDiagnose = 1\n");
    foreach (string gone in new[] { "GWarn", "quit", "Mode", "Windows", "PATH", "RayTracingRecipe", "Diagnose" }) Case(!shared.Contains(gone), "a shared pack still carries " + gone);
    foreach (string stays in new[] { "Suballocate = 1", "Enabled = 1", "MIMALLOC_PURGE_DELAY = -1", "Async = 1" }) Case(shared.Contains(stays), "a shared pack lost " + stays);
    foreach (string profile in Directory.GetFiles(paths.ProfilesDir, "*.ini", SearchOption.AllDirectories).Where(p => !p.Contains("CSharpLoader")))
    {
        string t = Path.Combine(dir, "s.ini"); File.WriteAllText(t, PackService.SanitizeIni(File.ReadAllText(profile)));
        var a = IniService.Read(profile); var b = IniService.Read(t);
        var lost = a.Keys.Where(k => !b.ContainsKey(k) && !k.StartsWith("Diagnostics:") && !k.StartsWith("Input:") && !k.StartsWith("Benchmark:")).ToList();
        Case(lost.Count == 0, $"sharing {Path.GetFileName(profile)} loses {string.Join(", ", lost)}");
    }

    // uninstall: Glidepath's own files go; remembered shaders and everybody else's stay
    string un = Path.Combine(tmp, "uninstall"); Directory.CreateDirectory(un); g.BinDir = un;
    string[] ours = { "glidepath.ini", "glidepath.ini.before-pack", "glidepath.ini.before-pack-20260101-000000-000", "glidepath_crash_1.log", "glidepath_safemode.txt", "glidepath_reads.bin", "glidepath_engineini.txt" };
    string[] theirs = { "glidepath_pipelines.bin", "glidepath_rtpipelines.bin", "glidepath-precompile.exe", "GlidepathManager.exe", "winmm.dll", "game.ini" };
    foreach (string f in ours.Concat(theirs)) File.WriteAllText(Path.Combine(un, f), "x");
    files.Uninstall(g, deletePipelinesCache: false);
    foreach (string f in ours) Case(!File.Exists(Path.Combine(un, f)), "uninstall leaves " + f);
    foreach (string f in theirs) Case(File.Exists(Path.Combine(un, f)), "uninstall takes " + f);

    // safe mode's "Keep these off" really turns everything off that the DLL's safe mode does
    File.WriteAllText(IniService.IniPath(g), "[Fix]\nBatchAccelBuilds = 2\nDlssSpares = 1\nKeepWidgets = A,B\n[Shaders]\nAsync = 1\nRayTracingKeepPipeline = 1\n");
    files.Write(g, SafeModeService.TurnOff(g));
    Case(SafeModeService.TurnOff(g).Length == 0, "keep these off: still on after writing");
    var off2 = IniService.Read(IniService.IniPath(g));
    Case(off2["Fix:BatchAccelBuilds"] == "0" && off2["Fix:DlssSpares"] == "0" && off2["Fix:KeepWidgets"] == "" && off2["Shaders:RayTracingKeepPipeline"] == "0" && off2["Shaders:Preload"] == "0", "keep these off: missed a part");
    Case(IniService.PathWorks(@"C:\Games\Plain"), "a plain folder counts as unreadable");
    File.WriteAllText(Path.Combine(un, "glidepath.log"), "--- Glidepath v0.8.0 (build x, Dec  1 2026 10:00:00) --- Tue Dec  1 18:27:59 2026\n");
    Case(AutoTuneService.LaunchOf(g, new DateTime(2026, 12, 1, 19, 0, 0)) == new DateTime(2026, 12, 1, 18, 27, 59), "the game's start isn't read from the log");
    Case(AutoTuneService.LaunchOf(g, new DateTime(2026, 12, 1, 18, 0, 0)) == null, "a start after the run counts for it");
}
try { Directory.Delete(tmp, true); } catch { }
Console.WriteLine(bad == 0 ? $"ALL PASSED ({runs} cases)" : $"{bad} FAILED ({runs} cases)");
return bad == 0 ? 0 : 1;
