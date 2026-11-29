import pickle
import os
def load(path=os.environ.get('FM6000_IMAGE', 'image.pkl')):
    f=pickle.load(open(path,'rb'))
    prog=[[None]*128 for _ in range(28)]
    for s in range(28):
        for e in range(128):
            c=[f.get(0x100000+1024*s+4*e+k) for k in range(4)]
            r=[f.get(0x100200+1024*s+4*e+k) for k in range(4)]
            if None in c: continue
            inv=c[0]|(c[1]<<32); key=c[2]|(c[3]<<32)
            if ((key|inv)&((1<<64)-1)) != (1<<64)-1: continue   # some bit never matches -> unused
            a=0
            for k in range(4): a|=(r[k] or 0)<<(32*k)
            prog[s][e]=(key,inv,a)
    # entry 0 is the default even if never-match
    for s in range(28):
        if prog[s][0] is None:
            r=[f.get(0x100200+1024*s+k) or 0 for k in range(4)]
            a=0
            for k in range(4): a|=r[k]<<(32*k)
            prog[s][0]=(0,0,a)
    init=lambda p:(f.get(0x108000+2*p,0), [ (f.get(0x108200+4*p+2*(i//4)+((i%4)//2),0)>>(16*(i%2)))&0xffff for i in range(8)])
    return prog,init
