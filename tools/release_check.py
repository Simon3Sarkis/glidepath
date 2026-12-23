"""Checks a Glidepath download (a release zip, a Nexus zip or a folder) before it is shared.

Every program of ours in it (a Windows .dll / .exe / .bin with "Glidepath" in its file name or its texts):
  - has version information: name, description and version, none of them blank. Antivirus heuristics count a
    nameless DLL under a system name (winmm.dll, version.dll) against it: 0.8.0 without it had 11 flags of 70
    on VirusTotal after eight days, the same DLL with it 2 of 68 after three days.
  - isn't a development build ("build.bat dev", "build_precompile.bat dev"): those have tools players don't need.
Programs of others need version information too; the one that has none, the Wukong pack's loader (version.dll),
is known by its SHA-256. GpFix.dll and GpWarm.dll have blank version information, which is only reported:
rebuilding them needs a play test.

Every glidepath.ini / profile .ini: diagnostics off, CacheCores = 0. Every recipe: no shader code of the game in it.

And asks Windows Defender (report only: nothing is removed). Its verdict can change days later, when its
cloud has looked at the file: the 0.8.0 Nexus DLL was clean on 2026-12-20 and "Program:Win32/Contebrew.A!ml"
on 2026-12-23. So run this again on the files that are out there, and report a false alarm to Microsoft
(https://www.microsoft.com/wdsi/filesubmission) as soon as it shows. --no-defender skips it.

Usage: python tools/release_check.py <zip, folder or file> [...] [--version 0.8.1]
Exit code 1 if anything fails. Needs pefile (pip install pefile)."""
import hashlib, os, pathlib, re, subprocess, sys, zipfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import recipe_records

try:
    import pefile
except ImportError:
    sys.exit("release_check: needs pefile (pip install pefile)")

# version.dll of B1CSharpLoader 0.0.8 (Black Myth: Wukong pack), shipped unchanged: the only program that may have no
# version information
WUKONG_LOADER = "7af04fb8b356b6089f1cf9eb84654633b9baa04a5f69c5f8f603a12227c6a4f5"
BLANK_FOR_NOW = ("gpfix.dll", "gpwarm.dll")   # our C# mods in that pack
# texts only a development build has: the log lines of keyprobe.cpp (DLL), the rule check of shaderlib.cpp (preparer)
DEV_ONLY = {b"KEYLOG:": "build.bat dev", b"RULECHECK ": "build_precompile.bat dev"}
NEEDED = {"ProductName": "name", "FileDescription": "description", "ProductVersion": "version"}
DIAG_KEYS = ("Diagnose", "HitchRecorder", "WaitWho", "Timeline", "GpuTimer", "GpuListOps", "ExceptionLog")


def entries(target):
    p = pathlib.Path(target)
    if p.is_dir():
        for f in sorted(p.rglob("*")):
            if f.is_file():
                yield f.relative_to(p).as_posix(), f.read_bytes()
    elif not zipfile.is_zipfile(p):          # a single file
        yield p.name, p.read_bytes()
    else:
        with zipfile.ZipFile(p) as z:
            for n in z.namelist():
                if not n.endswith("/"):
                    yield n, z.read(n)


def version_info(data):
    pe = pefile.PE(data=data, fast_load=True)
    pe.parse_data_directories([pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_RESOURCE"]])
    out = {}
    for fi in getattr(pe, "FileInfo", None) or []:
        for s in fi:
            for st in getattr(s, "StringTable", []):
                out.update({k.decode(errors="replace"): v.decode(errors="replace") for k, v in st.entries.items()})
    return out


def ours(base, data):
    """Glidepath's own programs: their file name says so, or the text does (C# keeps its texts as UTF-16)."""
    return base.startswith("glidepath") or b"Glidepath" in data or "Glidepath".encode("utf-16-le") in data


def program(name, data, vi, want_version):
    """(problems, note) for one Windows program with the version information vi."""
    base = name.rsplit("/", 1)[-1].lower()
    v = {k: vi.get(k, "").strip() for k in NEEDED}
    if not v["ProductVersion"].strip("0."):
        v["ProductVersion"] = ""          # 0.0.0.0 says nothing either
    missing = [what for k, what in NEEDED.items() if not v[k]]
    note = f"{name}: {v['ProductName'] or '?'} {v['ProductVersion'] or '?'} (md5 {hashlib.md5(data).hexdigest()[:8]})"
    if hashlib.sha256(data).hexdigest() == WUKONG_LOADER:
        return [], f"{name}: B1CSharpLoader 0.0.8, no version information - shipped unchanged"
    if base in BLANK_FOR_NOW and missing:
        return [], f"{name}: blank version information ({', '.join(missing)}) - a rebuild needs a play test"
    if ours(base, data) or base in BLANK_FOR_NOW:
        bad = []
        if missing:
            bad.append(f"{name}: no {', '.join(missing)} in its version information" if vi else f"{name}: NO version information")
        ver = v["ProductVersion"].split("+")[0]          # .NET adds the commit: 0.8.1+58a70cc
        if want_version and ver and ver != want_version and base not in BLANK_FOR_NOW:   # the C# mods have versions of their own
            bad.append(f"{name}: version {ver}, expected {want_version}")
        bad += [f"{name}: a development build ({how}), or one from before 0.8.1" for text, how in DEV_ONLY.items() if text in data]
        return bad, note
    if base == "version.dll":
        return [f"{name}: neither Glidepath nor the Wukong pack's loader (another SHA-256)"], note
    return ([] if any(x.strip() for x in vi.values()) else [f"{name}: NO version information"]), note


def ini_problems(text):
    bad, sec = [], ""
    for line in text.splitlines():
        s = line.strip()
        m = re.match(r"^\[(.+)\]$", s)
        if m:
            sec = m.group(1)
            continue
        m = re.match(r"^([A-Za-z0-9_.]+)\s*=\s*(.*?)\s*$", s)
        if not m:
            continue
        k, v = m.group(1), m.group(2)
        if sec == "Diagnostics" and k in DIAG_KEYS and v not in ("0", ""):
            bad.append(f"[Diagnostics] {k} = {v} (must be 0 in a download)")
        if k == "CacheCores" and v != "0":
            bad.append(f"CacheCores = {v} (must be 0)")
    return bad


def check(target, want_version=None):
    fails, notes = [], []
    for name, data in entries(target):
        base = name.rsplit("/", 1)[-1]
        low = base.lower()
        if data[:2] == b"MZ" and low.endswith((".dll", ".exe", ".bin")):
            try:
                vi = version_info(data)
            except Exception as e:  # not a readable program file
                fails.append(f"{name}: unreadable program file ({e})")
                continue
            bad, note = program(name, data, vi, want_version)
            fails += bad
            notes.append(note)
        elif low.endswith(".bin"):
            why = recipe_records.shader_code_in(data)
            if why:
                fails.append(f"{name}: {why} - never share it")
        elif low.endswith(".ini"):
            text = data.decode("utf-8-sig", errors="replace")
            fails += [f"{name}: {b}" for b in ini_problems(text)]
    return fails, notes


def defender(target):
    """(problem, note) from Windows Defender for a zip, folder or file; it only reports, nothing is removed."""
    exe = pathlib.Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "Windows Defender" / "MpCmdRun.exe"
    if not exe.exists():
        return None, "Windows Defender isn't on this PC: NOT scanned"
    try:
        r = subprocess.run([str(exe), "-Scan", "-ScanType", "3", "-File", str(pathlib.Path(target).resolve()),
                            "-DisableRemediation"], capture_output=True, text=True, errors="replace", timeout=900)
    except (OSError, subprocess.TimeoutExpired) as e:
        return None, f"Windows Defender couldn't be asked ({e}): NOT scanned"
    names = sorted(set(re.findall(r"^Threat\s*:\s*(.+?)\s*$", r.stdout, re.M)))
    if names:
        return "Windows Defender flags it: " + ", ".join(names), None
    if "found no threats" in r.stdout:
        return None, "Windows Defender: no threats"
    return None, "Windows Defender gave no answer: NOT scanned (" + " ".join(r.stdout.split())[-160:] + ")"


def safe_mode_lists():
    """The Manager's list of what safe mode turns off must name everything safemode.cpp's GROUPS does."""
    root = pathlib.Path(__file__).resolve().parent.parent
    cpp = (root / "safemode.cpp").read_text(encoding="utf-8")
    cs = (root / "launcher/Services/SafeModeService.cs").read_text(encoding="utf-8-sig")
    cpp = cpp[cpp.index("GROUPS[] ="):]
    dll = set(re.findall(r'\{ "([\w.]+)", "(\w+)", "([^"]*)", "([^"]*)" \}', cpp[:cpp.index("\n};")]))   # [UE.Live] has a dot
    app = set(re.findall(r'\("([\w.]+)", "(\w+)", "([^"]*)", "([^"]*)"\)', cs))
    return [f"safe mode: [{s}] {k} is missing or different in SafeModeService.cs" for s, k, _, _ in sorted(dll - app)]


def main(argv):
    want = None
    ask_defender = "--no-defender" not in argv
    argv = [a for a in argv if a != "--no-defender"]
    if "--version" in argv:
        i = argv.index("--version")
        want = argv[i + 1]
        argv = argv[:i] + argv[i + 2:]
    if not argv:
        sys.exit(__doc__)
    bad = 0
    for f in safe_mode_lists():
        print("  FAIL", f)
        bad += 1
    for t in argv:
        fails, notes = check(t, want)
        if ask_defender:
            problem, note = defender(t)
            (fails if problem else notes).append(problem or note)
        print(f"== {t}: {'OK' if not fails else 'FAILED'}")
        for n in notes:
            print("   ", n)
        for f in fails:
            print("  FAIL", f)
        bad += bool(fails)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
