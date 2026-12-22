"""Checks a Glidepath download (a release zip, a Nexus zip or a folder) before it is shared.

Every program file of ours (.dll / .exe / .bin that is a Windows program) must carry version
information - name, description, version - because antivirus heuristics count a nameless DLL
under a system name (winmm.dll, version.dll) against it: the 0.8.0 downloads went from 15-20
flags of ~67 on VirusTotal to 1 with only this added. Third-party files the package ships
unchanged (B1CSharpLoader's version.dll) are listed in THIRD_PARTY and only reported.

Also checks every glidepath.ini / profile .ini in it: diagnostics off, CacheCores = 0.

Usage: python tools/release_check.py <zip, folder or file> [...] [--version 0.8.1]
Exit code 1 if anything fails. Needs pefile (pip install pefile)."""
import hashlib, io, pathlib, re, sys, zipfile

try:
    import pefile
except ImportError:
    sys.exit("release_check: needs pefile (pip install pefile)")

# shipped unchanged from their own projects; reported, never edited
THIRD_PARTY = {"version.dll": "B1CSharpLoader (Black Myth: Wukong C# loader)"}
OURS_PREFIX = ("Glidepath",)        # ProductName of our own files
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
            third = THIRD_PARTY.get(low) if not vi.get("ProductName", "").startswith(OURS_PREFIX) else None
            if third and not vi:
                notes.append(f"{name}: third-party ({third}), no version information - shipped unchanged")
                continue
            if not vi:
                fails.append(f"{name}: NO version information")
                continue
            prod = vi.get("ProductName", "")
            if prod.startswith(OURS_PREFIX) and want_version and not vi.get("ProductVersion", "").startswith(want_version):
                fails.append(f"{name}: ProductVersion {vi.get('ProductVersion')!r}, expected {want_version}")
            notes.append(f"{name}: {prod or '?'} {vi.get('ProductVersion', '?')} (md5 {hashlib.md5(data).hexdigest()[:8]})")
        elif low.endswith(".ini"):
            text = data.decode("utf-8-sig", errors="replace")
            fails += [f"{name}: {b}" for b in ini_problems(text)]
    return fails, notes


def safe_mode_lists():
    """The Manager's list of what safe mode turns off must name everything safemode.cpp's GROUPS does."""
    root = pathlib.Path(__file__).resolve().parent.parent
    cpp = (root / "safemode.cpp").read_text(encoding="utf-8")
    cs = (root / "launcher/Services/SafeModeService.cs").read_text(encoding="utf-8-sig")
    cpp = cpp[cpp.index("GROUPS[] ="):]
    dll = set(re.findall(r'\{ "(\w+)", "(\w+)", "([^"]*)", "([^"]*)" \}', cpp[:cpp.index("\n};")]))
    app = set(re.findall(r'\("(\w+)", "(\w+)", "([^"]*)", "([^"]*)"\)', cs))
    return [f"safe mode: [{s}] {k} is missing or different in SafeModeService.cs" for s, k, _, _ in sorted(dll - app)]


def main(argv):
    want = None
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
        print(f"== {t}: {'OK' if not fails else 'FAILED'}")
        for n in notes:
            print("   ", n)
        for f in fails:
            print("  FAIL", f)
        bad += bool(fails)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
