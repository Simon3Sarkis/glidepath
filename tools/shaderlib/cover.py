import sys,glob,struct,mmap
sys.path.insert(0,'.')
from extract import shaders
from ood import Oodle
from collections import Counter
SH={1:'VS',2:'PS',6:'CS',25:'MS',24:'AS',5:'GS'}
def recorded(path):
    f=open(path,'rb'); m=mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ)
    q=16; used=set(); pipes=[]
    while q+5<=len(m):
        k=chr(m[q]); L=struct.unpack_from('<I',m,q+1)[0]; pay=q+5; q+=5+L
        if k!='P': continue
        key=bytes(m[pay+4:pay+L]); x=0; d={}
        while x+8<=len(key):
            t,l=struct.unpack_from('<II',key,x); pl=key[x+8:x+8+l]; x+=8+l
            if t in SH and len(pl)>=20 and struct.unpack_from('<I',pl,16)[0]: used.add((pl[:16],SH[t])); d[SH[t]]=pl[:16]
        pipes.append(d)
    return used,pipes
if __name__=='__main__':
    o=Oodle(sys.argv[1],0x2683B00)
    paks=sorted(set(p[:-5] for d in sys.argv[2].split(';') for p in glob.glob(d+'/*.utoc')))
    lib={}
    for cont,h,f,dx,bl,p in shaders(paks,o):
        if dx: lib[dx[4:20]]=f
    used,pipes=recorded(sys.argv[3])
    have=Counter(t for d,t in used if d in lib); miss=Counter(t for d,t in used if d not in lib)
    print('library DXIL %d | shaders the game used %d | in the library %d (%.1f%%) | found %s | missing %s'%(len(lib),len(used),sum(have.values()),100*sum(have.values())/len(used),dict(have),dict(miss)))
    full=sum(1 for d in pipes if all(v in lib for v in d.values()))
    print('recorded pipelines whose shaders are ALL in the library: %d of %d (%.1f%%)'%(full,len(pipes),100*full/len(pipes)))
