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
mapof=defaultdict(set)
for base in paks:
    t=Toc(base+'.utoc'); u=open(base+'.ucas','rb')
    for li in [k for k,x in enumerate(t.ids) if x[2]==8]:
        L=parse_lib(read_chunk(t,u,li,o))
        for me in L['mapEntries']:
            off,n=struct.unpack('<II',me); maps.append([L['hashes'][s] for s in L['indices'][off:off+n]])
            for hh in maps[-1]:
                if hh in h2d: mapof[h2d[hh]].add(len(maps)-1)
rs,sh,pipes=load(sys.argv[3])
game=set((st['VS'],st['PS']) for rh,st,ia in pipes if 'VS' in st and 'PS' in st)
def inmap_any(v,p): return bool(mapof.get(v,set())&mapof.get(p,set()))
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
import os
if os.environ.get("GP_EXACT"):
    miss=set((v,p) for v,p in game if (v,p) not in cand and v in vout and p in pin)
    vby=defaultdict(list)
    for v in vout: vby[vout[v]].append(v)
    nmaps=lambda v: len(mapof.get(v,()))
    for cap in (1,2,4,8,10**9):
        extra=set()
        for p in pin:
            vl=vby.get(pin[p],[])
            vl=sorted(vl,key=lambda v:-nmaps(v))[:cap]
            for v in vl:
                if (v,p) not in cand: extra.add((v,p))
        hit=len(miss&extra)
        print('exact-interface cross-map pairs, up to %s VS per PS (most widely shared first): +%d builds, cover %d of %d cross-map game pairs'%(cap if cap<10**9 else 'all',len(extra),hit,len(miss)))
    ex=sum(1 for v,p in miss if vout[v]==pin[p]); print('cross-map game pairs with exactly equal interfaces: %d'%ex)
    sys.exit(0)
if os.environ.get("GP_XMAP"):
    miss=[(v,p) for v,p in game if (v,p) not in cand and v in vout and p in pin]
    mv=Counter(v for v,p in miss)
    psmap=lambda v: sum(1 for mi in mapof.get(v,()) if any(freq.get(h2d.get(hh))==3 for hh in maps[mi]))
    print('cross-map game pairs %d, distinct VS %d'%(len(miss),len(mv)))
    print('those VS: maps holding them %s; of those maps, ones that also hold a PS %s'%(Counter(len(mapof.get(v,())) for v in mv).most_common(5), Counter(psmap(v) for v in mv).most_common(5)))
    byin=defaultdict(list)
    for p in pin: byin[pin[p]].append(p)
    allfit=sum(sum(len(pl) for ins,pl in byin.items() if ins<=vout[v]) for v in mv)
    print('pairing just those %d VS with every fitting PS = %d builds'%(len(mv),allfit))
    lonely=[v for v in vout if psmap(v)==0]
    print('VS that sit only in maps with no PS: %d, of which used cross-map by the game: %d'%(len(lonely),sum(1 for v in lonely if v in mv)))
    lf=sum(sum(len(pl) for ins,pl in byin.items() if ins<=vout[v]) for v in lonely)
    print('pairing all those VS with every fitting PS = %d builds'%lf)
    # PS side: how many distinct PS in cross-map pairs, and their maps
    mp=Counter(p for v,p in miss); print('distinct PS in cross-map pairs %d'%len(mp))
    sys.exit(0)
if os.environ.get("GP_SLOW"):
    idx=[int(x) for x in os.environ["GP_SLOW"].split(",")]
    for i in idx:
        rh,st,ia=pipes[i]; v,p=st.get("VS"),st.get("PS")
        print(i, "pair predicted" if (v,p) in cand else "NOT predicted", "| VS in library" if v in vout else "| VS NOT in library", "| PS in library" if p in pin else "| PS NOT in library", "| same map" if inmap_any(v,p) else "| different maps", "| PS inputs fit" if (v in vout and p in pin and pin[p]<=vout[v]) else "| inputs do not fit")
    sys.exit(0)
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
