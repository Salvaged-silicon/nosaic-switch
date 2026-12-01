from psim import run; from load_eos import load
exec(open('diff_ours.py').read().split("kind=")[0])
KIND={40:0,20:0,41:0,0:1,1:2,3:3}
eprog,einit=load(); ours,oinit=load_ours()
def fl(x): return [b for b in range(40) if x>>b&1]
def fs(F): return ' '.join(f'{i}:{F[i]:04x}' for i in range(44) if F[i])
def probe(p,fr,label='',show_ours=True,path=False):
    st,ifl=einit(p)
    F,f,_,pe=run(eprog,fr,st,ifl,-1)
    G,g,_,po=run(ours,fr,oinit[KIND[p]],ifl,-1)
    same='==' if (F,f)==(G,g) else '!='
    print(f'{same} {label:14s} eos {fl(f)} {fs(F)}')
    if show_ours and same=='!=': print(f'   {"":14s} our {fl(g)} {fs(G)}')
    if path: print('   eos path',[e for s,e in pe][:16]); print('   our path',[e for s,e in po][:16])
    return F,f
DA=bytes.fromhex('023581caae54'); SA=bytes.fromhex('02aabbccddee')
def h(x): return bytes.fromhex(x.replace(' ',''))
