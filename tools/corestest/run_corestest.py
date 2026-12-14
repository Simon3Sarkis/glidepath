# run_corestest.py <winmm.dll> <work folder> <CacheCores value: 0 | 1 | auto | pin> <plain | group> [seconds] [none | mask | one: what the test does by itself, for CacheCores = 0]
# Runs corestest with Glidepath beside it and one CacheCores setting. The work folder is made new.
import os, shutil, subprocess, sys
dll, work, value, engine = sys.argv[1:5]; secs = sys.argv[5] if len(sys.argv) > 5 else "12"; own = sys.argv[6:7]
here = os.path.dirname(os.path.abspath(__file__))
if os.path.exists(work): sys.exit("the work folder exists already: " + work)
os.makedirs(work); shutil.copy(os.path.join(here, "out", "corestest.exe"), work); shutil.copy(dll, os.path.join(work, "winmm.dll"))
open(os.path.join(work, "glidepath.ini"), "w").write("[Advanced]\nCacheCores = %s\nLogging = 2\n[Diagnostics]\nHitchRecorder = 0\n" % value)
r = subprocess.run([os.path.join(work, "corestest.exe"), secs, engine] + own, cwd=work, capture_output=True, text=True, timeout=int(secs) + 60)
print("CacheCores = %-4s | exit %d | %s" % (value, r.returncode, (r.stdout.strip().splitlines() or ["no output"])[-1]))
if os.environ.get("CORES_LOG"):
    for l in open(os.path.join(work, "glidepath.log"), errors="replace"):
        if l.startswith(("CORES", "CPU:")): print("   log:", l.rstrip()[:300])
