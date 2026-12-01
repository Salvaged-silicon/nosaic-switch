"""An L2AR simulator per datasheet 5.17, over a register image (dict addr->word).
Outputs are resolved by meaning -- profile contents rather than profile
indices, the sequence of DMASK transforms applied -- so two images that
number things differently compare equal when they decide the same."""
import sys, random
sys.path.insert(0, __file__.rsplit('/',1)[0])
import fields as F
M384=(1<<384)-1
KEYF={}
for n,(lo,hi) in F.FIELDS['L2AR_CAM_KEYS'].items():
    if not n.startswith('reserved'): KEYF[n]=(lo,hi)
MUX=[('QOS','MuxOutput_QOS','L2AR_ACTION_QOS','QOS_PROFILE','L2AR_QOS_PROFILE_TABLE'),
     ('MAWB','MuxOutput_MA_WRITEBACK','L2AR_ACTION_MA_WRITEBACK','MA_WRITEBACK_PROFILE','L2AR_MA_WRITEBACK_PROFILE_TABLE'),
     ('DGLORT','MuxOutput_DGLORT','L2AR_ACTION_DGLORT','DGLORT_PROFILE','L2AR_DGLORT_PROFILE_TABLE'),
     ('W16AB','MuxOutput_W16AB','L2AR_ACTION_W16AB','W16AB_PROFILE','L2AR_W16AB_PROFILE_TABLE'),
     ('W16CDEF','MuxOutput_W16CDEF','L2AR_ACTION_W16CDEF','W16CDEF_PROFILE','L2AR_W16CDEF_PROFILE_TABLE'),
     ('W8','MuxOutput_W8ABCDE','L2AR_ACTION_W8ABCDE','W8ABCDE_PROFILE','L2AR_W8ABCDE_PROFILE_TABLE'),
     ('W4','MuxOutput_W4','L2AR_ACTION_W4','W4_PROFILE','L2AR_W4_PROFILE_TABLE'),
     ('VID','MuxOutput_VID','L2AR_ACTION_VID','VID_PROFILE','L2AR_VID_PROFILE_TABLE'),
     ('DMASKIDX','MuxOutput_DMASK_IDX','L2AR_ACTION_DMASK_IDX','DMASK_IDX_PROFILE','L2AR_DMASK_IDX_PROFILE_TABLE'),
     ('ST5AB','MuxOutput_STATS_IDX5AB','L2AR_ACTION_STATS_IDX5AB','STATS_IDX5AB_PROFILE','L2AR_STATS_IDX5AB_PROFILE_TABLE'),
     ('ST5C','MuxOutput_STATS_IDX5C','L2AR_ACTION_STATS_IDX5C','STATS_IDX5C_PROFILE','L2AR_STATS_IDX5C_PROFILE_TABLE'),
     ('ST12A','MuxOutput_STATS_IDX12A','L2AR_ACTION_STATS_IDX12A','STATS_IDX12A_PROFILE','L2AR_STATS_IDX12A_PROFILE_TABLE'),
     ('ST12B','MuxOutput_STATS_IDX12B','L2AR_ACTION_STATS_IDX12B','STATS_IDX12B_PROFILE','L2AR_STATS_IDX12B_PROFILE_TABLE'),
     ('ST16A','MuxOutput_STATS_IDX16A','L2AR_ACTION_STATS_IDX16A','STATS_IDX16A_PROFILE','L2AR_STATS_IDX16A_PROFILE_TABLE'),
     ('ST16B','MuxOutput_STATS_IDX16B','L2AR_ACTION_STATS_IDX16B','STATS_IDX16B_PROFILE','L2AR_STATS_IDX16B_PROFILE_TABLE')]
def packed(img,reg,i):
    fl=F.FIELDS[reg]; v=F.value(F.words(img,reg,i>>2))
    return {n[:-2]:(v>>fl[n][0])&((1<<(fl[n][1]-fl[n][0]+1))-1) for n in fl if n[-2:]=='_%d'%(i&3)}
class Prog:
    def __init__(self,img):
        self.rules=[[None]*64 for _ in range(8)]
        cfg=img.get(F.addr('L2AR_SLICE_CFG'),0); self.chain=cfg&255; self.disable=cfg>>8&255
        for s in range(8):
            for r in range(64):
                key=inv=0
                for k in range(6):
                    w=F.words(img,'L2AR_CAM',s,r,k)
                    inv|=(w[0]|w[1]<<32)<<(64*k); key|=(w[2]|w[3]<<32)<<(64*k)
                if (key|inv)&M384!=M384: continue      # some bit never matches
                dk=di=0
                for k in range(2):
                    d=F.decode('L2AR_CAM_DMASK',F.words(img,'L2AR_CAM_DMASK',s,r,k))
                    dk|=d['Key']<<(38*k); di|=d['KeyInvert']<<(38*k)
                ram=F.decode('L2AR_RAM',F.words(img,'L2AR_RAM',s,r)); i=64*s+r
                a={'tag':ram['FLAGS_TAG'],'next':ram['DMT_NEXT_STAGE']}
                if ram['TransformDestMask']:
                    a['dmt']=[tuple(sorted(F.decode('L2AR_ACTION_DMT',F.words(img,'L2AR_ACTION_DMT',st,ram['DMT_PROFILE'])).items())) for st in range(3)]
                if ram['SetCpuCode']: a['cpu']=packed(img,'L2AR_ACTION_CPU_CODE',i)['CPU_CODE']
                if ram['SetTrapHeader']: a['trap']=tuple(sorted(packed(img,'L2AR_ACTION_TRAP_HEADER',i).items()))
                for m in range(4):
                    if ram['SetMirror_%d'%m]:
                        v=img.get(F.REGS['L2AR_ACTION_MIRROR']['base']+128*m+(i>>2),0); j=i&3
                        a['mir%d'%m]=tuple((v>>(4*q+j))&1 for q in range(4))
                for nm,bit,areg,af,preg in MUX:
                    if ram[bit]:
                        p=packed(img,areg,i)[af]
                        a[nm]=tuple(sorted(F.decode(preg,F.words(img,preg,p)).items()))
                self.rules[s][r]=(key,inv,dk,di,a)
        self.fcam=[]
        for c in range(2):
            pol=F.value(F.words(img,'L2AR_FLAGS_CAM_POLARITY',c)); val=F.value(F.words(img,'L2AR_FLAGS_CAM_VALUE',c))
            ents=[]
            for fl in range(76):
                d=F.decode('L2AR_FLAGS_CAM',F.words(img,'L2AR_FLAGS_CAM',c,fl)); ents.append((d['Key'],d['KeyInvert']))
            self.fcam.append((pol,val,ents))
def match(x,key,inv,width):
    m=(1<<width)-1
    return (x & ~key & m)==0 and (~x & ~inv & m)==0
def dmask_match(dm,dk,di):
    # OR semantics (Table 5-71): the field matches if any bit it names
    # (Key=1, KeyInvert=0) is set in DMASK_A, or if it names none
    want=dk&~di&((1<<76)-1)
    return want==0 or (dm&want)!=0
def run(p,key384,dmask_a):
    out={'dmt':[]}; tags=0; stage=0
    for s in range(8):
        if p.disable>>s&1: continue
        win=None
        for r in range(63,-1,-1):
            ru=p.rules[s][r]
            if ru and match(key384,ru[0],ru[1],384) and dmask_match(dmask_a,ru[2],ru[3]): win=ru; break
        if win is None: continue
        a=win[4]; tags|=a['tag']<<(8*s)
        if a['next']: stage=min(2,stage+1)
        for k,v in a.items():
            if k=='dmt': out['dmt'].append(v[stage])
            elif k not in ('tag','next'): out[k]=v
    flags=(key384>>76)&((1<<76)-1); setm=0; setv=0
    for pol,val,ents in p.fcam:
        for fl in range(76):
            k,iv=ents[fl]; hit=(k|iv)&((1<<64)-1)==(1<<64)-1 and match(tags,k,iv,64)
            if hit ^ (pol>>fl&1):
                setm|=1<<fl; setv=(setv&~(1<<fl))|((val>>fl&1)<<fl)
    out['flags']=(flags&~setm)|setv
    out['dmt']=tuple(out['dmt'])
    return out
def directed_input(p,rnd):
    """A key aimed at a random live rule of p: its care bits set as it wants,
    the rest random."""
    live=[(s,r) for s in range(8) for r in range(64) if p.rules[s][r]]
    s,r=rnd.choice(live); key,inv,dk,di,_=p.rules[s][r]
    x=rnd.getrandbits(384)
    care=(key^inv)&M384; want=key&~inv
    x=(x&~care)|(want&care)
    lo,hi=KEYF['SMASK']; sm=(x>>lo)&((1<<76)-1); allowed=[q for q in range(76) if not (care>>(lo+q)&1) or (want>>(lo+q)&1)]
    port=rnd.choice(allowed) if allowed and rnd.random()<0.9 else rnd.randrange(76)
    x=(x&~(((1<<76)-1)<<lo))|((1<<port)<<lo)
    dm=rnd.getrandbits(76)
    if rnd.random()<0.3: dm=0
    return x,dm
