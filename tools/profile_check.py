"""Checks the profiles: a profile lists only what differs from Glidepath's built-in values.

The built-in value of a setting is what the DLL uses when the line is missing, read here from the
GetPrivateProfile calls in the source. Reports, for every glidepath.ini under profiles/:
  - a line that repeats the built-in value (allowed when a comment starting with "; kept:" says why),
  - a setting the DLL doesn't know (a typo),
and, for the Manager, a built-in value in SettingDefs.cs that isn't the DLL's.
tools/dll_defaults.json is the list the profiles were made with: a built-in value that changes would
change every game whose profile leaves it out, so that fails too, naming those games. Put the old value
in their profiles (or decide it is meant), then run with --accept.

Usage: python tools/profile_check.py [--accept]      Exit code 1 if anything is wrong."""
import json, pathlib, re, sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
FREE = {"UE.SystemSettings", "UE.Live.Set", "UE.Console", "UE.Commands", "UE.Symbols", "Environment"}   # any line goes: not Glidepath's own settings
SAVED = ROOT / "tools" / "dll_defaults.json"


def dll_defaults():
    """{'Section:Key': built-in value as text}; None = read with different or computed values."""
    src = {p.name: p.read_text(encoding="utf-8", errors="replace") for p in ROOT.glob("*.cpp")}
    main = src["glidepath.cpp"]
    body = re.search(r"struct Config\s*\{(.*?)\n\};", main, re.S).group(1)
    cfg = {m[1]: m[2].strip().strip('"') for m in re.finditer(r"^\s*(?:int|char)\s+(\w+)(?:\[\d+\])?\s*=\s*([^;]+);", body, re.M)}
    sec = {"fix": "Fix", "adv": "Advanced", "rfx": "Reflex", "fps": "FrameRate", "INI_FIX": "Fix", "INI_ADV": "Advanced"}
    names = {"KEY_SUBALLOCATE": "Suballocate"}
    out = {}
    call = re.compile(r'GetPrivateProfile(Int|String)A\(\s*("[^"]*"|\w+)\s*,\s*("[^"]*"|\w+)\s*,\s*("[^"]*"|[\w.\-]+)\s*,')
    for name, t in src.items():
        for m in call.finditer(t):
            if name == "safemode.cpp" and m[2] == "s_sec": continue   # its own state file, not the settings
            s = m[2].strip('"') if m[2][0] == '"' else sec.get(m[2])
            k = m[3].strip('"') if m[3][0] == '"' else names.get(m[3])
            if not s or not k: continue
            d = m[4]
            if d[0] == '"': d = d.strip('"')
            elif d.startswith("fb."): d = cfg[d[3:]]
            elif not re.fullmatch(r"-?\d+", d):
                c = re.search(r"static const \w+ " + re.escape(d) + r"\s*=\s*(-?\d+)\s*;", t)
                d = c[1] if c else None
            key = f"{s}:{k}"
            out[key] = d if key not in out or out[key] == d else None
    return out


def read(path):
    """[(section, key, value, the comment lines right above)] - the first of two equal keys counts, as in Windows."""
    sec, seen, rows, note = "", set(), [], []
    for raw in pathlib.Path(path).read_text(encoding="utf-8-sig").splitlines():
        l = raw.strip()
        if l.startswith(";"): note.append(l); continue
        if l.startswith("[") and l.endswith("]"): sec = l[1:-1].strip()
        elif "=" in l:
            k, v = (x.strip() for x in l.split("=", 1))
            if (sec.lower(), k.lower()) not in seen:
                seen.add((sec.lower(), k.lower())); rows.append((sec, k, v, note))
        note = []
    return rows


def profiles():
    return sorted(p for p in (ROOT / "profiles").rglob("*.ini") if "files" not in p.relative_to(ROOT / "profiles").parts)


def main():
    d = dll_defaults(); low = {k.lower(): v for k, v in d.items()}; bad = []
    total = 0
    for p in profiles():
        name = p.relative_to(ROOT / "profiles").as_posix()
        for s, k, v, note in read(p):
            total += 1
            if s in FREE: continue
            key = f"{s}:{k}".lower()
            if key not in low: bad.append(f"{name}: [{s}] {k} isn't a setting the DLL reads")
            elif low[key] is not None and low[key] == v and not any(n.startswith("; kept:") for n in note):
                bad.append(f"{name}: [{s}] {k} = {v} only repeats the built-in value")
    defs = (ROOT / "launcher" / "Models" / "SettingDefs.cs").read_text(encoding="utf-8")
    for m in re.finditer(r'new\(G\w+,\s*"(\w[\w.]*)",\s*"(\w+)",.*?SettingKind\.\w+,\s*"([^"]*)"', defs, re.S):
        v = low.get(f"{m[1]}:{m[2]}".lower(), "?")
        if v is not None and v != m[3]: bad.append(f"SettingDefs.cs: [{m[1]}] {m[2]} says {m[3]!r}, the DLL uses {v!r}")
    if "--accept" in sys.argv or not SAVED.exists():
        SAVED.write_text(json.dumps(dict(sorted(d.items())), indent=1) + "\n", encoding="utf-8", newline="\n")
    old = json.loads(SAVED.read_text(encoding="utf-8"))
    for k in sorted(set(old) | set(d)):
        if k in old and old[k] != d.get(k):
            left = [p.stem for p in profiles() if not any(f"{s}:{n}".lower() == k.lower() for s, n, _, _ in read(p))]
            bad.append(f"the built-in value of {k} changed ({old[k]} -> {d.get(k, 'no longer read')}); left out in: {', '.join(left)}")
    print("\n".join(bad))
    print(f"{len(profiles())} profiles, {total} lines, {len(d)} settings known to the DLL: " + (f"{len(bad)} problems" if bad else "OK"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
