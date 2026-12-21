import struct,glob,os,re,collections
lines=open('C:/Users/Danni/AppData/Local/Temp/fs/all.txt',encoding='latin1').read().splitlines()
where=collections.defaultdict(set)
for l in lines:
    p=l.split(' ',2); where[p[0]].add(p[1].replace('DataPC_','').replace('.forge',''))
def ctab(code):
    c=code.find(b'CTAB'); t=c+4
    size,creator,ver,n,cinfo,flags,target=struct.unpack_from('<7I',code,t)
    r=[]
    for i in range(n):
        nm,rs,ri,rc,res,ti,dv=struct.unpack_from('<IHHHHII',code,t+cinfo+20*i)
        e=code.find(b'\0',t+nm); r.append((code[t+nm:e].decode('latin1'),rs,ri,rc))
    return r
def texcoords(code):
    w=struct.unpack('<%dI'%(len(code)//4),code); i=1; m=0
    while i<len(w):
        tok=w[i]; op=tok&0xffff
        if op==0xFFFE: i+=1+(tok>>16); continue
        if op==0xFFFF: break
        ln=(tok>>24)&0xf
        if op==0x1F:
            u=w[i+1]; d=w[i+2]; rt=((d>>28)&7)|((d>>8)&0x18)
            if (u&0x1f)==5 and rt==1: m|=1<<((u>>16)&0xf)
        i+=1+ln
    return m
KS=[("g_ReflectionSampler",7),("g_DepthSampler",8),("g_WorldLightMapSampler",12),("g_CloudShadowSampler",14),("g_ShadowSampler",15)]
KC=[("g_ReverseProjectionParams",False,0,1),("g_WorldToView",False,6,3),("g_FogColor",False,16,1),("g_FogParams",False,17,1),("g_AmbientCube",False,24,6),("g_ShadowedDirect",False,52,2),("g_ShadowCascadesRangesMin",False,64,1),("g_ShadowCascadesRangesMax",False,65,1),("g_NormalShadowBiasPerCascade",False,71,1),("g_LightDirShadowBiasPerCascade",False,72,1),("g_ShadowFadeParams",False,74,1),("g_ShadowNearFar",False,75,1),("g_ShadowScalesX",False,82,1),("g_ShadowScalesY",False,83,1),("g_ShadowOffsetsX",False,84,1),("g_ShadowOffsetsY",False,85,1),("g_ShadowMapSize",False,86,1),("g_WorldLightmapParameters",False,87,1),("g_WorldLightmapUVParameters",False,88,1),("g_WorldLightmapZOffsetParameters",False,89,1),("g_VPosToUV",False,100,1),("g_CloudUVScaleOffset",False,115,1),("WaterColor_",True,138,1),("DiffuseLightingColor_",True,144,1),("SpecularColor_",True,145,1),("ReflectionColor_",True,148,1)]
res=[]
for f in sorted(glob.glob('C:/Users/Danni/AppData/Local/Temp/fs/out/ps_*.cso')):
    code=open(f,'rb').read()
    try: t=ctab(code)
    except Exception: continue
    names={n:(rs,ri,rc) for n,rs,ri,rc in t}
    if not any(n.startswith('WaterColor_') for n in names): continue
    h=os.path.basename(f)[:-4]
    samp=lambda n: names[n][1] if n in names and names[n][0]==3 else -1
    why=''
    if samp('g_ReflectionSampler')<0 or samp('g_DepthSampler')<0: why='no reflection/depth sampler'
    for n,r in KS:
        if not why and samp(n)!=r: why='%s at s%d'%(n,samp(n))
    remap=0
    for n,pre,r,c in KC:
        if why: break
        k=[(nn,v) for nn,v in names.items() if v[0]==2 and (nn.startswith(n) if pre else nn==n)]
        if not k or k[0][1][2]<c: why=n+(' short' if k else ' missing')
        elif k[0][1][1]!=r: remap+=1
    if not why and (texcoords(code)&0xFC)!=0xFC: why='texcoords %x'%texcoords(code)
    samplers=' '.join('%s:s%d'%(n,v[1]) for n,v in names.items() if v[0]==3)
    res.append((why or ('OK' + (' remap%d'%remap if remap else '')),h,len(code)//4,sorted(where[h]),samplers))
res.sort()
for r in res: print(r[0],'|',r[1],r[2],'|',','.join(r[3]),'|',r[4])
