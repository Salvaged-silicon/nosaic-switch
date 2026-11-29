"""FM6000 parser simulator, per datasheet 5.5 (331496-002). A program is
prog[slice][entry] = (key64, inv64, action128). Key: state[63:32], frame word[31:0]."""
import struct
def fld(v,lo,hi): return (v>>lo)&((1<<(hi-lo+1))-1)
def match(word,key,inv):
    # bit matches 1 if key=1, matches 0 if inv=1
    return (word & ~key) == 0 and (~word & ~inv & ((1<<64)-1)) == 0
SEMANTICS='sim'   # 'sim': the current rule's TerminateAllowed excuses an empty
                  # or short window; 'ds': the datasheet's reading -- the
                  # previous rule's TerminateAllowed excuses an empty window,
                  # the current one's (with LegalPadding) a short one
def run(prog, frame, init_state, init_fields, shift_sign=+1, trace=False):
    if SEMANTICS=='ds': return run_ds(prog, frame, init_state, init_fields, shift_sign, trace)
    F=[0]*44
    for i in range(8): F[(i if i<4 else i+4)]=init_fields[i]
    flags=0; state=init_state; wshift=0; csum=0; term=False; path=[]
    n=len(frame)
    for s in range(28):
        off=4*s + shift_sign*wshift
        b=[frame[off+k] if 0<=off+k<n else 0 for k in range(4)]
        valid=max(0,min(4,n-off))
        fd=(b[0]<<24)|(b[1]<<16)|(b[2]<<8)|b[3]
        word=(state<<32)|fd
        hit=0
        for e in range(127,0,-1):
            ent=prog[s][e]
            if ent and match(word,ent[0],ent[1]): hit=e; break
        a=prog[s][hit][2] if prog[s][hit] else 0
        path.append((s,hit))
        if term: continue
        # header length assertion
        pad=fld(a,102,103)
        if 4-pad > valid and not fld(a,104,104):
            # the header ends early: flag it, stop, and take none of this
            # slice's actions
            flags|=1<<38; term=True
            continue
        flags|=fld(a,0,37)
        # fields
        d0=(b[0]<<8)|b[1]; d1=(b[2]<<8)|b[3]
        r0=fld(a,50,51); r1=fld(a,52,53)
        rot=lambda x,r:((x<<(4*r))|(x>>(16-4*r)))&0xffff if r else x
        d0=rot(d0,r0); d1=rot(d1,r1)
        h0=fld(a,38,43); h1=fld(a,44,49); be=[fld(a,54+k,54+k) for k in range(4)]
        # lower precedence first so h0 wins on collision
        if be[2]: F[h1]=(F[h1]&0x00ff)|(d1&0xff00)
        if be[3]: F[h1]=(F[h1]&0xff00)|(d1&0x00ff)
        if be[0]: F[h0]=(F[h0]&0x00ff)|(d0&0xff00)
        if be[1]: F[h0]=(F[h0]&0xff00)|(d0&0x00ff)
        if fld(a,58,58): csum+=(b[0]<<8)|b[1]   # FRAME_DATA, not rotated
        if fld(a,59,59): csum+=(b[2]<<8)|b[3]
        # state
        frot=fld(a,100,101); ns=0
        for N in range(4):
            op=fld(a,60+10*N,61+10*N); val=fld(a,62+10*N,69+10*N)
            cur=(state>>(8*N))&0xff
            M=(N+frot)%4; fb=(fd>>(8*(3-M)))&0xff   # frame_data[M]: M=0 is the first byte
            nv=[(cur+val),val,(fb+val),(fb*2+val)][op]&0xff
            ns|=nv<<(8*N)
        state=ns
        wshift=(wshift+fld(a,106,108))
        if fld(a,105,105): term=True
        if trace: print(f's{s:2d} off{off:3d} fd={fd:08x} hit e{hit:3d} st={state:08x}')
    while csum>>16: csum=(csum&0xffff)+(csum>>16)
    # ChecksumError (37): set by microcode to request the test, cleared if the
    # ones-complement sum of the selected halfwords is 0xFFFF (Table 5-4).
    if flags>>37&1 and csum==0xffff: flags&=~(1<<37)
    return F,flags,csum,path

def run_ds(prog, frame, init_state, init_fields, shift_sign=-1, trace=False):
    F=[0]*44
    for i in range(8): F[(i if i<4 else i+4)]=init_fields[i]
    flags=0; state=init_state; wshift=0; csum=0; term=False; path=[]
    n=len(frame); prev_tallow=0
    for s in range(28):
        off=4*s + shift_sign*wshift
        b=[frame[off+k] if 0<=off+k<n else 0 for k in range(4)]
        valid=max(0,min(4,n-off))
        fd=(b[0]<<24)|(b[1]<<16)|(b[2]<<8)|b[3]
        word=(state<<32)|fd
        hit=0
        for e in range(127,0,-1):
            ent=prog[s][e]
            if ent and match(word,ent[0],ent[1]): hit=e; break
        a=prog[s][hit][2] if prog[s][hit] else 0
        path.append((s,hit))
        if term: continue
        if valid==0:
            if not prev_tallow: flags|=1<<38
            term=True; continue
        if valid<4:
            if not fld(a,104,104) or 4-fld(a,102,103)>valid:
                flags|=1<<38; term=True; continue
        flags|=fld(a,0,37)
        d0=(b[0]<<8)|b[1]; d1=(b[2]<<8)|b[3]
        r0=fld(a,50,51); r1=fld(a,52,53)
        rot=lambda x,r:((x<<(4*r))|(x>>(16-4*r)))&0xffff if r else x
        d0=rot(d0,r0); d1=rot(d1,r1)
        h0=fld(a,38,43); h1=fld(a,44,49); be=[fld(a,54+k,54+k) for k in range(4)]
        if be[2]: F[h1]=(F[h1]&0x00ff)|(d1&0xff00)
        if be[3]: F[h1]=(F[h1]&0xff00)|(d1&0x00ff)
        if be[0]: F[h0]=(F[h0]&0x00ff)|(d0&0xff00)
        if be[1]: F[h0]=(F[h0]&0xff00)|(d0&0x00ff)
        if fld(a,58,58): csum+=(b[0]<<8)|b[1]   # FRAME_DATA, not rotated
        if fld(a,59,59): csum+=(b[2]<<8)|b[3]
        frot=fld(a,100,101); ns=0
        for N in range(4):
            op=fld(a,60+10*N,61+10*N); val=fld(a,62+10*N,69+10*N)
            cur=(state>>(8*N))&0xff
            M=(N+frot)%4; fb=(fd>>(8*(3-M)))&0xff
            nv=[(cur+val),val,(fb+val),(fb*2+val)][op]&0xff
            ns|=nv<<(8*N)
        state=ns
        wshift=(wshift+fld(a,106,108))
        prev_tallow=fld(a,104,104)
        if fld(a,105,105) or valid<4: term=True
    while csum>>16: csum=(csum&0xffff)+(csum>>16)
    if flags>>37&1 and csum==0xffff: flags&=~(1<<37)
    return F,flags,csum,path
