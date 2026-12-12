import sys; sys.path.insert(0,'.')
from rec import load
from rts import parse
from uers import expected
from collections import Counter
rs,sh,pipes=load(sys.argv[1])
ok=tot=0; bad=Counter(); ex={}; seen=set()
for rh,st,ia in pipes:
    if rh not in rs: continue
    v,fl,ps,ns,_=parse(rs[rh])
    if ns!=6: continue
    sig=(rh,tuple(sorted(st.items())))
    if sig in seen: continue
    seen.add(sig); tot+=1
    efl,eps=expected({k:sh[d] for k,d in st.items()},ia)
    if efl==fl and eps==list(ps): ok+=1
    else:
        why=('flags' if efl!=fl else '')+('params' if eps!=list(ps) else ''); kk=(why,tuple(sorted(st))); bad[kk]+=1; ex.setdefault(kk,(hex(fl),hex(efl),ps,eps,{k:d for k,d in st.items()}))
print('distinct (root signature, shaders) %d, rule matches %d (%.2f%%)'%(tot,ok,100*ok/tot))
for k,c in bad.most_common(4):
    print('\n',c,k); a=ex[k]; print('  real flags',a[0],'rule',a[1]); print('  real',a[2]); print('  rule',a[3])
