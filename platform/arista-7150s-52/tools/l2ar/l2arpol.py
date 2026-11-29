"""L2AR policy, decoded rule by rule into what each rule does (reads an image,
embeds nothing). usage: l2arpol.py IMAGE.pkl"""
import sys, pickle
sys.path.insert(0, __file__.rsplit('/',1)[0])
import fields as F, l2ar
img=dict(pickle.load(open(sys.argv[1],'rb')))
RAMF=F.FIELDS['L2AR_RAM']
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
def field(reg,i):
    """rule i's packed field in a 4-per-word action table"""
    fl=F.FIELDS[reg]; ws=F.words(img,reg,i>>2); v=F.value(ws)
    names=sorted((n for n in fl if n[-2:]=='_%d'%(i&3)), key=lambda n: fl[n][0])
    return {n[:-2]:(v>>fl[n][0])&((1<<(fl[n][1]-fl[n][0]+1))-1) for n in names}
def short(d): return ' '.join(f'{k}={v:x}' for k,v in d.items() if v)
def mask(m): 
    b=[p for p in range(76) if m>>p&1]
    return 'none' if not b else 'all' if len(b)==76 else ('all-but-'+str(sorted(set(range(76))-set(b))) if len(b)>60 else str(b))
def dmt(stage,prof):
    d=F.decode('L2AR_ACTION_DMT',F.words(img,'L2AR_ACTION_DMT',stage,prof))
    return f"CmdA={d['CmdA']} CmdB={d['CmdB']} code={d['ACTION_DROP_CODE']:#x} M={mask(d['ACTION_DMASK'])}"
slice_cfg=img.get(F.addr('L2AR_SLICE_CFG'),0)
print(f'L2AR_SLICE_CFG {slice_cfg:#x} (ChainedPrecedence {slice_cfg&255:#04x}, SliceDisable {slice_cfg>>8&255:#04x})')
for s in range(8):
    print(f'=== slice {s}')
    for r in range(64):
        have,key,inv=l2ar.rule(img,s,r)
        if not have or 'X' in l2ar.cond(key,inv,0,383): continue
        i=64*s+r
        ram=F.decode('L2AR_RAM',F.words(img,'L2AR_RAM',s,r))
        acts=[]
        if ram.get('FLAGS_TAG'): acts.append(f"tag={ram['FLAGS_TAG']:#04x}")
        if ram.get('DMT_NEXT_STAGE'): acts.append('NEXT_STAGE')
        if ram.get('TransformDestMask'):
            p=ram['DMT_PROFILE']; v={st:dmt(st,p) for st in range(3)}
            acts.append(f"DMT[{p}] "+(v[0] if len(set(v.values()))==1 else ' | '.join(f's{k}:{x}' for k,x in v.items())))
        if ram.get('SetCpuCode'): acts.append(f"cpu_code={field('L2AR_ACTION_CPU_CODE',i)['CPU_CODE']:#x}")
        if ram.get('SetTrapHeader'): acts.append('trap_hdr '+short(field('L2AR_ACTION_TRAP_HEADER',i)))
        for m in range(4):
            if ram.get('SetMirror_%d'%m):
                fl=F.FIELDS['L2AR_ACTION_MIRROR']; v=F.value(F.words(img,'L2AR_ACTION_MIRROR',m,i>>2) if False else [img.get(F.REGS['L2AR_ACTION_MIRROR']['base']+128*m+(i>>2),0)])
                acts.append(f"mirror{m} rx={v>>(i&3)&1} tx={v>>(4+(i&3))&1}")
        for nm,bit,areg,af,preg in MUX:
            if ram.get(bit):
                p=field(areg,i).get(af,0)
                prof=F.decode(preg,F.words(img,preg,p))
                acts.append(f"{nm}[{p}]{{{short(prof)}}}")
        cond=' '.join(l2ar.describe(key,inv))
        print(f' r{r:2d} IF {cond or "(always)"}\n      THEN {" ; ".join(acts) or "(nothing)"}')
