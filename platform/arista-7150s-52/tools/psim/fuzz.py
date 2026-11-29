"""Random structured frames through both parser programs; report differences."""
import random, sys, struct, collections, multiprocessing as mp
import os, psim; psim.SEMANTICS=os.environ.get("PSIM_SEM","sim")
from psim import run; from load_eos import load
exec(open('diff_ours.py').read().split("kind=")[0])
KIND={40:0,20:0,41:0,0:1,1:2,3:3}
def csum(h):
    s=sum(struct.unpack('!%dH'%(len(h)//2),h))
    while s>>16: s=(s&0xffff)+(s>>16)
    return (~s)&0xffff
def rb(r,n): return bytes(r.getrandbits(8) for _ in range(n))
def l4(r,proto):
    if proto==17 and r.random()<0.7:
        pp=r.choice([319,320,319,4789,r.getrandbits(16)])
        sp,dp=(r.getrandbits(16),pp) if r.random()<0.7 else (pp,r.getrandbits(16))
        return struct.pack('!HHHH',sp,dp,r.getrandbits(16),r.choice([0,r.getrandbits(16)]))+rb(r,32)
    if proto==6 and r.random()<0.7:
        return struct.pack('!HHII',r.getrandbits(16),r.getrandbits(16),r.getrandbits(32),r.getrandbits(32))+bytes([r.choice([0x50,0x60,0x80,0xf0,r.getrandbits(8)]),r.getrandbits(8)])+rb(r,30)
    return rb(r,40)
def frame(r,port):
    da=r.choice([bytes.fromhex('023581caae54'),bytes.fromhex('011b19000000'),bytes.fromhex('0180c200000e'),bytes.fromhex('0180c2000002'),
                 b'\xff'*6,b'\xff'*4+rb(r,2),bytes.fromhex('01005e000005'),bytes.fromhex('333300000001'),rb(r,6)])
    f=da+rb(r,6)
    if port in (0,1):
        ft=r.choice([0,0x4000,0x8000,0xc000,0x0100,0x8100,r.getrandbits(16)])
        vl=r.choice([0,1,0x064,0x3ee,0x1000,0xf000,r.getrandbits(16)])
        sg=r.choice([0,0x36,r.getrandbits(16)]); dg=r.choice([0,0x14,r.getrandbits(16)])
        f+=struct.pack('!HHHH',ft,vl,sg,dg)
    for _ in range(r.choice([0,0,0,1,1,2,3])):
        f+=struct.pack('!HH',r.choice([0x8100,0x88a8,0x9100,0x8100]),r.getrandbits(16)&r.choice([0xffff,0xffff,0xf000]))
    et=r.choice([0x0800]*6+[0x86dd]*5+[0x0806,0x8906,0x88f7,0x88f7,0x8808,0x88cc,0x8809,0x8847,0x0026,r.getrandbits(16)])
    f+=struct.pack('!H',et)
    if et==0x0800:
        ihl=r.choice([5]*6+[6,7,15,0,4,r.randrange(16)])
        ver=r.choice([4]*9+[6,r.randrange(16)])
        fl=r.choice([0,0x4000,0x2000,0x2001,0x0001,0x1fff,r.getrandbits(16)])
        proto=r.choice([6,17,17,1,58,0,43,60,2,89,47,50,51,r.getrandbits(8)])
        dip=r.choice([bytes([10,2,2,2]),bytes([224,0,0,5]),bytes([224,0,1,5]),bytes([255,255,255,255]),rb(r,4)])
        h=bytearray(struct.pack('!BBHHHBBH4s4s',ver<<4|ihl,r.getrandbits(8),r.randrange(20,1500),r.getrandbits(16),fl,
                                r.choice([0,1,2,64,255]),proto,0,rb(r,4),dip))
        h+=rb(r,max(0,ihl*4-20))
        if ihl>=5 and r.random()<0.8: h[10:12]=struct.pack('!H',csum(bytes(h[:ihl*4])))
        else: h[10:12]=rb(r,2)
        f+=bytes(h)+l4(r,proto)
    elif et==0x86dd:
        ver=r.choice([6]*9+[4,r.randrange(16)])
        chain=[r.choice([0,43,60,44,51,135]) for _ in range(r.choice([0,0,0,1,1,2,3]))]
        nhs=chain+[r.choice([6,17,58,1,59,0,r.getrandbits(8)])]
        f+=struct.pack('!IHBB16s16s',ver<<28|r.getrandbits(28),r.getrandbits(16),nhs[0],r.choice([0,1,2,64,255]),rb(r,16),rb(r,16))
        for i in range(len(chain)):
            l=r.choice([0,0,1,2,3])
            f+=bytes([nhs[i+1],l])+rb(r,6+8*l)
        f+=l4(r,nhs[-1])
    else:
        f+=rb(r,r.choice([28,46,80,120]))
    if r.random()<0.3: f=f[:r.randrange(14,len(f)+1)]
    return f
eprog,einit=load(); ours,oinit=load_ours()
def work(seed):
    r=random.Random(seed); out=[]
    for i in range(500):
        p=r.choice([40,20,0,0,1,3])
        fr=frame(r,p); st,ifl=einit(p)
        F,fl,_,_=run(eprog,fr,st,ifl,-1)
        G,gl,_,_=run(ours,fr,oinit[KIND[p]],ifl,-1)
        if F!=G or fl!=gl: out.append((p,fr,F,fl,G,gl))
    return out
if __name__=='__main__':
    n=int(sys.argv[1]) if len(sys.argv)>1 else 40
    with mp.Pool() as pool: res=[x for o in pool.map(work,range(int(sys.argv[2]) if len(sys.argv)>2 else 1000,(int(sys.argv[2]) if len(sys.argv)>2 else 1000)+n)) for x in o]
    from chain import justified
    import collections as _c
    why=_c.Counter(justified(fr) or 'UNEXPLAINED' for p,fr,F,fl,G,gl in res)
    print(f'{n*500} frames, {len(res)} differ:', dict(why))
    res=[x for x in res if not justified(x[1])]
    grp=collections.OrderedDict()
    for p,fr,F,fl,G,gl in res:
        k=(p if p in (0,1,3) else 'front',tuple(i for i in range(44) if F[i]!=G[i]),fl&~gl,gl&~fl)
        grp.setdefault(k,[]).append(fr)
    import pickle; pickle.dump(res,open('fuzz_res.pkl','wb'))
    for k,v in sorted(grp.items(),key=lambda x:-len(x[1]))[:30]:
        print(f'{len(v):5d}x port {k[0]} fields {list(k[1])} eos-only {[b for b in range(40) if k[2]>>b&1]} ours-only {[b for b in range(40) if k[3]>>b&1]}  e.g. {v[0].hex()[:120]}')
