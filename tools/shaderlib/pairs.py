import sys,glob,struct; sys.path.insert(0,'.')
from utoc import Toc
from ood import Oodle
from lib import read_chunk, parse_lib
from extract import shaders
from rec import load
from collections import defaultdict, Counter
o=Oodle(sys.argv[1],0x2683B00)
paks=sorted(set(p[:-5] for d in sys.argv[2].split(';') for p in glob.glob(d+'/*.utoc')))
# shader hash20 -> dxil digest16 ; per map: list of shader hash20
h2d={}; freq={}
for cont,h,f,dx,bl,p in shaders(paks,o):
    if dx: h2d[h]=dx[4:20]; freq[dx[4:20]]=f
maps=[]
for base in paks:
    t=Toc(base+'.utoc'); u=open(base+'.ucas','rb')
    for li in [k for k,x in enumerate(t.ids) if x[2]==8]:
        L=parse_lib(read_chunk(t,u,li,o))
        for me in L['mapEntries']:
            off,n=struct.unpack('<II',me)
            maps.append([L['hashes'][s] for s in L['indices'][off:off+n]])
inmap=defaultdict(set); vsps=0; sizes=Counter()
for mi,m in enumerate(maps):
    ds=[h2d[h] for h in m if h in h2d]
    vs=[d for d in ds if freq[d]==0]; ps=[d for d in ds if freq[d]==3]
    vsps+=len(vs)*len(ps)
    for d in ds: inmap[d].add(mi)
rs,sh,pipes=load(sys.argv[3])
pairs=set((st['VS'],st['PS']) for rh,st,ia in pipes if 'VS' in st and 'PS' in st)
same=sum(1 for v,p in pairs if inmap.get(v,set())&inmap.get(p,set()))
print('shader maps %d | VS x PS pairs inside maps %d | game pairs %d, inside one map %d (%.1f%%)'%(len(maps),vsps,len(pairs),same,100*same/len(pairs)))
# pairs not in the same map: how are the VS shared
nv=Counter(v for v,p in pairs); print('distinct VS in game pairs %d, PS %d; top VS used by %s pairs'%(len(nv),len(set(p for v,p in pairs)),nv.most_common(3)[0][1]))
