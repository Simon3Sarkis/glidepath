# run_shapetest.py <winmm.dll> <glidepath.ini> <work folder> <plugin pipelines> [shaders] [seconds to wait] [Key=Value ...]
# Runs shapetest with a game's own settings and reads Glidepath's log. The work folder is made new.
import os, random, re, shutil, subprocess, sys
dll, ini, work, plugins = sys.argv[1:5]
shaders = sys.argv[5] if len(sys.argv) > 5 else "1500"; secs = sys.argv[6] if len(sys.argv) > 6 else "20"
here = os.path.dirname(os.path.abspath(__file__))
if os.path.exists(work): sys.exit("the work folder exists already: " + work)
os.makedirs(work)
for n in ("shapetest.exe", "dxcompiler.dll", "dxil.dll"): shutil.copy(os.path.join(here, "out", n), work)
shutil.copy(dll, os.path.join(work, "winmm.dll"))
t = open(ini, encoding="utf-8", errors="replace").read()
for k in ("PreloadMessage", "HitchRecorder", "Diagnose"): t = re.sub(r"(?m)^%s\s*=.*\n?" % k, "", t)
t = re.sub(r"(?ms)^(\[UE\]\n.*?^Enabled\s*=\s*)1", r"\g<1>0", t, count=1); t = re.sub(r"(?m)^RemoveBlock\s*=\s*1", "RemoveBlock = 0", t)   # never write a real game's Engine.ini from a test
for kv in sys.argv[7:]:   # more settings to change for the test, as Key=Value
    k, val = kv.split("=", 1); t, n = re.subn(r"(?m)^%s\s*=.*$" % re.escape(k), "%s = %s" % (k, val), t)
    if not n: sys.exit("no " + k + " in the settings file")
open(os.path.join(work, "glidepath.ini"), "w", encoding="utf-8").write(t)
r = subprocess.run([os.path.join(work, "shapetest.exe"), plugins, shaders, str(random.randrange(1, 1000000)), secs], cwd=work, capture_output=True, text=True, timeout=int(secs) + 240)
print("plugins", plugins, "| exit", r.returncode); print(r.stdout.strip())
log = open(os.path.join(work, "glidepath.log"), encoding="utf-8", errors="replace").read().splitlines()
for l in log:
    if l.startswith(("AHEAD FILE:", "AHEAD (live compute): started")): print("   " + l[:230])
for l in [l for l in log if l.startswith("AHEAD (live compute):") and "built" in l][-1:]: print("   " + l[:260])
