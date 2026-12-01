"""Field layouts of every FM6000 register, from the SDK header (facts only),
and a generic decoder of one entry's words into named fields."""
import re, os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import regdb
H=os.environ['FM6000_REGS_H']
_src=open(H).read()
FIELDS={}
for m in re.finditer(r'#define FM6000_(\w+?)_([lbh])_(\w+)\s+(\d+)',_src):
    reg,kind,name,bit=m.group(1),m.group(2),m.group(3),int(m.group(4))
    d=FIELDS.setdefault(reg,{})
    lo,hi=d.get(name,(None,None))
    if kind=='b': d[name]=(bit,bit)
    elif kind=='l': d[name]=(bit,hi if hi is not None else bit)
    else: d[name]=(lo if lo is not None else bit,bit)
REGS={r['name'][7:]:r for r in regdb.load(H)}
def addr(reg,*idx):
    r=REGS[reg]; a=r['base']
    for i,s in zip(idx,r['strides']): a+=i*s
    return a
def words(img,reg,*idx):
    a=addr(reg,*idx); return [img.get(a+k,0) for k in range(REGS[reg]['width'])]
def value(ws):
    v=0
    for k,w in enumerate(ws): v|=w<<(32*k)
    return v
def decode(reg,ws,skip_zero=True):
    v=value(ws); out={}
    # prefer leaf fields over aggregates that contain them
    fl=FIELDS.get(reg,{})
    names=sorted(fl, key=lambda n: fl[n])
    for n in names:
        lo,hi=fl[n]
        if n.startswith('reserved'): continue
        x=(v>>lo)&((1<<(hi-lo+1))-1)
        out[n]=x
    return out
