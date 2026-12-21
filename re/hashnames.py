import re as R, zlib, pickle, os
from img import *
_cache=os.path.join(os.path.dirname(os.path.abspath(__file__)),'build','crcnames.pkl')
def crcmap():
    if os.path.exists(_cache): return pickle.load(open(_cache,'rb'))
    m={}
    for x in R.finditer(rb'[A-Za-z_][A-Za-z0-9_:]{2,80}', bytes(mem)):
        s=x.group()
        m.setdefault(zlib.crc32(s)&0xffffffff, s.decode())
        m.setdefault(zlib.crc32(s.lower())&0xffffffff, s.decode()+'(lc)')
    pickle.dump(m,open(_cache,'wb')); return m
CM=crcmap()
def dumpfields(desc):
    print('class',cstr(u32(desc)),'size',hex(u32(desc+12)),'parent/hash',hex(u32(desc+4)),hex(u32(desc+8)))
    p=u32(desc-0x20); n=u32(desc-0x1c)
    for i in range(n):
        f=p+0x20*i; w=[u32(f+4*k) for k in range(8)]
        print('  ',CM.get(w[1],hex(w[1])), ' type',CM.get(w[2],hex(w[2])), [hex(v) for v in w], 'off?',hex(w[4]>>18) if w[4] else '')
if __name__=='__main__':
    import sys
    for a in sys.argv[1:]: dumpfields(int(a,16))
