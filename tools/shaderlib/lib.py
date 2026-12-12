import sys, struct, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from utoc import Toc
from ood import Oodle
def read_chunk(toc, ucas, i, ood):
    off,ln=toc.offlen[i]; bs=toc.blockSize
    out=bytearray(); b0=off//bs; b1=(off+ln-1)//bs
    for b in range(b0,b1+1):
        boff,csz,usz,m=toc.blocks[b]
        ucas.seek(boff); raw=ucas.read((csz+15)&~15)[:csz]
        data=raw if m==0 else ood.dec(raw,usz)
        out+=data
    start=off-b0*bs
    return bytes(out[start:start+ln])
def arr(d,o,size):
    n=struct.unpack_from('<i',d,o)[0]; o+=4
    return [d[o+i*size:o+(i+1)*size] for i in range(n)], o+n*size
def parse_lib(d):
    o=0; ver=struct.unpack_from('<I',d,o)[0]; o+=4
    mh,o=arr(d,o,20); sh,o=arr(d,o,20); gio,o=arr(d,o,12); me,o=arr(d,o,8); se,o=arr(d,o,8); ge,o=arr(d,o,16); si,o=arr(d,o,4)
    return dict(ver=ver,maps=mh,hashes=sh,groupIds=gio,mapEntries=me,shaderEntries=[struct.unpack('<Q',x)[0] for x in se],
                groups=[struct.unpack('<4I',x) for x in ge],indices=[struct.unpack('<I',x)[0] for x in si],rest=len(d)-o)
