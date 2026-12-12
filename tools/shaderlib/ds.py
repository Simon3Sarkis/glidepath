import sys
sys.path.insert(0,'.')
import fn, capstone
md=capstone.Cs(capstone.CS_ARCH_X86,capstone.CS_MODE_64)
def dis(rva,n=0x200,show=True):
    o=fn.p.off(rva); code=fn.p.m[o:o+n]; out=[]
    for i in md.disasm(code,rva):
        out.append(i)
        if show: print('  0x%X: %s %s'%(i.address,i.mnemonic,i.op_str))
    return out
if __name__=='__main__':
    dis(int(sys.argv[1],16),int(sys.argv[2],16) if len(sys.argv)>2 else 0x200)
