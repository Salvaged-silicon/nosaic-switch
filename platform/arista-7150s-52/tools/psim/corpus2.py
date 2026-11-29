"""A broad frame corpus for differential testing of parser programs."""
import struct, itertools, random
from frames import *
def build(seed=1):
    random.seed(seed); c={}
    dm={'rmac':RMAC,'peer':PEER,'bcast':b'\xff'*6,'m4':bytes.fromhex('01005e000005'),'m6':bytes.fromhex('333300000005'),'bpdu':bytes.fromhex('0180c2000000'),'lacp':bytes.fromhex('0180c2000002'),'ptp':bytes.fromhex('011b19000000')}
    tg={'u':(),'q':((0x8100,0x2064),),'s':((0x88a8,200),),'sq':((0x88a8,200),(0x8100,100)),'qq':((0x8100,300),(0x8100,400))}
    l3={}
    l3['udp4']=(0x0800,ipv4(S4,D4,17,udp(1000,2000)))
    l3['tcp4']=(0x0800,ipv4(S4,D4,6,tcp(1000,179)))
    l3['icmp4']=(0x0800,ipv4(S4,D4,1,b'\x08\0\xf7\xff\0\0\0\0'))
    l3['ospf4']=(0x0800,ipv4(S4,[224,0,0,5],89,b'\x02\x01'+b'\0'*42,ttl=1))
    l3['ttl1']=(0x0800,ipv4(S4,D4,17,udp(1,2),ttl=1))
    l3['ttl0']=(0x0800,ipv4(S4,D4,17,udp(1,2),ttl=0))
    l3['frag']=(0x0800,ipv4(S4,D4,17,udp(1,2),frag=0x2000))
    l3['frag2']=(0x0800,ipv4(S4,D4,17,b'\0'*16,frag=0x0010))
    l3['opts']=(0x0800,ipv4(S4,D4,17,udp(1,2),opts=b'\x94\x04\0\0'))
    l3['badck']=(0x0800,ipv4(S4,D4,17,udp(1,2))[:10]+b'\xde\xad'+ipv4(S4,D4,17,udp(1,2))[12:])
    l3['tos']=(0x0800,ipv4(S4,D4,17,udp(1,2),tos=0xb8))
    l3['udp6']=(0x86dd,ipv6(S6,D6,17,udp(1000,2000)))
    l3['tcp6']=(0x86dd,ipv6(S6,D6,6,tcp(1000,179)))
    l3['icmp6']=(0x86dd,ipv6(S6,D6,58,b'\x87\0\0\0'+b'\0'*20))
    l3['hbh6']=(0x86dd,ipv6(S6,D6,0,b'\x11\0\x05\x02\0\0\x01\x00'+udp(1,2)))
    l3['hl1']=(0x86dd,ipv6(S6,D6,17,udp(1,2),hl=1))
    l3['tc6']=(0x86dd,ipv6(S6,D6,17,udp(1,2),tc=0xb8,flow=0x12345))
    l3['v4in6']=(0x86dd,ipv6(S6,[0]*10+[0xff,0xff]+D4,17,udp(1,2)))
    l3['arp']=(0x0806,bytes.fromhex('0001080006040001')+PEER+bytes(S4)+b'\0'*6+bytes(D4))
    l3['other']=(0x88b5,b'x'*46)
    l3['pause']=(0x8808,b'\x00\x01\x12\x34'+b'\0'*42)
    l3['pfc']=(0x8808,b'\x01\x01\x00\x0f'+b'\x00\x10'*8+b'\0'*26)
    l3['lldp']=(0x88cc,b'\x02\x07'+b'\0'*44)
    l3['slow']=(0x8809,b'\x01\x01'+b'\0'*44)
    l3['ptp']=(0x88f7,b'\0'*44)
    l3['mpls']=(0x8847,b'\x00\x01\x01\x40'+ipv4(S4,D4,17,udp(1,2)))
    l3['fcoe']=(0x8906,b'\0'*46)
    l3['llc']=(0x0026,b'\x42\x42\x03'+b'\0'*43)
    for (dn,d),(tn,t),(ln,(et,p)) in itertools.product(dm.items(),tg.items(),l3.items()):
        c[f'{dn}/{tn}/{ln}']=eth(d,PEER,et,p,t)
    # runts and truncations
    base=eth(RMAC,PEER,0x0800,ipv4(S4,D4,6,tcp(1,2)))
    for n in (14,18,22,30,34,38,42,50):
        c[f'trunc{n}']=base[:n]
    return c
