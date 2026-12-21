import ctypes,sys
d=ctypes.WinDLL('d3dcompiler_47.dll')
class Blob(ctypes.Structure): pass
def dis(path):
    b=open(path,'rb').read()
    out=ctypes.c_void_p()
    r=d.D3DDisassemble(b,len(b),0,None,ctypes.byref(out))
    if r: return 'err %x'%(r&0xffffffff)
    vt=ctypes.cast(ctypes.cast(out,ctypes.POINTER(ctypes.c_void_p))[0],ctypes.POINTER(ctypes.c_void_p))
    ptr=ctypes.WINFUNCTYPE(ctypes.c_void_p,ctypes.c_void_p)(vt[3])(out)
    n=ctypes.WINFUNCTYPE(ctypes.c_size_t,ctypes.c_void_p)(vt[4])(out)
    return ctypes.string_at(ptr,n).decode('latin1')
for p in sys.argv[1:]:
    print(dis(p))
