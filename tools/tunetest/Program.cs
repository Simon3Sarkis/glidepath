using System.IO;
// "Tune for my PC" tried on every profile with every size of graphics card, without starting a game.
//   dotnet run --project tools/tunetest -- <repo folder> [-v] [--part=tune|install|files|state|texts] [--of=4 --nr=0..3]
// All of it takes a few minutes; tools/tunetest/run.py builds once and runs the parts side by side, the long ones
// (tune, install) in several shares: --of = how many, --nr = which one.
// --fit=<video memory in MB> <settings file> <result>: writes a setup as the Manager sizes it for such a card, and stops.
// Checks: limits only ever go down, they fit the card, a second tune changes nothing, engine settings
// (and shader or queue settings) that are off in a tested setup stay off, the big engine pools go below 12 GB, and the 24 GB PC the profiles
// were tuned on keeps its memory settings.
using GlidepathManager.Models;
using GlidepathManager.Services;

Console.OutputEncoding = System.Text.Encoding.UTF8;
string repo = Path.GetFullPath(args[0]); bool verbose = args.Contains("-v");
string tmp = Path.Combine(Path.GetTempPath(), "glidepath-tunetest-" + Environment.ProcessId);
int bad = 0, runs = 0;
int Arg(string n, int d) => args.FirstOrDefault(a => a.StartsWith(n)) is { } a ? int.Parse(a[n.Length..]) : d;
if (Arg("--fit=", 0) is > 0 and var fitMB)
{
    var g = new GameEntry { Id = "t", Name = "t", Engine = "UE5", ExeName = "T.exe", BinDir = tmp, Spec = new ProfileSpec() };
    Directory.CreateDirectory(tmp); File.Copy(args[^2], IniService.IniPath(g), true);
    int n = OptimizerService.FitNewSettings(new IniService(new AppPaths(Path.Combine(tmp, "appdata"))), g, new HardwareInfo { VramMB = (ulong)fitMB, RamMB = 32500, LogicalProcessors = 16 });
    File.Copy(IniService.IniPath(g), args[^1], true); Directory.Delete(tmp, true);
    Console.WriteLine($"{n} settings sized for {fitMB} MB");
    return 0;
}
bool Part(string n) => !args.Any(a => a.StartsWith("--part=")) || args.Contains("--part=" + n);
int of = Arg("--of=", 1), nr = Arg("--nr=", 0);
IEnumerable<string> Share(IEnumerable<string> all) => all.OrderBy(p => p, StringComparer.OrdinalIgnoreCase).Where((_, i) => i % of == nr);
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

if (Part("tune"))
foreach (string profile in Share(Directory.GetFiles(Path.Combine(repo, "profiles"), "*.ini", SearchOption.AllDirectories).Append(Path.Combine(repo, "glidepath.default.ini"))))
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
    var ini = new IniService(new AppPaths(Path.Combine(tmp, "appdata")));
    ini.Write(g, plan.Changes.Select(c => (c.Section, c.Key, c.Value)));
    if (plan.EngineLines != null) { ini.Write(g, new[] { ("UE", "Enabled", "1") }); ini.ReplaceSection(g, EngineTweaksService.Section, plan.EngineLines); }
    var again = OptimizerService.Plan(g, hw, IniService.Read(iniPath), null, null, tested ? lines : null);
    Check(again.Count == 0, $"{at}: a second tune still changes {string.Join(", ", again.Changes.Select(c => c.Key + "=" + c.Value))}{(again.EngineLines != null ? " engine settings" : "")}");

    if (verbose && tested)
        Console.WriteLine($"{at}: {string.Join(", ", plan.Changes.Select(c => c.Key + "=" + c.Value))}{(plan.EngineLines != null ? $" | engine: {plan.EngineLabel} ({plan.EngineReason}), {lines.Count} -> {plan.EngineLines.Count}" : "")}");
}

// ---- installing: the real install into an empty folder, then the memory limits, like the Manager does
// never the player's own app data, and never the real DLL (AppPaths says why)
string core = Path.Combine(tmp, "core.dll"); Directory.CreateDirectory(tmp);
File.WriteAllText(core, string.Concat(Enumerable.Repeat("This is a text file that stands in for Glidepath v0.8.1 in the tests.\n", 60)));
var paths = new AppPaths(Path.Combine(tmp, "appdata"), core); var files = new IniService(paths);
Check(Path.GetFullPath(paths.ProfilesDir).Equals(Path.Combine(repo, "profiles"), StringComparison.OrdinalIgnoreCase), "profiles folder is " + paths.ProfilesDir);
string inst = Path.Combine(tmp, "install", "Binaries", "Win64");
string[] engineKeys = { "UE.SystemSettings" };
if (Part("install"))
foreach (string profile in Share(Directory.GetFiles(Path.Combine(repo, "profiles"), "*.ini", SearchOption.AllDirectories)))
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
if (Part("install") && nr == 0)
{
    Directory.CreateDirectory(inst);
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
if (Part("files"))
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
if (Part("files"))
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
// ---- shaders ready or not, the driver's name, what a report may hold, and "is this the tested setup"
if (Part("state"))
{
    string dir = Path.Combine(tmp, "state"); Directory.CreateDirectory(dir);
    var g = new GameEntry { Id = "t", Name = "t", Engine = "DX12", ExeName = "T.exe", BinDir = dir, ProxyDll = "winmm.dll" };
    void Case(bool ok, string what) { runs++; Check(ok, "state: " + what); }
    var hw = new HardwareInfo { GpuName = "Test Card NVIDIA", DriverVersion = "32.0.16.1088", VramMB = 24000 };
    Case(hw.DriverName() == "610.88" && HardwareInfo.DriverName("32.0.16.2101", "NVIDIA GeForce RTX 5060") == "621.01" && HardwareInfo.DriverName("32.0.15.6614", "NVIDIA X") == "566.14", "NVIDIA's own driver number: " + hw.DriverName());
    Case(HardwareInfo.DriverName("32.0.21030.2001", "NVIDIA GeForce RTX 5070") == "32.0.21030.2001" && HardwareInfo.DriverName("32.0.101.6078", "NVIDIA X") == "32.0.101.6078",
         "AMD's and Intel's numbers from before the card was changed aren't NVIDIA ones");
    Case(HardwareInfo.DriverName("32.0.21043.1", "AMD Radeon RX 9070") == "32.0.21043.1" && HardwareInfo.DriverName("unknown", "NVIDIA") == "unknown", "other drivers keep Windows' number");
    Case(HardwareService.ParseGpuLine("GPU NVIDIA GeForce RTX 4090 | 32.0.16.2147 | 24138 MB\r\nLOADED 1") is ("NVIDIA GeForce RTX 4090", "32.0.16.2147", 24138UL), "the preparer's first line");

    string exe = Path.Combine(dir, "T.exe"), rec = Path.Combine(dir, "glidepath_pipelines.bin"), log = Path.Combine(dir, "glidepath.log");
    File.WriteAllBytes(exe, new byte[5000]);
    void Recording(ulong exeSize) { var b = new byte[9000]; System.Text.Encoding.ASCII.GetBytes("GPPSO001").CopyTo(b, 0); BitConverter.GetBytes(exeSize).CopyTo(b, 8); File.WriteAllBytes(rec, b); }
    void Log(string driver, string line) => File.WriteAllText(log, $"--- Glidepath v0.8.1 ---\ngraphics memory: Test Card NVIDIA, 24000 MB on the card | driver {driver} (NVIDIA x)\n{line}\nCAUSE x\n");
    var memory = new GameMemory(paths);
    ShaderState State(WarmRecord? warm = null) { ShaderStateService.Refresh(g, hw, warm, memory); return g.Shaders; }
    Case(State() == ShaderState.NotRecorded, "no recording yet");
    Recording(5000);
    Case(State() == ShaderState.NeedsPreparing, "a recording and nothing known about it");
    Log("32.0.16.1088", "SHADERS: preload done 3.0 s after it started - 20 built");
    Case(State() == ShaderState.Ready, "played on this driver: " + g.CacheDetail);
    Log("32.0.16.1088", "SHADERS: no glidepath_pipelines.bin yet - this session records");
    Case(State() == ShaderState.Ready, "the first session built them all itself");
    Log("32.0.16.1088", "SHADERS: preload STOPPED after 5 built");
    Case(State() == ShaderState.Ready, "a session cut short: the one before it built them all on this driver");

    // the same in a folder nothing is remembered of
    dir = Path.Combine(tmp, "state2"); Directory.CreateDirectory(dir); g.BinDir = dir; memory = new GameMemory(paths);
    (exe, rec, log) = (Path.Combine(dir, "T.exe"), Path.Combine(dir, "glidepath_pipelines.bin"), Path.Combine(dir, "glidepath.log"));
    File.WriteAllBytes(exe, new byte[5000]); Recording(5000);
    Log("32.0.16.1088", "SHADERS: preload STOPPED after 5 built");
    Case(State() == ShaderState.NeedsPreparing, "the only session didn't build them all");
    Case(g.CacheDetail.EndsWith("(it's switched off), so prepare them now."), "Glidepath isn't installed here, so it builds nothing at the start: " + g.CacheDetail);
    string last = Path.Combine(dir, "glidepath.last-launch.log"), rolled = Path.Combine(dir, "glidepath.previous.log");
    Log("32.0.16.2147", "SHADERS: preload done 3.0 s after it started - 20 built"); File.Move(log, last, true);
    Log("32.0.16.1088", "SHADERS: preload STOPPED after 5 built");
    Case(State() == ShaderState.NeedsPreparing, "the session before ran on another driver");
    // each of these is a session that built everything, seen in a folder of its own
    int folder = 3;
    void Fresh(string text, string what, bool ready, string file = "glidepath.log")
    {
        string old = dir; dir = Path.Combine(tmp, "state" + folder++); Directory.CreateDirectory(dir); g.BinDir = dir;
        (exe, rec, log) = (Path.Combine(dir, "T.exe"), Path.Combine(dir, "glidepath_pipelines.bin"), Path.Combine(dir, "glidepath.log"));
        File.WriteAllBytes(exe, new byte[5000]); Recording(5000);
        File.WriteAllText(Path.Combine(dir, file), text);
        if (file != "glidepath.log") Log("32.0.16.1088", "SHADERS: preload STOPPED after 5 built");
        Case((State() == ShaderState.Ready) == ready, what + ": " + g.CacheDetail);
    }
    const string Head = "graphics memory: Test Card NVIDIA, 24000 MB on the card | driver 32.0.16.1088 (NVIDIA 610.88)\n";
    Fresh(Head + "SHADERS: the game's exe changed since the pipelines were recorded (1 -> 2) - old file kept as .old, recording anew\n", "the first session after a game update", true);
    Fresh(Head + "SHADERS: x.bin isn't a Glidepath pipeline file - starting a new one\n", "a damaged recording was started anew", true);
    Fresh("     4.923| " + Head + "  6809.858| SHADERS: preload done 3.0 s after it started\n", "log detail Everything puts a time in front", true);
    Fresh("SHADERS: preload done 3.0 s after it started\n", "a card whose log doesn't name the driver", true);
    Fresh(Head + "SHADERS: preload done 3.0 s after it started\n", "a long session's log is cut in two", true, "glidepath.previous.log");
    Fresh(Head + "SHADERS: preload done 3.0 s after it started\n", "the session before the last one", true, "glidepath.last-launch.log");
    // ... and it stays known after starts that say nothing: switched off, or a minute long
    File.WriteAllText(log, "Glidepath 0.8.1\neverything off\n"); File.Delete(Path.Combine(dir, "glidepath.last-launch.log"));
    Case(new GameMemory(paths).Built(dir) != null && State() == ShaderState.Ready, "remembered after a start with Glidepath off");
    File.SetLastWriteTimeUtc(rec, DateTime.UtcNow.AddHours(1));
    Case(State() == ShaderState.NeedsPreparing, "a recording that changed after the last session isn't in the cache");
    // what the text promises depends on the game's settings
    g.IsInstalled = true;
    foreach (var (text, builds) in new[] { ("[Glidepath]\nEnabled = 1\n", true), ("[Glidepath]\nEnabled = 0\n", false), ("[Shaders]\nPreload = 0\n", false), ("[Shaders]\nPreload = 1\n", true) })
    {
        File.WriteAllText(IniService.IniPath(g), text); State();
        Case(g.CacheDetail.Contains("at the game's next start") == builds && g.CacheDetail.Contains("prepare them now"), $"{text.Replace('\n', ' ')}: {g.CacheDetail}");
    }
    g.IsInstalled = false;

    dir = Path.Combine(tmp, "state2"); g.BinDir = dir;
    (exe, rec, log) = (Path.Combine(dir, "T.exe"), Path.Combine(dir, "glidepath_pipelines.bin"), Path.Combine(dir, "glidepath.log"));
    Log("32.0.16.2147", "SHADERS: preload done 3.0 s after it started - 20 built");
    Case(State() == ShaderState.NeedsPreparing && g.CacheDetail.Contains("621.47 → 610.88"), "played on another driver: " + g.CacheDetail);
    WarmRecord Warm(string driver, DateTime at) => new() { DriverVersion = driver, GpuName = hw.GpuName, PipelinesFileSize = 9000, WarmedAtUtc = at };
    Case(State(Warm("32.0.16.1088", DateTime.UtcNow)) == ShaderState.Ready, "prepared by the app on this driver");
    Case(State(Warm("32.0.16.2147", DateTime.UtcNow)) == ShaderState.NeedsPreparing, "prepared on another driver");
    string nv = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "NVIDIA", "DXCache");
    if (Directory.Exists(nv)) Case(State(Warm("32.0.16.1088", Directory.GetCreationTimeUtc(nv).AddDays(-1))) == ShaderState.NeedsPreparing, "prepared before the driver's cache was made anew");
    Recording(4000);
    Case(State(Warm("32.0.16.1088", DateTime.UtcNow)) == ShaderState.NotRecorded && g.RecordingOutdated, "recorded with another version of the game");

    // an antivirus that objects to the new DLL: the game keeps the one it has, or nothing is left behind
    {
        string game = Path.Combine(tmp, "av"); Directory.CreateDirectory(game);
        var a = new GameEntry { Id = "av", Name = "av", Engine = "DX12", ExeName = "T.exe", BinDir = game, ProxyDll = "winmm.dll", Spec = new ProfileSpec() };
        string dll = Path.Combine(game, "winmm.dll");
        byte[] fresh = File.ReadAllBytes(paths.CoreDll), old = System.Text.Encoding.ASCII.GetBytes("Another text file, for Glidepath v0.8.0.\n");
        IOException Virus() => new("virus", unchecked((int)0x800700E1));
        string? Install()
        {
            try { files.InstallOrUpdate(a, null, overwriteIni: false, evenIfLocked: true); return null; }
            catch (Exception ex) { return AntivirusService.Blocked(ex) ? ex.Message : "NOT THE ANTIVIRUS MESSAGE: " + ex; }
            finally { AntivirusService.Pretend = null; }
        }
        bool Has(byte[] want) => File.Exists(dll) && File.ReadAllBytes(dll).AsSpan().SequenceEqual(want);
        bool IsNew(string p) => File.Exists(p) && File.ReadAllBytes(p).AsSpan().SequenceEqual(fresh);

        File.WriteAllBytes(dll, old);
        AntivirusService.Pretend = p => { if (IsNew(p)) throw Virus(); };
        string? said = Install();
        Case(said != null && said.Contains("keeps the version it had") && Has(old), "refused before the old file was touched: " + said);
        Case(!File.Exists(Path.Combine(game, "glidepath_update.tmp")) && !Directory.Exists(Path.Combine(game, "glidepath_previous")) && !Directory.Exists(Path.Combine(game, "glidepath_previous.new")), "a refused update left files behind");
        AntivirusService.Pretend = p => { if (p == dll && IsNew(p)) { File.Delete(p); throw new FileNotFoundException(p); } };
        said = Install();
        Case(said != null && said.Contains("keeps the version it had") && Has(old), "taken away right after the copy, the old one is back: " + said);
        bool awake = false;
        AntivirusService.Pretend = p => { awake |= p == dll && IsNew(p); if (awake && p == dll) { File.Delete(p); throw Virus(); } };   // once it saw the new file, it takes whatever has that name
        said = Install();
        Case(said != null && said.Contains("isn't in the game"), "nothing under that name is allowed any more: " + said);
        Case(File.Exists(Path.Combine(game, "glidepath_previous", "winmm.dll")), "the old version isn't kept for 'Go back' when the game lost it: " + string.Join(", ", Directory.GetFileSystemEntries(game, "*", SearchOption.AllDirectories).Select(x => x[game.Length..])));
        Case(Install() == null && Has(fresh), "the next try installs it");

        // taken away before the game was started once: no log yet, only the app knows it was there
        var discovery = new GameDiscoveryService(paths); var none = new Dictionary<string, WarmRecord>();
        discovery.RefreshGameStatus(a, hw, none); Case(a.IsInstalled && !a.DllRemoved, "installed");
        File.Delete(dll); discovery.RefreshGameStatus(a, hw, none); Case(!a.IsInstalled && a.DllRemoved, "a DLL that went before the first start isn't noticed");
        VersionKeepService.SetLocked(a, true);
        CleanupService.ClearEverything(a, new PackService(paths), paths.ProfilesDir);
        Case(Directory.GetFileSystemEntries(game).Length == 0, "'Nothing of Glidepath is left' isn't true: " + string.Join(", ", Directory.GetFileSystemEntries(game).Select(Path.GetFileName)));
        discovery.RefreshGameStatus(a, hw, none); Case(!a.DllRemoved, "cleared, but still 'file removed'");

        // the version that is there is blocked (Windows Defender does that to 0.8.0's since 2026-12-23): nobody can read or copy it
        {
            string blocked = Path.Combine(tmp, "av3"); Directory.CreateDirectory(blocked);
            var b = new GameEntry { Id = "av3", Name = "av3", Engine = "DX12", ExeName = "T.exe", BinDir = blocked, ProxyDll = "winmm.dll", Spec = new ProfileSpec(), LatestVersion = "9.9.9" };
            string there = Path.Combine(blocked, "winmm.dll"), lockFile = Path.Combine(blocked, VersionKeepService.LockFile);
            void Block() => AntivirusService.Pretend = p => { if (File.Exists(p) && File.ReadAllBytes(p).AsSpan().SequenceEqual(old)) throw Virus(); };
            string? Update()
            {
                Block();
                try { files.InstallOrUpdate(b, null, overwriteIni: false, evenIfLocked: true); return null; } catch (Exception ex) { return ex.Message; } finally { AntivirusService.Pretend = null; }
            }
            File.WriteAllBytes(there, old);
            Case(Update()?.Contains("belongs to another mod") == true && File.ReadAllBytes(there).AsSpan().SequenceEqual(old), "a blocked file without Glidepath's settings beside it was replaced");
            // installed with an older app and never started: no log. Seen blocked once, it is known after the antivirus took it away
            File.WriteAllText(IniService.IniPath(b), "[Fix]\nSuballocate = 1\n");
            Block(); discovery.RefreshGameStatus(b, hw, none); AntivirusService.Pretend = null; File.Delete(there);
            discovery.RefreshGameStatus(b, hw, none); Case(b.DllRemoved && b.WantsUpdate, "never started, blocked, then taken away: not known any more");
            File.WriteAllBytes(there, old);
            File.WriteAllText(Path.Combine(blocked, "glidepath.log"), "--- Glidepath v0.8.0 ---\n"); File.WriteAllText(lockFile, "Version = 0.8.0\r\nMD5 = 00\r\n");
            Block(); discovery.RefreshGameStatus(b, hw, none); AntivirusService.Pretend = null;
            Case(b.DllRemoved && b.CanUpdate && b.IsLocked && b.WantsUpdate, "locked and blocked: 'Update games' isn't offered");
            b.ProxyDll = "dxgi.dll"; File.Move(there, Path.Combine(blocked, "dxgi.dll")); Block(); discovery.RefreshGameStatus(b, hw, none); AntivirusService.Pretend = null;
            Case(b.DllRemoved && b.Conflicts.Count == 0, "its own blocked dxgi.dll is taken for another mod: " + string.Join(" ", b.Conflicts));
            b.ProxyDll = "winmm.dll"; File.Move(Path.Combine(blocked, "dxgi.dll"), there);
            File.Delete(lockFile); Block(); discovery.RefreshGameStatus(b, hw, none); AntivirusService.Pretend = null;
            Case(b.DllRemoved && b.WantsUpdate && b.Conflicts.Count == 0, "blocked: 'Update games' offers it, and no other mod is blamed: " + string.Join(" ", b.Conflicts));
            File.WriteAllText(lockFile, "Version = 0.8.0\r\nMD5 = 00\r\n");
            string? why = Update();
            Case(why == null && File.ReadAllBytes(there).AsSpan().SequenceEqual(fresh), "the new version doesn't replace a blocked one: " + why);
            Case(File.ReadAllText(IniService.IniPath(b)) == "[Fix]\nSuballocate = 1\n" && !File.ReadAllText(lockFile).Contains("MD5 = 00") && !Directory.Exists(Path.Combine(blocked, "glidepath_previous")), "settings kept, locked to the new version, nothing half saved");
            discovery.RefreshGameStatus(b, hw, none); Case(b.IsInstalled && !b.DllRemoved && b.IsLocked, "installed again");
        }

        File.WriteAllText(IniService.IniPath(a), "[Fix]\nSuballocate = 1\n");   // settings chosen before installing
        string other = Path.Combine(tmp, "av2"); Directory.CreateDirectory(other); a.BinDir = other; File.WriteAllText(IniService.IniPath(a), "[Fix]\nSuballocate = 1\n");
        discovery.RefreshGameStatus(a, hw, none); Case(!a.DllRemoved, "settings chosen before the first install look like a removed file");
    }

    // the Manager itself is no game: not in its own folder, and not next to a game's smaller program
    {
        string own = Path.Combine(tmp, "Games", "Glidepath-9.9.9"); Directory.CreateDirectory(own);
        File.WriteAllBytes(Path.Combine(own, "GlidepathManager.exe"), new byte[3_000_000]); File.WriteAllBytes(Path.Combine(own, "glidepath-precompile.exe"), new byte[2_000_000]);
        Case(ScanService.FindMainExe(own, null) == null, "the Manager's own folder is taken for a game");
        File.WriteAllBytes(Path.Combine(own, "Game.exe"), new byte[1_600_000]);
        Case(Path.GetFileName(ScanService.FindMainExe(own, null)) == "Game.exe", "the Manager is taken for the game it was unpacked beside");
    }

    // only a real "everything off" file is taken for one: Essentials holds nothing but the switch either
    foreach (var (file, off) in new[] { ("Everything-Off.ini", true), ("Essentials.ini", false), ("Generic-DX12.ini", false) })
    {
        string p = Path.Combine(tmp, "off.ini"); File.Copy(Path.Combine(paths.ProfilesDir, file), p, true);
        Case(CleanupService.IsEverythingOff(p) == off, file + (off ? " isn't recognized" : " is taken for 'everything off'"));
        File.WriteAllText(p, File.ReadAllText(p).Replace("Enabled = 1", "Enabled = 0"));
        Case(CleanupService.IsEverythingOff(p) == off, file + " switched off");
    }
    Case(!CleanupService.IsEverythingOff(Path.Combine(tmp, "not there.ini")), "no file is 'everything off'");

    // S.T.A.L.K.E.R. 2's engine settings are the High-end set: on a PC with less memory the tune puts in the Any PC one, still the same setup
    {
        string setup = Path.Combine(paths.ProfilesDir, "Stalker2", "Stalker2.ini"), p = Path.Combine(dir, "glidepath.ini");
        File.Copy(setup, p, true);
        var pc = new HardwareInfo { VramMB = 12010, RamMB = 16000, LogicalProcessors = 16 };
        OptimizerService.FitNewSettings(files, g, pc);
        g.Spec = new ProfileSpec { DefaultProfile = "Stalker2/Stalker2.ini" }; g.Engine = "UE5";
        var plan = OptimizerService.Plan(g, pc, IniService.Read(p), null, null, EngineTweaksService.ReadSection(setup, EngineTweaksService.Section));
        Case(plan.EngineLines is { Count: > 0 }, "the tune leaves the High-end set on a PC with 16 GB of RAM");
        int k = 0; var lines = plan.EngineLines ?? new List<string>();
        files.EditSection(g, EngineTweaksService.Section, line => { string? key = line.Split('=')[0].Trim(); k++; return lines.FirstOrDefault(l => l.StartsWith(key + "=")) is { } keep ? keep : "; " + line; });
        Case(SetupService.SameFixes(p, setup), "tuned for a smaller PC, Stalker 2 counts as another setup"); g.Engine = "DX12";
        g.Spec = null;
    }

    // what a tested setup leaves off after a bad test isn't offered with one click
    {
        var tested = IniService.Read(Path.Combine(paths.ProfilesDir, "LiesOfP", "LiesOfP.ini"));
        var sum = new LogSummary { HasLog = true }; sum.StatsWindows.Add(new()); sum.LeftWithGame["heap flags 0x8"] = 500;
        g.HasRecipesInstalled = true; g.Spec = new ProfileSpec { DefaultProfile = "LiesOfP/LiesOfP.ini" };
        var with = StutterAnalysisService.Analyze(g, sum, tested, hw, null, tested).Groups.SelectMany(x => x.Changes).ToList();
        var without = StutterAnalysisService.Analyze(g, sum, tested, hw).Groups.SelectMany(x => x.Changes).ToList();
        Case(!with.Any(c => c.Key is "Ahead" or "SuballocateZeroed") && without.Count >= with.Count, "Lies of P: offered " + string.Join(", ", with.Select(c => c.Key)));
        g.HasRecipesInstalled = false; g.Spec = null;
    }

    // a recipe holds no layout that is a whole shader, and no pipeline that would need one
    {
        static byte[] Rec(char kind, byte[] pay) => new[] { (byte)kind }.Concat(BitConverter.GetBytes(pay.Length)).Concat(pay).ToArray();
        static byte[] Dxbc(string part) { var b = new byte[64]; System.Text.Encoding.ASCII.GetBytes("DXBC").CopyTo(b, 0); BitConverter.GetBytes(1).CopyTo(b, 28); BitConverter.GetBytes(40).CopyTo(b, 32); System.Text.Encoding.ASCII.GetBytes(part).CopyTo(b, 40); return b; }
        static byte[] Pipe(ulong layout) => new byte[4].Concat(BitConverter.GetBytes(0)).Concat(BitConverter.GetBytes(8)).Concat(BitConverter.GetBytes(layout)).ToArray();
        var all = System.Text.Encoding.ASCII.GetBytes("GPPSO001").Concat(BitConverter.GetBytes(5000UL))
            .Concat(Rec('R', BitConverter.GetBytes(11UL).Concat(Dxbc("RTS0")).ToArray())).Concat(Rec('R', BitConverter.GetBytes(22UL).Concat(Dxbc("DXIL")).ToArray()))
            .Concat(Rec('P', Pipe(11))).Concat(Rec('P', Pipe(22))).Concat(Rec('P', Pipe(22))).Concat(Rec('P', Pipe(11))).ToArray();
        string from = Path.Combine(tmp, "rec.bin"), to = Path.Combine(tmp, "recipe.bin"); File.WriteAllBytes(from, all); RecipeService.Make(from, to);
        byte[] made = File.ReadAllBytes(to); int r = 0, p2 = 0;
        for (int i = 16; i + 5 <= made.Length; i += 5 + BitConverter.ToInt32(made, i + 1)) { if (made[i] == 'R') r++; if (made[i] == 'P') p2++; }
        Case(r == 1 && p2 == 2, $"a recipe with {r} layouts and {p2} pipelines, wanted 1 and 2");
    }

    // a report never holds the other windows' titles (0.6.9 to 0.8.0 logged them) or the Windows user name
    File.WriteAllText(log, "FOCUS: at 10.0 ms another window took the foreground: class 'Chrome_WidgetWin_1' title 'My bank - it's\nprivate' pid 1234 chrome.exe\nnext line " + Environment.UserName + "\n");
    File.WriteAllText(IniService.IniPath(g), "[Fix]\nSuballocate = 1\n");
    string zip = Path.Combine(tmp, "report.zip"); SessionService.ExportReport(g, hw, zip, "x");
    using (var z = System.IO.Compression.ZipFile.OpenRead(zip))
        foreach (var e in z.Entries)
        {
            string t = new StreamReader(e.Open()).ReadToEnd();
            Case(!t.Contains("private") && !t.Contains("bank") && !t.Contains("chrome.exe"), "the report still holds a window title: " + e.FullName);
            if (e.Name == "glidepath.log") Case(t.Contains("another window took the foreground") && t.Contains("next line"), "the report lost more than the title");
        }

    // the tested setup is recognized whatever the card, the player's own keys and lines that only repeat a built-in value; a fix switched off isn't
    foreach (string profile in Directory.GetFiles(paths.ProfilesDir, "*.ini", SearchOption.AllDirectories).Where(p => !p.Contains("CSharpLoader") && !p.EndsWith("Everything-Off.ini")))
        foreach (var card in cards)
        {
            string ip = IniService.IniPath(g); File.Copy(profile, ip, true);
            OptimizerService.FitNewSettings(files, g, new HardwareInfo { VramMB = card.Vram, RamMB = card.Ram });
            files.Write(g, new[] { ("FrameRate", "MaxFps", "90"), ("Advanced", "CaptureKey", "F9"), ("Shaders", "Record", "1"), ("Advanced", "CacheCores", "auto") });
            Case(SetupService.SameFixes(ip, profile), $"{Path.GetFileName(profile)} on {card.Name}: not recognized as the tested setup");
            files.Write(g, new[] { ("Shaders", "Preload", "0") });
            Case(!SetupService.SameFixes(ip, profile), $"{Path.GetFileName(profile)} on {card.Name}: a fix switched off isn't noticed");
        }

    // safe mode is over as soon as glidepath.ini changed, like in the DLL
    string sm = SafeModeService.StatePath(g), ini = IniService.IniPath(g);
    File.WriteAllText(sm, $"[T.exe]\nLevel=1\nReason=x\nIniStamp={File.GetLastWriteTimeUtc(ini).ToFileTimeUtc():X}\n");
    Case(SafeModeService.Get(g)?.Level == 1, "safe mode isn't seen");
    File.SetLastWriteTimeUtc(ini, DateTime.UtcNow.AddMinutes(1));
    Case(SafeModeService.Get(g) == null, "safe mode still shown after the settings changed");

    // another DirectX 12 mod: DirectX 12 isn't loaded early
    File.Copy(Path.Combine(paths.ProfilesDir, "Essentials.ini"), ini, true); File.WriteAllText(Path.Combine(dir, "d3d12.dll"), "x");
    OptimizerService.FitNewSettings(files, g, hw);
    Case(IniService.Read(ini)["Advanced:LoadD3D12Early"] == "0", "LoadD3D12Early stays on beside a d3d12.dll mod");

    // "Clear everything" in a folder without Glidepath leaves nothing that would switch the next install off
    CleanupService.ClearEverything(g, new PackService(paths), paths.ProfilesDir);
    Case(!File.Exists(ini) && !File.Exists(rec), "clear everything left files without Glidepath being there");
}
// ---- the app's texts in every language: alone, joined with others and with their {0} pieces filled in, as the app does
if (Part("texts"))
{
    var th = new Thread(() => { Texts.Run(Check, ref runs); });
    th.SetApartmentState(ApartmentState.STA); th.Start(); th.Join();
}
try { Directory.Delete(tmp, true); } catch { }
Console.WriteLine(bad == 0 ? $"ALL PASSED ({runs} cases)" : $"{bad} FAILED ({runs} cases)");
return bad == 0 ? 0 : 1;
