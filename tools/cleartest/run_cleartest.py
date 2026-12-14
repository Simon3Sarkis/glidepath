# python run_cleartest.py <winmm.dll to test> <empty work folder> [rounds]
# Runs cleartest.exe with Glidepath's command list counting on and says what the log holds about the clear calls.
import os, re, shutil, subprocess, sys
dll, work = sys.argv[1:3]
rounds = sys.argv[3] if len(sys.argv) > 3 else '50'
here = os.path.dirname(os.path.abspath(__file__))
os.makedirs(work, exist_ok=True)
shutil.copy(dll, os.path.join(work, 'winmm.dll'))
shutil.copy(os.path.join(here, 'out', 'cleartest.exe'), work)
for f in os.listdir(work):
    if f.startswith('glidepath'): os.remove(os.path.join(work, f))
with open(os.path.join(work, 'glidepath.ini'), 'w') as f:
    f.write('[Settings]\nLogging=2\nCacheCores=0\n[Shaders]\nPreload=0\n[UE]\nEnabled=0\nRemoveBlock=0\n[Diagnostics]\nGpuTimer=1\nGpuListOps=2\n')
r = subprocess.run([os.path.join(work, 'cleartest.exe'), rounds], cwd=work, capture_output=True, text=True, timeout=180)
print((r.stdout.strip() or 'exit 0x%X' % (r.returncode & 0xFFFFFFFF)).splitlines()[-1])
p = os.path.join(work, 'glidepath.log')
log = open(p, errors='replace').read() if os.path.exists(p) else ''
for l in log.splitlines():
    if l.startswith('GPU LIST OPS') or l.startswith('GPU SLOW CALL'): print('  log:', l[:200])
m = re.findall(r'clears (\d+)', log)
print('  clears counted in the log\'s GPU lines:', sum(int(x) for x in m))
sys.exit(r.returncode)
