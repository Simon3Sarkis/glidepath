# Collects every English text the app can show, into Assets/lang/en.json (a list).
# Translations live in Assets/lang/<code>.<n>.json as { "<id>": "<translation>" }, where <id> is
# the first 10 hex digits of the SHA-1 of the English text (Loc.Id). Text built with $"..{x}.." becomes
# a template ("Update to v{0}"). Run from the launcher folder:  python tools/extract_strings.py [--todo ko]
import re, sys, os, glob, json, hashlib, html

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)

def sid(s):
    return hashlib.sha1(s.encode('utf-8')).hexdigest()[:10]

def has_words(s):
    return len(re.findall(r'[A-Za-z]', s)) >= 2

TECH = re.compile(r'^(\[|[A-Za-z]:\\|%|\.\w+$|\w+\.(ini|log|bin|dll|exe|json|txt|rec|png|ico)$)|\\\\|::|^[A-Z][a-z]+[A-Z]\w*$|^[a-z]+[A-Z]\w*$|^\w+(_\w+)+$|^[\w.-]+\.(ini|dll|exe|bin|json)\b|^https?://|^\w+:\w+$|^r\.\w')

JUNK = ('{"', '*.', 'yyyy', 'HH:mm', 'SOFTWARE', '.img', 'http://', 'https://', '|*', 'steam/', 'steam:', '%LOCALAPPDATA%', '.gppack', 'user32', 'kernel32')

def keep(s):
    if not has_words(s): return False
    t = s.strip()
    if any(j in t for j in JUNK) and len(t.split()) < 4: return False
    if chr(92) in t and len(t.split()) < 3: return False             # paths
    if re.fullmatch(r'[\w{}.*-]+\.[a-z0-9]{2,5}', t): return False   # file names, {0}.json
    if re.fullmatch(r'[a-z0-9_.:/-]+', t) and t not in LOWER_OK: return False                # keys, ids, urls
    if ' ' not in t and re.search(r'[=^$|#/]', t): return False       # cvars, regexes, colours, routes
    if t.startswith(('Program Files', 'SYSTEM', 'heap flags', 'Glidepath v(', '^')): return False
    if t in STOP: return False
    if STOP_RE.search(t): return False
    if t.lstrip().startswith('--'): return False  # command-line arguments
    if re.fullmatch(r'[\w.-]+\*', t): return False  # file name patterns
    if TECH.search(t) and ' ' not in t: return False
    if re.fullmatch(r'[A-Z0-9_]+', t): return False          # CONSTANTS, LOG TAGS
    if re.fullmatch(r'[\w.]+', t) and t[0].islower() and t not in LOWER_OK: return False   # identifiers
    return True

STOP = set("""Fix Suballocate Record Preload Async Hold Ahead Reflex Prefetch Overlay Key Position Seconds Logging Direct3D11
Diagnostics Scout Threads Content Paks Saved Config Games D3D11or12 Enabled RHIThread Environment Input Mode Level Reason Since Found
Crashes Step Blamed Steam Epic Ubisoft Publisher EADesktop Origin Blizzard Rockstar Xbox Redist Redistributables Support Installer
Extras Movies Logs Docs Manual Soundtrack Mods Tools BEService D3D12CreateDevice DXCache D3DSCache Basic Virtual Parsec Remote Indirect
Radeon Bearer Win64 -Shipping Win64-Shipping -Win64-Shipping Arial Bahnschrift Calibri Verdana Tahoma Consolas Vulkan Unity
Glidepath Glidepath- Benchmark Advanced Testing AHEAD: CPU: UE.SystemSettings""".split())
STOP |= {'GameThread,RenderThread,RHIThread', '(Remake)'}
# log markers and patterns the parsers look for, font and folder names, a date format: never shown as UI text
STOP |= {'Segoe UI', 'ddd d MMM', 'Epic Games', 'GOG Games', '(presents frames)', ' Processor', 'by the player',
         '--- Glidepath v', 'graphics memory:', 'SHADERS: game asked', 'SHADERS: preload done', 'SHADERS: stand-ins ',
         'SUB left with the game', 'SUB: heap flags 0x', "RT: the game's first render target", 'SUB fix ', 'STATS 30 s:',
         '| fix off |', 'steam-{0}', 'EA Desktop', 'Electronic Arts', 'EA Games', '_CommonRedist', '_Data', 're_chunk_000.pak*',
         'Easy Anti-Cheat', 'nProtect GameGuard', 'v{0} → v{1}'}
# setting sections, and the anti-cheat programs' files and names (ScanService)
STOP |= {'ddd MMM d HH:mm:ss yyyy', 'Timeline', 'Diagnostics:', 'Streaming', 'UE.Live', 'UE.Live.Set', 'Witcher3', 'Mono',
         'EA AntiCheat', 'Ricochet', 'Anti-Cheat Expert', 'NetEase Anti-Cheat', 'HoYoverse anti-cheat', 'Denuvo Anti-Cheat', 'Riot Vanguard'}
# log lines, registry names and setting names the code reads, never shown (0.8.1)
STOP |= {'SHADERS: no glidepath_pipelines.bin yet', 'SHADERS:', 'SHADERS: ', "SHADERS: the game's exe changed since the pipelines were recorded", ' - starting a new one', '- starting a new one', 'Glidepath - everything off', 'UE.SystemSettings:', 'UE.Live:Enabled', 'UE.Live:DumpAfter', 'UE.Live:DumpEvery', 'Version', 'GCParams', 'JitRecord', 'HardwareInformation.qwMemorySize',
         'DriverDesc', 'DriverVersion', '4d36e968-e325-11ce-bfc1-08002be10318'}
STOP_RE = re.compile(r'\\[dsS(]|\[0-9|MD5 = ')  # regexes the log parsers use

LOWER_OK = {'on', 'off', 'empty', 'blocks', 'shaders', 'unknown', 'none', 'driver', 'settings', 'applies while playing', 'applies at next launch'}

out = []
seen = set()
def add(s):
    if s and s not in seen and keep(s):
        seen.add(s); out.append(s)

# ---------------------------------------------------------------- XAML
ATTR = re.compile(r'\b(Text|Content|Header|ToolTip|Title|Tag|AutomationProperties\.Name)="([^"]*)"')
for x in sorted(glob.glob('*.xaml')):
    s = open(x, encoding='utf-8').read()
    for m in ATTR.finditer(s):
        v = m.group(2)
        if v.startswith('{'): continue
        v = html.unescape(v)
        parts = v.split('|') if m.group(1) == 'Tag' else [v]
        if m.group(1) == 'Tag' and '|' not in v: continue
        for p in parts: add(p)
    # element text: <TextBlock>text</TextBlock>, <Run>text</Run>
    for m in re.finditer(r'<(?:TextBlock|Run|Hyperlink)\b[^>]*>([^<{]+)</', s):
        add(html.unescape(m.group(1).strip()))

# ---------------------------------------------------------------- C#
def lex_strings(s):
    """Yields (start, end, kind, value) of every string literal; kind = 'plain' | 'interp'."""
    i, n = 0, len(s)
    while i < n:
        c = s[i]
        if c == '/' and s.startswith('//', i):
            i = s.find('\n', i); i = n if i < 0 else i; continue
        if c == '/' and s.startswith('/*', i):
            i = s.find('*/', i) + 2; continue
        if c == "'":
            j = i + 1
            while j < n and s[j] != "'":
                j += 2 if s[j] == '\\' else 1
            i = j + 1; continue
        if c == '"' or (c in '$@' and i + 1 < n and s[i+1] in '"$@'):
            j, kind, val, holes = read_string(s, i)
            yield (i, j, kind, val, holes)
            i = j; continue
        i += 1

ESC = {'n': '\n', 't': '\t', 'r': '\r', '"': '"', '\\': '\\', '0': '\0', "'": "'"}

def read_string(s, i):
    interp = verbatim = False
    while s[i] in '$@':
        if s[i] == '$': interp = True
        else: verbatim = True
        i += 1
    i += 1   # opening quote
    n = len(s)
    val = []
    holes = []   # code inside {...}
    while i < n:
        c = s[i]
        if not verbatim and c == '\\':
            nx = s[i+1]
            if nx == 'u':
                val.append(chr(int(s[i+2:i+6], 16))); i += 6; continue
            val.append(ESC.get(nx, nx)); i += 2; continue
        if c == '"':
            if verbatim and i + 1 < n and s[i+1] == '"':
                val.append('"'); i += 2; continue
            return i + 1, ('interp' if interp else 'plain'), ''.join(val), holes
        if interp and c == '{':
            if s[i+1] == '{':
                val.append('{'); i += 2; continue
            j = match_brace(s, i + 1)
            holes.append(s[i+1:j])
            val.append('{%d}' % (len(holes) - 1))
            i = j + 1; continue
        if interp and c == '}' and i + 1 < n and s[i+1] == '}':
            val.append('}'); i += 2; continue
        val.append(c); i += 1
    return i, 'plain', ''.join(val), holes

def match_brace(s, i):
    depth = 0
    n = len(s)
    while i < n:
        c = s[i]
        if c == '"' or (c in '$@' and s[i+1] in '"$@'):
            i, _, _, _ = read_string(s, i); continue
        if c == "'":
            j = i + 1
            while s[j] != "'": j += 2 if s[j] == '\\' else 1
            i = j + 1; continue
        if c in '([{': depth += 1
        elif c in ')]}':
            if depth == 0 and c == '}': return i
            depth -= 1
        elif c == ':' and depth == 0:
            # format spec "{x:F0}" ends the expression part; find the closing brace
            k = s.find('}', i)
            # a ternary "a ? b : c" also has ':' — only treat as format spec if no '?' before it in this hole
            return k if '?' not in s[:i][s.rfind('{', 0, i):] else match_rest(s, i + 1)
        i += 1
    return i

def match_rest(s, i):
    return match_brace(s, i)

SKIP_FILES = {'Loc.cs'}
for f in sorted(glob.glob('**/*.cs', recursive=True)):
    if f.startswith(('obj', 'bin', 'tools')) or os.path.basename(f) in SKIP_FILES:
        continue
    s = open(f, encoding='utf-8').read()
    toks = list(lex_strings(s))
    # join "a" + "b" chains (plain or interpolated) into one text
    k = 0
    while k < len(toks):
        st, en, kind, val, holes = toks[k]
        chain_vals = [(kind, val, holes)]
        j = k
        while j + 1 < len(toks) and re.fullmatch(r'\s*\+\s*', s[toks[j][1]:toks[j+1][0]]):
            j += 1
            chain_vals.append((toks[j][2], toks[j][3], toks[j][4]))
        # renumber holes across the chain
        text, n = [], 0
        any_interp = False
        for kd, v, hs in chain_vals:
            if kd == 'interp':
                any_interp = True
                v = re.sub(r'\{(\d+)\}', lambda m: '\x00%d\x00' % (int(m.group(1)) + n), v)
                n += len(hs)
            text.append(v)
        full = ''.join(text)
        if any_interp:
            full = full.replace('{', '{{').replace('}', '}}') if False else full
            full = re.sub('\x00(\\d+)\x00', lambda m: '{%s}' % m.group(1), full)
            # drop templates that are only holes and punctuation
            if len(re.sub(r'\{\d+\}', '', full).strip(' :·,.()-')) >= 3:
                add(full)
            # the literals inside the holes (ternaries) are texts of their own
            for kd, v, hs in chain_vals:
                for h in hs:
                    for _, _, _, inner, _ in lex_strings(h):
                        add(inner)
        else:
            add(full)
            # a long chain's single pieces are sometimes used alone too
        k = j + 1

# what the app shows from the profiles: each game's notes and start hint, and a pack's extra fixes. All of it is text
# for players, so it skips the filters above (a Windows path in it looked like a regex to them)
def add_text(s):
    if s and s not in seen:
        seen.add(s); out.append(s)
for g in json.load(open('../profiles/registry.json', encoding='utf-8-sig'))['games']:
    for k in ('notes', 'start'):
        add_text(g.get(k))
for f in sorted(glob.glob('../profiles/*/pack.json')):
    pk = json.load(open(f, encoding='utf-8-sig'))
    for t in [pk.get('title'), pk.get('notes')] + [x.get(k) for x in pk.get('extras', []) for k in ('label', 'info')]:
        add_text(t)

json.dump(out, open('Assets/lang/en.json', 'w', encoding='utf-8'), ensure_ascii=False, indent=0)
words = sum(len(x.split()) for x in out)
print(len(out), 'texts,', words, 'words -> Assets/lang/en.json')

# --todo <code> [--chunk N --size S]: print the texts that still need a translation, as "id<TAB>text"
if '--todo' in sys.argv:
    code = sys.argv[sys.argv.index('--todo') + 1]
    have = {}
    for p in glob.glob(f'Assets/lang/{code}.*.json') + glob.glob(f'Assets/lang/{code}.json'):
        have.update(json.load(open(p, encoding='utf-8')))
    todo = [x for x in out if sid(x) not in have]
    size = int(sys.argv[sys.argv.index('--size') + 1]) if '--size' in sys.argv else len(todo)
    start = int(sys.argv[sys.argv.index('--from') + 1]) if '--from' in sys.argv else 0
    print(len(todo), 'left for', code, file=sys.stderr)
    for x in todo[start:start + size]:
        print(sid(x) + '\t' + x.replace('\n', '\\n'))
