import pickle,sys,collections
import os, re
H=os.environ['FM6000_REGS_H']
F=[]
for m in re.finditer(r'#define FM6000_L2AR_CAM_KEYS_([lb])_(\w+)\s+(\d+)',open(H).read()):
    kind,name,bit=m.group(1),m.group(2),int(m.group(3))
    if kind=='b': F.append((name,bit,bit))
    else:
        h=int(re.search(r'#define FM6000_L2AR_CAM_KEYS_h_%s\s+(\d+)'%name,open(H).read()).group(1)); F.append((name,bit,h))
def rule(d,s,r):
    key=inv=0; have=False
    for k in range(6):
        b=0x140000+2048*s+32*r+4*k
        w=[d.get(b+i) for i in range(4)]
        if None in w: w=[0,0,0,0]
        else: have=True
        inv|=(w[0]|(w[1]<<32))<<(64*k); key|=(w[2]|(w[3]<<32))<<(64*k)
    return have,key,inv
def cond(key,inv,lo,hi):
    out=''
    for b in range(hi,lo-1,-1):
        out+={(1,1):'.',(1,0):'1',(0,1):'0',(0,0):'X'}[(key>>b&1,inv>>b&1)]
    return out
def describe(key,inv):
    parts=[]
    for name,lo,hi in F:
        c=cond(key,inv,lo,hi)
        if set(c)=={'.'} or name.startswith('reserved'): continue
        if name=='SMASK':
            allowed=[p for p in range(76) if c[75-p]!='0']
            parts.append('SMASK=' + ('none' if not allowed else 'all' if len(allowed)==76 else str(allowed)))
        elif name=='ACTION_FLAGS':
            bits=[(75-i,ch) for i,ch in enumerate(c) if ch in '01']
            parts.append('FLAGS{'+','.join(f'{b}={v}' for b,v in bits)+'}')
        else:
            v=c.replace('.','*'); parts.append(f'{name}={v}')
    return parts
if __name__=='__main__':
    f=pickle.load(open(sys.argv[1],'rb'))
    for s in range(8):
        for r in range(64):
            have,key,inv=rule(f,s,r)
            if not have: continue
            x=cond(key,inv,0,383)
            if 'X' in x: continue
            ram=(f.get(0x145400+128*s+2*r,0), f.get(0x145400+128*s+2*r+1,0))
            print(f's{s} r{r:2d} ram={ram[0]:08x}.{ram[1]:08x} '+' '.join(describe(key,inv)))
