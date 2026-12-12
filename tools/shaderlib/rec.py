import struct,mmap
SH={1:'VS',2:'PS',5:'GS',6:'CS',24:'AS',25:'MS'}
def load(path):
    f=open(path,'rb'); m=mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ)
    q=16; rs={}; sh={}; pipes=[]
    while q+5<=len(m):
        k=chr(m[q]); L=struct.unpack_from('<I',m,q+1)[0]; pay=q+5; q+=5+L
        if k=='R': rs[struct.unpack_from('<Q',m,pay)[0]]=bytes(m[pay+8:pay+L])
        elif k=='S': sh[bytes(m[pay:pay+16])]=bytes(m[pay+16:pay+L])
        elif k=='P':
            key=bytes(m[pay+4:pay+L]); x=0; st={}; rh=None; ia=0
            while x+8<=len(key):
                t,l=struct.unpack_from('<II',key,x); pl=key[x+8:x+8+l]; x+=8+l
                if t==0: rh=struct.unpack_from('<Q',pl,0)[0]
                elif t in SH and len(pl)>=20 and struct.unpack_from('<I',pl,16)[0]: st[SH[t]]=pl[:16]
                elif t==12: ia=struct.unpack_from('<I',pl,0)[0]
            pipes.append((rh,st,ia))
    return rs,sh,pipes
