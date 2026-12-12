import sys,struct,re,bisect
sys.path.insert(0,'.')
from pe import PE
import os
p=PE(os.environ['GP_EXE'])   # set GP_EXE to the game exe
F=p.funcs(); starts=[f[0] for f in F]
def primary(i):
    b,e,u=F[i]
    while True:
        o=p.off(u)
        if u&1: 
            u2=u&~1; b2,e2,u3=struct.unpack_from('<III',p.m,p.off(u2)); b,u=b2,u3; continue
        fl=p.m[o]>>3
        if not fl&4: return b
        cnt=p.m[o+2]; slots=(cnt+1)&~1
        b,e2,u=struct.unpack_from('<III',p.m,o+4+slots*2)
def func(rva):
    i=bisect.bisect_right(starts,rva)-1
    if i<0 or not(F[i][0]<=rva<F[i][1]): return None,None
    return primary(i),F[i][1]
def strs(b,e):
    out=[]
    code=p.m[p.off(b):p.off(b)+(e-b)]
    for mt in re.finditer(rb'[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]',code):
        k=mt.start(); d=struct.unpack_from('<i',code,k+3)[0]; t=b+k+7+d
        o=p.off(t)
        if o is None or t<0x7cb0000 or t>0x9e86000: continue
        raw=p.m[o:o+160]
        w=re.match(rb'((?:[\x20-\x7e]\x00){4,})',raw); a=re.match(rb'([\x20-\x7e]{5,})\x00',raw)
        if w: out.append('W:'+w.group(1).decode('utf-16-le'))
        elif a: out.append('A:'+a.group(1).decode())
    return out
if __name__=='__main__':
    for a in sys.argv[1:]:
        r=int(a,16); b,e=func(r)
        if b is None: print(a,'no func'); continue
        # include all chained chunks? just the chunk containing r and the primary chunk
        s=strs(b,e) if e-b<0x20000 else []
        print(a,'func 0x%X'%b,'size 0x%X'%(e-b),s[:6])
