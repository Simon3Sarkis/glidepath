# run_rtzerotest.py <winmm.dll> <glidepath.ini> <work folder> <SuballocateRenderTargets value> [seconds] [hold] [debug]
# Runs rtzerotest with the game's own settings and one value of the option. The work folder is made new.
import os, re, shutil, subprocess, sys
dll, ini, work, value = sys.argv[1:5]; secs = sys.argv[5] if len(sys.argv) > 5 else "20"; hold = sys.argv[6] if len(sys.argv) > 6 else "0"; dbg = sys.argv[7:8]
here = os.path.dirname(os.path.abspath(__file__))
if os.path.exists(work): sys.exit("the work folder exists already: " + work)
os.makedirs(work)
shutil.copy(os.path.join(here, "out", "rtzerotest.exe"), work); shutil.copy(dll, os.path.join(work, "winmm.dll"))
t = open(ini, encoding="utf-8", errors="replace").read()
t = re.sub(r"(?m)^SuballocateRenderTargets\s*=.*\n?", "", t).replace("[Fix]", "[Fix]\nSuballocateRenderTargets = " + value, 1)
open(os.path.join(work, "glidepath.ini"), "w", encoding="utf-8").write(t)
r = subprocess.run([os.path.join(work, "rtzerotest.exe"), secs, hold] + dbg, cwd=work, capture_output=True, text=True, timeout=int(secs) + 90)
print("value", value, "| exit", r.returncode); print("\n".join(r.stdout.splitlines()[-(int(os.environ.get("RTZ_LINES", "3"))):]))
