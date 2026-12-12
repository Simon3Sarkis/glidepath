import ctypes, ctypes.wintypes as W, struct
k32=ctypes.WinDLL('kernel32',use_last_error=True)
k32.LoadLibraryExW.restype=ctypes.c_void_p; k32.LoadLibraryExW.argtypes=[W.LPCWSTR,W.HANDLE,W.DWORD]
k32.LoadLibraryW.restype=ctypes.c_void_p; k32.LoadLibraryW.argtypes=[W.LPCWSTR]
k32.GetProcAddress.restype=ctypes.c_void_p; k32.GetProcAddress.argtypes=[ctypes.c_void_p,ctypes.c_void_p]
k32.VirtualProtect.argtypes=[ctypes.c_void_p,ctypes.c_size_t,W.DWORD,ctypes.POINTER(W.DWORD)]
SAFE=('kernel32','kernelbase','ntdll','vcruntime140','msvcp140','ucrtbase','api-ms-win-crt-','api-ms-win-core-')
def rd(addr,n): return ctypes.string_at(addr,n)
def fill_imports(base):
    """resolve the mapped exe's imports from system / C runtime DLLs only (game DLLs are left unresolved)"""
    e=struct.unpack('<I',rd(base+0x3C,4))[0]
    irva,isz=struct.unpack('<II',rd(base+e+24+120,8))   # import directory (PE32+)
    done=skipped=0; o=base+irva
    while True:
        oft,ts,fc,name,ft=struct.unpack('<IIIII',rd(o,20))
        if not name: break
        dll=ctypes.string_at(base+name).decode()
        o+=20
        if not dll.lower().startswith(SAFE): skipped+=1; continue
        h=k32.LoadLibraryW(dll)
        if not h: skipped+=1; continue
        t=base+(oft or ft); iat=base+ft; i=0
        while True:
            v=struct.unpack('<Q',rd(t+8*i,8))[0]
            if not v: break
            p=k32.GetProcAddress(h, ctypes.c_void_p(v&0xFFFF)) if v>>63 else k32.GetProcAddress(h, ctypes.c_char_p(ctypes.string_at(base+(v&0x7FFFFFFF)+2)))
            if p:
                old=W.DWORD(); slot=iat+8*i
                k32.VirtualProtect(slot,8,0x04,ctypes.byref(old)); ctypes.c_uint64.from_address(slot).value=p; k32.VirtualProtect(slot,8,old,ctypes.byref(old))
            i+=1
        done+=1
    return done,skipped
class Oodle:
    def __init__(s, exe, rva):
        s.base=k32.LoadLibraryExW(exe,None,1)   # DONT_RESOLVE_DLL_REFERENCES: nothing in the exe runs
        assert s.base, ctypes.get_last_error()
        s.imports=fill_imports(s.base)
        F=ctypes.CFUNCTYPE(ctypes.c_int64, ctypes.c_void_p, ctypes.c_int64, ctypes.c_void_p, ctypes.c_int64, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                           ctypes.c_void_p, ctypes.c_int64, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int64, ctypes.c_int)
        s.f=F(s.base+rva)
        s.mem=ctypes.create_string_buffer(8<<20)
    def dec(s, comp, rawLen):
        out=ctypes.create_string_buffer(rawLen)
        n=s.f(comp, len(comp), out, rawLen, 1, 0, 0, None, 0, None, None, s.mem, len(s.mem), 3)
        if n!=rawLen: raise ValueError('oodle returned %d of %d'%(n,rawLen))
        return out.raw
