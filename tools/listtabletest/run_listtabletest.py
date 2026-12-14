# python run_listtabletest.py <winmm.dll to test> <D3D12Core.dll 1.619, or: system> <empty work folder> [launches] [seconds] [GPU timer: 1 or 0]
# Runs listtabletest.exe that many times and sums up the results and what Glidepath's log says about the hooks.
import os, re, shutil, subprocess, sys
dll, core, work = sys.argv[1:4]
runs = int(sys.argv[4]) if len(sys.argv) > 4 else 10
secs = sys.argv[5] if len(sys.argv) > 5 else '9'
timer = sys.argv[6] if len(sys.argv) > 6 else '1'
repo = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.makedirs(os.path.join(work, 'D3D12'), exist_ok=True)
shutil.copy(dll, os.path.join(work, 'winmm.dll'))
exe = 'listtabletest_sys.exe' if core == 'system' else 'listtabletest.exe'
if core != 'system': shutil.copy(core, os.path.join(work, 'D3D12', 'D3D12Core.dll'))
shutil.copy(os.path.join(repo, 'dist', exe), work)
bad = 0
for i in range(runs):
    for f in os.listdir(work):
        if f.startswith('glidepath') and not f.endswith('.ini'): 
            p = os.path.join(work, f)
            if os.path.isfile(p): os.remove(p)
    with open(os.path.join(work, 'glidepath.ini'), 'w') as f:
        f.write('[Settings]\nLogging=2\n[Shaders]\nPreload=0\nAsync=1\n[Diagnostics]\nGpuTimer=%s\nGpuListOps=2\nGpuTimerMinMs=1000\nGpuTimerGapMs=100000\n' % timer)
    try:
        r = subprocess.run([os.path.join(work, exe), secs], cwd=work, capture_output=True, text=True, timeout=int(secs) + 45)
    except subprocess.TimeoutExpired:
        r = subprocess.CompletedProcess([], 1, 'HANG', '')
    log = open(os.path.join(work, 'glidepath.log'), errors='replace').read() if os.path.exists(os.path.join(work, 'glidepath.log')) else ''
    on = re.search(r'stand-in pipelines ON.*', log)
    print('%2d: %s | %s | stand-ins handed out %d | failed hooks %d' % (i + 1, (r.stdout.strip() or 'exit 0x%X' % (r.returncode & 0xFFFFFFFF)).splitlines()[-1],
          on.group(0)[:150] if on else 'stand-ins NOT on', len(re.findall(r'stand-in \d+ \(', log)), len(re.findall('NOT_EXECUTABLE', log))), flush=True)
    bad += r.returncode != 0
print('%d of %d launches went wrong' % (bad, runs))
sys.exit(1 if bad else 0)
