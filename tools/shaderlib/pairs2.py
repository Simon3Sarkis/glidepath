import sys,glob,struct; sys.path.insert(0,'.')
from utoc import Toc
from ood import Oodle
from lib import read_chunk, parse_lib
from extract import shaders
from rec import load
from collections import defaultdict, Counter
def sig(dx,tag):
    cnt=struct.unpack_from('<I',dx,28)[0]
    for i in range(cnt):
        off=struct.unpack_from('<I',dx,32+4*i)[0]
        if dx[off:off+4]!=tag: continue
        sz=struct.unpack_from('<I',dx,off+4)[0]; d=dx[off+8:off+8+sz]
        n,eo=struct.unpack_from('<II',d,0); out=[]
        for e in range(n):
            st,no,idx,sv,ct,reg,mask=struct.unpack_from('<IIIIIIB',d,eo+32*e)
            name=d[no:d.index(b'\0',no)].decode().upper()
            out.append((name,idx,sv,reg,mask))
        return out
    return []
o=Oodle(sys.argv[1],0x2683B00)
paks=sorted(set(p[:-5] for d in sys.argv[2].split(';') for p in glob.glob(d+'/*.utoc')))
h2d={}; freq={}; vout={}; pin={}
for cont,h,f,dx,bl,p in shaders(paks,o):
    if not dx: continue
    d=dx[4:20]; h2d[h]=d; freq[d]=f
    if f==0: vout[d]=frozenset((n,i,r,c) for n,i,sv,r,m in sig(dx,b'OSG1') for c in range(4) if m>>c&1)
    elif f==3: pin[d]=frozenset((n,i,r,c) for n,i,sv,r,m in sig(dx,b'ISG1') if not (sv in (7,9,10) or 11<=sv<64) for c in range(4) if m>>c&1)   # system values come from the rasterizer
maps=[]
for base in paks:
    t=Toc(base+'.utoc'); u=open(base+'.ucas','rb')
    for li in [k for k,x in enumerate(t.ids) if x[2]==8]:
        L=parse_lib(read_chunk(t,u,li,o))
        for me in L['mapEntries']:
            off,n=struct.unpack('<II',me); maps.append([L['hashes'][s] for s in L['indices'][off:off+n]])
rs,sh,pipes=load(sys.argv[3])
game=set((st['VS'],st['PS']) for rh,st,ia in pipes if 'VS' in st and 'PS' in st)
def fits(v,p): return pin[p] <= vout[v]
ok=sum(1 for v,p in game if v in vout and p in pin and fits(v,p)); print('game pairs where PS inputs are a subset of VS outputs: %d of %d'%(ok,len(game)))
exact=sum(1 for v,p in game if v in vout and p in pin and pin[p]==vout[v]); print('  ... exactly equal: %d'%exact)
cand=set(); cand_eq=set()
for m in maps:
    ds=[h2d[h] for h in m if h in h2d]
    vs=[d for d in ds if freq[d]==0]; ps=[d for d in ds if freq[d]==3]
    byout=defaultdict(list)
    for v in vs: byout[vout[v]].append(v)
    for p in ps:
        for out,vl in byout.items():
            if pin[p] <= out:
                for v in vl: cand.add((v,p))
            if pin[p]==out:
                for v in vl: cand_eq.add((v,p))
hit=len(game&cand); hit2=len(game&cand_eq)
print('in-map candidates with PS inputs subset of VS outputs: %d pairs, cover %d of %d game pairs (%.1f%%)'%(len(cand),hit,len(game),100*hit/len(game)))
print('in-map candidates with exact match: %d pairs, cover %d (%.1f%%)'%(len(cand_eq),hit2,100*hit2/len(game)))
miss=[(v,p) for v,p in game if (v,p) not in cand]
mv=Counter(v for v,p in miss); print('missed pairs %d use %d distinct VS; top: %s'%(len(miss),len(mv),[c for _,c in mv.most_common(8)]))
vmaps=Counter(len(inmapv) for inmapv in [set(i for i,m in enumerate(maps) if any(h2d.get(h)==v for h in m)) for v,_ in mv.most_common(8)])
print('maps holding the top missed VS:',dict(vmaps))
# rule: pair every VS that is NOT in a map with a PS (global VS) with every fitting PS anywhere? count
allps=list(pin); vsinmapwithps=set(v for v,p in cand)
lonely=[v for v in vout if v not in vsinmapwithps]
print('VS that never pair inside their map: %d; missed pairs whose VS is one of them: %d'%(len(lonely),sum(1 for v,p in miss if v in set(lonely))))
byin=defaultdict(list)
for p in allps: byin[pin[p]].append(p)
n=0; cov=0; L=set(lonely); extra=set()
for v in lonely:
    for ins,pl in byin.items():
        if ins<=vout[v]:
            n+=len(pl)
print('pairing those VS with every fitting PS would add %d pairs'%n)
