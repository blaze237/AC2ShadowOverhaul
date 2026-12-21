import sys,struct,os,re
sys.path.insert(0,'/tmp/fs')
from unpack import MAGIC,block
from multiprocessing import Pool
OUT=sys.argv[1]
def fnv(code):
    h=2166136261
    for x in code:
        h=((h^x)*16777619)&0xffffffff
    return h
def names(b,t):
    try:
        size,creator,ver,n,cinfo,flags,target=struct.unpack_from('<7I',b,t)
        r=[]
        for i in range(min(n,300)):
            nm,rs,ri,rc,res,ti,dv=struct.unpack_from('<IHHHHII',b,t+cinfo+20*i)
            e=b.find(b'\0',t+nm,t+nm+120)
            r.append((b[t+nm:e].decode('latin1'),'bisc'[rs] if rs<4 else '?',ri,rc))
        return r
    except Exception: return None
def shaders(b,src):
    res=[]
    for m in re.finditer(rb'CTAB',b):
        c=m.start(); s=c-8
        if s<0: continue
        ver=struct.unpack_from('<I',b,s)[0]
        if ver>>16 not in (0xFFFF,0xFFFE) : continue
        com=struct.unpack_from('<I',b,s+4)[0]
        if com&0xFFFF!=0xFFFE: continue
        end=b.find(b'\xff\xff\x00\x00',s+8)
        while end>=0 and (end-s)%4: end=b.find(b'\xff\xff\x00\x00',end+1)
        if end<0: continue
        code=b[s:end+4]
        res.append((src,ver,code,names(b,c+4)))
    return res
def work(fn):
    b=open(fn,'rb').read()
    found=shaders(b,'raw')
    i=b.find(MAGIC)
    while i>=0:
        d,p,k=block(b,i)
        if d and b'CTAB' in d: found+=shaders(d,'lzo@%x'%i)
        i=b.find(MAGIC,i+8)
    seen={}
    for src,ver,code,nm in found:
        h=fnv(code)
        if h in seen: continue
        seen[h]=1
        kind='vs' if ver>>16==0xFFFE else 'ps'
        nmstr=' '.join('%s(%s%d)'%(a,r,ri) for a,r,ri,rc in (nm or []))
        open(os.path.join(OUT,'%s_%08X.cso'%(kind,h)),'wb').write(code)
        yield_line='%s_%08X %s v%x %s %s'%(kind,h,os.path.basename(fn),ver&0xffff,src,nmstr)
        seen[h]=yield_line
    return [v for v in seen.values()]
if __name__=='__main__':
    os.makedirs(OUT,exist_ok=True)
    fs=sys.argv[2:]
    with Pool(6) as p:
        for lines in p.imap_unordered(work,fs):
            for l in lines: print(l)
            sys.stdout.flush()
