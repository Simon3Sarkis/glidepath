import struct, sys, mmap
class PE:
    def __init__(s, path):
        f=open(path,'rb'); s.m=mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ); m=s.m
        e=struct.unpack_from('<I',m,0x3c)[0]; s.nsec=struct.unpack_from('<H',m,e+6)[0]; opt=struct.unpack_from('<H',m,e+20)[0]
        s.imagebase=struct.unpack_from('<Q',m,e+24+24)[0]
        s.secs=[]
        so=e+24+opt
        for i in range(s.nsec):
            name=m[so+i*40:so+i*40+8].rstrip(b'\0').decode(errors='replace')
            vsz,va,rsz,raw=struct.unpack_from('<IIII',m,so+i*40+8); ch=struct.unpack_from('<I',m,so+i*40+36)[0]
            s.secs.append((name,va,vsz,raw,rsz,ch))
        dd=e+24+112  # data dirs for PE32+
        s.exc_rva,s.exc_sz=struct.unpack_from('<II',m,dd+3*8)
    def off(s,rva):
        for n,va,vsz,raw,rsz,ch in s.secs:
            if va<=rva<va+max(vsz,rsz): return raw+(rva-va)
    def rva(s,off):
        for n,va,vsz,raw,rsz,ch in s.secs:
            if raw<=off<raw+rsz: return va+(off-raw)
    def exec_secs(s): return [x for x in s.secs if x[5]&0x20000000]
    def funcs(s):
        o=s.off(s.exc_rva); n=s.exc_sz//12
        return [struct.unpack_from('<III',s.m,o+i*12) for i in range(n)]
    def leas_to(s, target_rva):
        out=[]
        for n,va,vsz,raw,rsz,ch in s.exec_secs():
            data=s.m[raw:raw+rsz]
            i=0
            import re
            for mt in re.finditer(rb'[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]', data):
                k=mt.start()
                if k+7>len(data): continue
                d=struct.unpack_from('<i',data,k+3)[0]
                if va+k+7+d==target_rva: out.append(va+k)
        return out
