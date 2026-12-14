# run_dlsssparetest.py <winmm.dll or -> <glidepath.ini or -> <folder with nvngx_dlss.dll> <work folder> [DlssSpareList or "learn" or "off"] [pause ms] [flags of the small ones, hex]
# Runs dlsssparetest in a new work folder: without Glidepath ("-"), or with it and [Fix] DlssSpares on.
#   list given: those sizes are made ahead.   "learn": no list - run it twice in the same folder to see the second launch.
#   "off": Glidepath loaded, DlssSpares = 0.
import os, re, shutil, subprocess, sys
dll, ini, ngx, work = sys.argv[1:5]; spares = sys.argv[5] if len(sys.argv) > 5 else "1024 1024 1024 1024 5 2"; pause = sys.argv[6] if len(sys.argv) > 6 else "3000"; flags = sys.argv[7:8]
here = os.path.dirname(os.path.abspath(__file__))
again = os.path.exists(work)
if again and spares != "learn": sys.exit("the work folder exists already: " + work)
if not again:
    os.makedirs(work); shutil.copy(os.path.join(here, "out", "dlsssparetest.exe"), work)
    if dll != "-":
        shutil.copy(dll, os.path.join(work, "winmm.dll"))
        t = open(ini, encoding="utf-8", errors="replace").read() if ini != "-" else "[Fix]\n"
        t = re.sub(r"(?m)^DlssSpare(s|List)\s*=.*\n?", "", t)
        add = "DlssSpares = 0" if spares == "off" else "DlssSpares = 1" + ("" if spares == "learn" else "\nDlssSpareList = " + spares)
        t = t.replace("[Fix]", "[Fix]\n" + add, 1)
        open(os.path.join(work, "glidepath.ini"), "w", encoding="utf-8").write(t)
r = subprocess.run([os.path.join(work, "dlsssparetest.exe"), ngx, pause] + flags, cwd=work, capture_output=True, text=True, timeout=180)
print("exit", r.returncode); print("\n".join(r.stdout.splitlines()[-int(os.environ.get("DLSS_LINES", "1")):]))
log = os.path.join(work, "glidepath.log")
if os.path.exists(log):
    for l in open(log, errors="replace"):
        if "DLSS" in l: print("   log:", l.rstrip()[:260])
