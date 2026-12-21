import sys
from img import *
def classdesc(name):
    s=[x for x in find_all(name.encode()+b'\0') if cstr(x)==name]
    for sa in s:
        for d in find_all(struct.pack('<I',sa)):
            if u32(d+12)<0x100000 and u32(d+12)>0: return d
def getclassfns(desc):
    out=[]
    for off in (0x28,):
        for x in find_all(b'\xa1'+struct.pack('<I',desc-off),TS,TE):
            if rd(x+5,1)==b'\xc3': out.append(x)
    return out
def vtables(desc):
    res=[]
    for f in getclassfns(desc):
        for y in find_all(struct.pack('<I',f)): res.append((f,y))
    return res
if __name__=='__main__':
    for n in sys.argv[1:]:
        d=classdesc(n); print(n,'desc',hex(d) if d else None)
        if d:
            for f,y in vtables(d): print('  getclass',hex(f),'slot',hex(y))
