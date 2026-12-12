import struct
PT={0:'TABLE',1:'CONST',2:'CBV',3:'SRV',4:'UAV'}; VIS={0:'ALL',1:'VS',2:'HS',3:'DS',4:'GS',5:'PS',6:'AS',7:'MS'}; RT={0:'SRV',1:'UAV',2:'CBV',3:'SMP'}
def parse(blob):
    """serialized root signature (DXBC container with RTS0, or raw RTS0) -> (version, flags, params, nStatic)"""
    d=blob
    if d[:4]==b'DXBC':
        cnt=struct.unpack_from('<I',d,28)[0]
        for i in range(cnt):
            off=struct.unpack_from('<I',d,32+4*i)[0]
            if d[off:off+4]==b'RTS0': d=d[off+8:off+8+struct.unpack_from('<I',d,off+4)[0]]; break
    ver,np,po,ns,so,flags=struct.unpack_from('<6I',d,0)
    params=[]
    for i in range(np):
        t,vis,off=struct.unpack_from('<3I',d,po+12*i)
        if t==0:
            nr,ro=struct.unpack_from('<2I',d,off); rs=[]
            for k in range(nr):
                if ver>=2: rt,nd,base,space,fl,ofs=struct.unpack_from('<6I',d,ro+24*k)
                else: rt,nd,base,space,ofs=struct.unpack_from('<5I',d,ro+20*k)
                rs.append((RT[rt],nd if nd!=0xFFFFFFFF else -1,base,space,fl if ver>=2 else None))
            params.append((PT[t],VIS[vis],tuple(rs)))
        elif t==1: params.append((PT[t],VIS[vis],struct.unpack_from('<3I',d,off)))
        else: params.append((PT[t],VIS[vis],struct.unpack_from('<3I' if ver>=2 else '<2I',d,off)))
    statics=d[so:so+52*ns]
    return ver,flags,params,ns,statics
