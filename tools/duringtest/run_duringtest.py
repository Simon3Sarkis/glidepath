# run_duringtest.py <winmm.dll> <glidepath.ini> <work folder> <AheadDuringCompile value> [screen seconds] [shaders] [AheadThreads] [Key=Value ...]
# Runs duringtest with a game's own settings and one value of the option, and reads Glidepath's log. The work folder is made new.
import os, random, re, shutil, subprocess, sys
dll, ini, work, value = sys.argv[1:5]
secs = sys.argv[5] if len(sys.argv) > 5 else "25"; shaders = sys.argv[6] if len(sys.argv) > 6 else "1500"; threads = sys.argv[7] if len(sys.argv) > 7 else "0"
here = os.path.dirname(os.path.abspath(__file__))
if os.path.exists(work): sys.exit("the work folder exists already: " + work)
os.makedirs(work)
for n in ("duringtest.exe", "dxcompiler.dll", "dxil.dll"): shutil.copy(os.path.join(here, "out", n), work)
shutil.copy(dll, os.path.join(work, "winmm.dll"))
t = open(ini, encoding="utf-8", errors="replace").read()
for k in ("AheadDuringCompile", "AheadThreads", "PreloadMessage", "HitchRecorder", "Diagnose"): t = re.sub(r"(?m)^%s\s*=.*\n?" % k, "", t)
t = re.sub(r"(?ms)^(\[UE\]\n.*?^Enabled\s*=\s*)1", r"\g<1>0", t, count=1); t = re.sub(r"(?m)^RemoveBlock\s*=\s*1", "RemoveBlock = 0", t)   # never write a real game's Engine.ini from a test
t = t.replace("[Shaders]", "[Shaders]\nAheadDuringCompile = %s\nAheadThreads = %s\nPreloadMessage = 2" % (value, threads), 1)
for kv in sys.argv[8:]:   # more settings to change for the test, as Key=Value
    k, val = kv.split("=", 1); t, n = re.subn(r"(?m)^%s\s*=.*$" % re.escape(k), "%s = %s" % (k, val), t)
    if not n: sys.exit("no " + k + " in the settings file")
open(os.path.join(work, "glidepath.ini"), "w", encoding="utf-8").write(t)
r = subprocess.run([os.path.join(work, "duringtest.exe"), secs, shaders, str(random.randrange(1, 1000000))], cwd=work, capture_output=True, text=True, timeout=int(secs) + 240)
print("AheadDuringCompile", value, "| AheadThreads", threads, "| exit", r.returncode); print(r.stdout.strip())
log = open(os.path.join(work, "glidepath.log"), encoding="utf-8", errors="replace").read().splitlines()
for l in log:
    if l.startswith(("AHEAD FILE:", "AHEAD (live compute): started", "AHEAD: AheadDuringCompile", "READY MESSAGE")) or "guessed compute pipelines built at" in l: print("   " + l[:230])
for l in [l for l in log if l.startswith("AHEAD (live compute):") and "built" in l][-1:]: print("   " + l[:260])
