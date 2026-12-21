import sys,struct,ctypes,os,re,mmap
L=ctypes.CDLL(r"C:\Users\Danni\Share\EaglePatchShadows\AnvilToolkit Release V1.3.7 455 1.3.7 2026-09-09T21-31Z ichknvyGC\Libs\lzo.dll")
MAGIC=bytes.fromhex('33AAFB5799FA0410')
FUN={1:'lzo1x_decompress_safe',2:'lzo2a_decompress_safe',5:'lzo1c_decompress_safe'}
def dec(kind,src,n):
    out=ctypes.create_string_buffer(n+64); ol=ctypes.c_size_t(n+64)
    r=getattr(L,FUN[kind])(src,ctypes.c_size_t(len(src)),out,ctypes.byref(ol),None)
    return out.raw[:ol.value] if r==0 else None
def block(b,i):
    ver,kind,mx1,mx2,nch=struct.unpack_from('<HBHHH',b,i+8)
    p=i+8+9
    sizes=[struct.unpack_from('<HH',b,p+4*k) for k in range(nch)]
    p+=4*nch
    out=[]
    for us,cs in sizes:
        p+=4 # checksum
        data=b[p:p+cs]; p+=cs
        if us==cs: out.append(data)
        else:
            d=dec(kind,data,us)
            if d is None or len(d)!=us: return None,p,kind
            out.append(d)
    return b''.join(out),p,kind
if __name__=='__main__':
    b=open(sys.argv[1],'rb').read()
    i=b.find(MAGIC); n=0; bad=0; kinds={}
    while i>=0:
        d,p,k=block(b,i); kinds[k]=kinds.get(k,0)+1
        if d is None: bad+=1
        else: n+=1
        i=b.find(MAGIC,i+8)
    print(n,bad,kinds)
