import pickle, os, collections, sys
import psim; psim.SEMANTICS=os.environ.get("PSIM_SEM","sim")
from psim import run; from load_eos import load; import corpus2
def load_ours(path='ours.txt'):
    prog=[[None]*128 for _ in range(28)]; init={}
    for l in open(path):
        p=l.split()
        if p[0]=='init': init[int(p[1])]=int(p[2],16); continue
        s,e=int(p[0]),int(p[1]); w=[int(x,16) for x in p[2:]]
        inv=w[0]|(w[1]<<32); key=w[2]|(w[3]<<32)
        a=w[4]|(w[5]<<32)|(w[6]<<64)|(w[7]<<96)
        prog[s][e]=(key,inv,a)
    return prog,init
kind={40:0,20:0,41:0,0:1,1:2,3:3}
ours,init=load_ours()
_,eos_init=load()
ref=pickle.load(open('eos_ref.pkl','rb')) if os.path.exists('eos_ref.pkl') else {(p,n):None for p in (40,20,1,0,3,41) for n in corpus2.build()}
if psim.SEMANTICS!='sim' or None in ref.values():
    eprog,_=load(); corp0=corpus2.build()
    ref={(p,n):tuple(x if i==0 else x for i,x in enumerate(run(eprog,corp0[n],*eos_init(p),-1)[:2])) for (p,n) in ref}
    ref={k:(tuple(v[0]),v[1]) for k,v in ref.items()}
corp=corpus2.build()
bad=collections.Counter(); ex={}
for (p,n),(F,fl) in ref.items():
    st=init[kind[p]]; _,ifl=eos_init(p)
    G,gl,cs,path=run(ours,corp[n],st,ifl,-1)
    if tuple(G)!=F or gl!=fl:
        fd=[i for i in range(44) if G[i]!=F[i]]; xd=gl^fl
        key=(p if p in (0,1,3) else 'front', n.split('/')[-1] if '/' in n else n, tuple(fd), xd)
        bad[key]+=1; ex.setdefault(key,(p,n,F,fl,G,gl))
total=len(ref); nbad=sum(bad.values())
print(f'{total-nbad}/{total} equal')
for k,c in sorted(bad.items(), key=lambda x:-x[1])[:int(sys.argv[1]) if len(sys.argv)>1 else 25]:
    p,n,F,fl,G,gl=ex[k]
    fdesc=' '.join(f'{i}:{F[i]:04x}->{G[i]:04x}' for i in k[2])
    print(f'{c:4d}x port {p} {n}: fields {fdesc} | flags eos-only {[b for b in range(40) if (fl&~gl)>>b&1]} ours-only {[b for b in range(40) if (gl&~fl)>>b&1]}')
