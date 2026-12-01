import struct
RMAC=bytes.fromhex('444ca8315dab'); PEER=bytes.fromhex('023581caae54')
def cksum(b):
    s=sum(struct.unpack('!%dH'%(len(b)//2),b))
    while s>>16: s=(s&0xffff)+(s>>16)
    return (~s)&0xffff
def ipv4(src,dst,proto,payload,ttl=64,tos=0,frag=0x4000,opts=b''):
    ihl=5+len(opts)//4
    h=struct.pack('!BBHHHBBH4s4s',0x40|ihl,tos,ihl*4+len(payload),0x1234,frag,ttl,proto,0,bytes(src),bytes(dst))+opts
    h=h[:10]+struct.pack('!H',cksum(h))+h[12:]
    return h+payload
def ipv6(src,dst,nh,payload,hl=64,tc=0,flow=0):
    return struct.pack('!IHBB',(6<<28)|(tc<<20)|flow,len(payload),nh,hl)+bytes(src)+bytes(dst)+payload
def udp(sp,dp,n=8): return struct.pack('!HHHH',sp,dp,8+n,0)+b'\0'*n
def tcp(sp,dp): return struct.pack('!HHIIBBHHH',sp,dp,1,0,0x50,0x10,1000,0,0)
def eth(dmac,smac,et,payload,tags=()):
    b=dmac+smac
    for tpid,vid in tags: b+=struct.pack('!HH',tpid,vid)
    f=b+struct.pack('!H',et)+payload
    return f+b'\0'*max(0,60-len(f))+b'\0\0\0\0'
S4=[10,101,101,33]; D4=[10,101,101,25]
S6=list(bytes.fromhex('20010470882d1032a1a2a3a4a5a6a7a8')); D6=list(bytes.fromhex('20010470882d1111b1b2b3b4b5b6b7b8'))
def corpus():
    c={}
    for tname,tags in [('untagged',()),('q100',((0x8100,100),)),('qinq',((0x88a8,200),(0x8100,100)))]:
        for dname,dmac in [('rmac',RMAC),('peer',PEER),('bcast',b'\xff'*6),('mcast4',bytes.fromhex('01005e000005')),('mcast6',bytes.fromhex('333300000005')),('bpdu',bytes.fromhex('0180c2000000'))]:
            c[f'{tname}/{dname}/udp4']=eth(dmac,PEER,0x0800,ipv4(S4,D4,17,udp(1000,2000)),tags)
            c[f'{tname}/{dname}/tcp4']=eth(dmac,PEER,0x0800,ipv4(S4,D4,6,tcp(1000,179)),tags)
            c[f'{tname}/{dname}/icmp4']=eth(dmac,PEER,0x0800,ipv4(S4,D4,1,b'\x08\0\0\0\0\0\0\0'),tags)
            c[f'{tname}/{dname}/udp6']=eth(dmac,PEER,0x86dd,ipv6(S6,D6,17,udp(1000,2000)),tags)
            c[f'{tname}/{dname}/tcp6']=eth(dmac,PEER,0x86dd,ipv6(S6,D6,6,tcp(1000,179)),tags)
            c[f'{tname}/{dname}/arp']=eth(dmac,PEER,0x0806,bytes.fromhex('0001080006040001')+PEER+bytes(S4)+b'\0'*6+bytes(D4),tags)
            c[f'{tname}/{dname}/other']=eth(dmac,PEER,0x88b5,b'x'*46,tags)
        c[f'{tname}/rmac/ttl1']=eth(RMAC,PEER,0x0800,ipv4(S4,D4,17,udp(1,2),ttl=1),tags)
    return c
