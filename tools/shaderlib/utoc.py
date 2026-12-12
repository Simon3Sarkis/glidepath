import struct, sys, os
TYPES={0:'Invalid',1:'ExportBundleData',2:'BulkData',3:'OptionalBulkData',4:'MemoryMappedBulkData',5:'ScriptObjects',6:'ContainerHeader',
       7:'ExternalFile',8:'ShaderCodeLibrary',9:'ShaderCode',10:'PackageStoreEntry',11:'DerivedData',12:'EditorDerivedData',13:'PackageResource'}
class Toc:
    def __init__(s, path):
        d=open(path,'rb').read(); s.path=path
        assert d[:16]==b'-==--==--==--==-', 'bad magic'
        s.version=d[16]
        (s.hdrSize,s.entryCount,s.blockCount,s.blockEntrySize,s.methodCount,s.methodLen,s.blockSize,s.dirIndexSize,s.partitionCount)=struct.unpack_from('<9I',d,20)
        s.containerId=struct.unpack_from('<Q',d,56)[0]
        s.keyGuid=d[64:80]; s.flags=d[80]
        s.seedsCount=struct.unpack_from('<I',d,84)[0]; s.partitionSize=struct.unpack_from('<Q',d,88)[0]
        s.noHashCount=struct.unpack_from('<I',d,96)[0]
        o=s.hdrSize
        s.ids=[]
        for i in range(s.entryCount):
            cid,idx,pad,typ=struct.unpack_from('<QHBB',d,o+12*i); s.ids.append((cid,idx,typ))
        o+=12*s.entryCount
        s.offlen=[]
        for i in range(s.entryCount):
            b=d[o+10*i:o+10*i+10]
            off=int.from_bytes(b[0:5],'big'); ln=int.from_bytes(b[5:10],'big'); s.offlen.append((off,ln))
        o+=10*s.entryCount
        o+=4*s.seedsCount + 4*s.noHashCount
        s.blocks=[]
        for i in range(s.blockCount):
            b=d[o+12*i:o+12*i+12]
            off=int.from_bytes(b[0:5],'little'); csz=int.from_bytes(b[5:8],'little'); usz=int.from_bytes(b[8:11],'little'); m=b[11]
            s.blocks.append((off,csz,usz,m))
        o+=12*s.blockCount
        s.methods=[d[o+i*s.methodLen:o+(i+1)*s.methodLen].rstrip(b'\0').decode() for i in range(s.methodCount)]
        o+=s.methodCount*s.methodLen
        s.after=o; s.raw=d
    def flagstr(s):
        return '|'.join(n for b,n in ((1,'Compressed'),(2,'Encrypted'),(4,'Signed'),(8,'Indexed'),(16,'OnDemand')) if s.flags&b) or '0'
if __name__=='__main__':
    from collections import Counter
    for p in sys.argv[1:]:
        t=Toc(p)
        c=Counter(TYPES.get(x[2],x[2]) for x in t.ids)
        sh={k:v for k,v in c.items() if 'Shader' in str(k)}
        if sh or os.path.basename(p).startswith(('global','pakchunk0-')):
            print(os.path.basename(p),'v%d'%t.version,'flags',t.flagstr(),'entries',t.entryCount,'blocks',t.blockCount,'blocksize',t.blockSize,'methods',t.methods,'shader chunks',sh)
