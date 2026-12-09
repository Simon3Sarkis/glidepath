# Checks the translation files in Assets/lang against en.json: unknown ids, {n} placeholders,
# line breaks and the spaces at either end (texts are joined in code). Prints how many texts each
# language has. Run after tools/extract_strings.py:  python tools/check_translations.py
import json, hashlib, glob, os, re, sys
sys.stdout.reconfigure(encoding="utf-8")
root = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'Assets', 'lang')
en = json.load(open(root + '/en.json', encoding='utf-8'))
ids = {hashlib.sha1(x.encode()).hexdigest()[:10]: x for x in en}
langs = ['de', 'es', 'fr', 'pt-BR', 'ru', 'ja', 'ko', 'zh-Hans']
bad = 0

def lead(s): return s[:len(s) - len(s.lstrip())]
def trail(s): return s[len(s.rstrip()):]

for l in langs:
    got = {}
    for f in sorted(glob.glob(f'{root}/{l}.*.json')):
        try:
            d = json.load(open(f, encoding='utf-8'))
        except Exception as ex:
            print('JSON', f, ex); bad += 1; continue
        for k, v in d.items():
            if k not in ids:
                print('unknown id', os.path.basename(f), k); bad += 1; continue
            e = ids[k]
            if sorted(re.findall(r'\{\d+[^}]*\}', e)) != sorted(re.findall(r'\{\d+[^}]*\}', v)):
                print('placeholders', l, k, repr(e[:50]), '->', repr(v[:50])); bad += 1
            if '\n' in e.strip() and '\n' not in v.strip():
                print('newlines', l, k)
            # whitespace at the edges matters: texts are joined in code
            if lead(e).count('\n') != lead(v).count('\n') or trail(e).count('\n') != trail(v).count('\n') \
               or (lead(e) and not lead(v) and not v.startswith(('（', '；', '。'))) \
               or (trail(e) and not trail(v) and not v.endswith(('：', ':', '。'))):
                print('edges', l, k, repr(e[:15]), repr(e[-15:]), '->', repr(v[:15]), repr(v[-15:])); bad += 1
            got[k] = v
    print(f'{l}: {len(got)}/{len(ids)}')
sys.exit(1 if bad else 0)
