"""Builds tools/tunetest once and runs its parts side by side. Exit code 1 if anything fails.
   python tools/tunetest/run.py"""
import pathlib, subprocess, sys

sys.stdout.reconfigure(encoding="utf-8", errors="replace")
here = pathlib.Path(__file__).resolve().parent
repo = here.parent.parent
r = subprocess.run(["dotnet", "build", str(here / "tunetest.csproj"), "-c", "Release", "-v", "q", "-nologo"], capture_output=True, text=True)
if r.returncode:
    sys.exit(r.stdout[-3000:])
exe = next((here / "bin" / "Release").rglob("tunetest.exe"))
shares = {"tune": 2, "install": 6, "files": 1, "state": 1, "texts": 1}   # the long parts in several shares
runs = [(part, f"{part} {nr + 1}/{of}" if of > 1 else part,
         subprocess.Popen([str(exe), str(repo), f"--part={part}", f"--of={of}", f"--nr={nr}"], stdout=subprocess.PIPE, text=True, encoding="utf-8", errors="replace"))
        for part, of in shares.items() for nr in range(of)]
bad = 0
for part, name, p in runs:
    out = p.communicate()[0].strip()
    print(f"{name:12s} {out}")
    bad += p.returncode != 0
sys.exit(1 if bad else 0)
