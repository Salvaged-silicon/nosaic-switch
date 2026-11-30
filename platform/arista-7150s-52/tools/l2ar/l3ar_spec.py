#!/usr/bin/env python3
"""NOSaic's L3AR (datapath/fm6000/l3ar.c), run on spec cases in l3arsim.

usage: l3ar_spec.py OURS.txt        (as l3ar_dump prints it)

Each case is a frame as our own conventions present it at L3AR -- parser
flags (ucode.c FL_*), mapper classes (mapper.c), FIB results (routed.c:
FFU_Route, next-hop tag 0 forward / 4 receive), SRC_PORT_ID4 bit 0 for a
routed port -- and what the design (pipeline.md, "NOSaic's L3AR and L2AR")
says L3AR must decide for it."""
import sys
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import l3arsim as L

# flags at L3AR input
ISL, IP, IPV6, DGLORT, MCAST, BCAST, MCIP, HEADFRAG, TCP_CTL, TTL_LOW, PRIO = 3, 8, 9, 10, 11, 12, 13, 14, 16, 17, 20
ARP, CSUM, ROUTER_DMAC, FFU_ROUTE = 26, 37, 42, 46
DIP_LINK_MCAST = 3
# classes
SWITCH, ROUTE, RECEIVE, EXCEPTION, CONTROL, DROP, CPU_DIRECTED, CPU_SWITCHED = range(8)
L2L_SWITCH, L2L_NONE = 0, 1
DMASK_FULL, DMASK_DEST = 2, 5
CPU, FLOOD, ALL = 0xff15, 0xfffe, 0xffff
PASS = 'pass'


def key(flags=(), routed_port=False, nh_tag=0, dip3=0):
    k = 0
    for f in flags:
        k |= 1 << (L.KEYF['ACTION_FLAGS'][0] + f)
    if routed_port:
        k |= 1 << L.KEYF['SRC_PORT_ID4'][0]
    k |= nh_tag << L.KEYF['NEXTHOP_TAG'][0]
    k |= dip3 << L.KEYF['L3_DIP_ID3'][0]
    return k


def prof(o, name):
    return dict(o.get(name, ()))


R = lambda *f: (ROUTER_DMAC, FFU_ROUTE) + f
CASES = [
    # name, key, class, reason, dglort, l2l, dmask, flags that must be set, flags that must be clear
    ('v4 routed transit', key(R(IP, HEADFRAG), True, 0), ROUTE, 0, FLOOD, L2L_NONE, DMASK_FULL, (14, 16, 17), ()),
    ('v6 routed transit', key(R(IP, IPV6), True, 0), ROUTE, 0, FLOOD, L2L_NONE, DMASK_FULL, (14, 16, 17, 9), ()),
    ('routed from a VLAN (SVI)', key(R(IP), False, 0), ROUTE, 0, FLOOD, L2L_NONE, DMASK_FULL, (14, 16, 17), ()),
    ('v4 TTL 1', key(R(IP, TTL_LOW), True, 0), EXCEPTION, 1, CPU, L2L_NONE, DMASK_DEST, (), (14, 16, 17)),
    ('for the switch', key(R(IP), True, 4), RECEIVE, 0, CPU, L2L_NONE, DMASK_DEST, (), (14, 16, 17)),
    ('OSPF 224.0.0.5, routed port', key((IP, MCIP, MCAST), True, dip3=DIP_LINK_MCAST), CONTROL, 3, CPU, L2L_NONE, DMASK_DEST, (), ()),
    ('224.0.0.5 on a switch port', key((IP, MCIP, MCAST), False, dip3=DIP_LINK_MCAST), SWITCH, 0, ALL, L2L_SWITCH, DMASK_FULL, (), ()),
    # every group: L3_DIP_ID3 cannot pick out 224.0.0.0/24 (l3ar.c, set 2)
    ('239.1.1.1, routed port', key((IP, MCIP, MCAST), True), CONTROL, 3, CPU, L2L_NONE, DMASK_DEST, (), ()),
    ('IPv6 ND multicast, routed port', key((IP, IPV6, MCIP, MCAST), True), CONTROL, 3, CPU, L2L_NONE, DMASK_DEST, (), ()),
    ('bad IPv4 checksum', key((IP, CSUM), False), DROP, 2, None, L2L_NONE, None, (), ()),
    ('foreign unicast DMAC, routed port', key((IP,), True), DROP, 0, None, L2L_NONE, None, (), ()),
    ('broadcast ARP, routed port', key((BCAST, ARP), True), SWITCH, 0, ALL, L2L_SWITCH, DMASK_FULL, (26,), ()),
    ('switched IP, parser 14/16/20 set', key((IP, HEADFRAG, TCP_CTL, PRIO, MCAST), False), SWITCH, 0, ALL, L2L_SWITCH, DMASK_FULL, (8, 11), (14, 16, 17, 20)),
    ('from the CPU, directed', key((ISL, DGLORT, IP), False), CPU_DIRECTED, 0, PASS, L2L_NONE, DMASK_FULL, (3,), ()),
    ('from the CPU, OSPF to 224.0.0.5', key((ISL, DGLORT, IP, MCIP, MCAST), True, dip3=DIP_LINK_MCAST), CPU_DIRECTED, 0, PASS, L2L_NONE, DMASK_FULL, (3,), ()),
    ('from the CPU, through the pipeline', key((ISL, IP), False), CPU_SWITCHED, 0, ALL, L2L_SWITCH, DMASK_FULL, (3,), ()),
]


def main():
    img = {}
    for l in open(sys.argv[1]):
        a, v = l.split(); img[int(a, 16)] = int(v, 16)
    p = L.Prog(img)
    bad = 0
    # the simulator compares the whole key; the chip only the key sets that
    # L3AR_KEY_CFG enables -- with fewer than four, nothing below holds
    if img.get(0x11001) != 0xf:
        print(f'FAIL L3AR_KEY_CFG {img.get(0x11001, 0):#x}: key sets 1-3 off, the cases below are not what the chip does')
        bad += 1
    for name, k, cls, why, dg, l2l, dmask, on, off in CASES:
        o = L.run(p, k); f = o['flags']; errs = []
        if (f >> 44) & 15 != cls: errs.append(f'class {(f >> 44) & 15} want {cls}')
        if (f >> 48) & 15 != why: errs.append(f'reason {(f >> 48) & 15} want {why}')
        d = prof(o, 'DGLORT')
        if dg == PASS:
            if d.get('Mask_DGLORT') != 0xffff or d.get('Select_DGLORT', 0) != 0:
                errs.append(f'DGLORT {d} want the tag\'s own')
        elif dg is not None and (d.get('Select_DGLORT', 0), d.get('Mask_DGLORT', 0), d.get('Value_DGLORT', 0)) != (0, 0, dg):
            errs.append(f'DGLORT {d} want constant {dg:#x}')
        if o.get('L2L_CMD', (None,))[0] != l2l: errs.append(f"L2L {o.get('L2L_CMD')} want {l2l}")
        if dmask is not None and o.get('DMASK_CMD', (None,))[0] != dmask: errs.append(f"DMASK {o.get('DMASK_CMD')} want {dmask}")
        for b in on:
            if not f >> b & 1: errs.append(f'flag {b} clear')
        for b in off:
            if f >> b & 1: errs.append(f'flag {b} set')
        if f >> 29 & 0x1f or f >> 36 & 0xff: errs.append(f'FORWARD/TAIL bits set: {f >> 24 & 0xfffff:#x}')
        if cls == ROUTE:
            # the egress MTU check (l3ar.c): ALU 4, L3 length against a constant
            alu = prof(o, 'ALU46_OP')
            if o.get('ALU46_CMD') != (1,) or alu.get('Select_ALU4_X') != 1 or alu.get('Select_ALU4_Y') != 15:
                errs.append(f"no MTU check: cmd {o.get('ALU46_CMD')} operands {alu}")
            if prof(o, 'VID').get('Select_EVID1') != 3: errs.append(f"EVID1 not from the next hop: {prof(o, 'VID')}")  # Select 3 = NEXTHOP_DATA.W12A, measured (l3ar.c)
            w = prof(o, 'W16DEF')
            if (w.get('Select_ACTION_DATA_W16D'), w.get('Select_ACTION_DATA_W16E'), w.get('Select_ACTION_DATA_W16F')) != (1, 1, 1):
                errs.append(f'MOD DMAC not from the next hop: {w}')
        print(('ok  ' if not errs else 'FAIL') + f' {name}' + ('' if not errs else ': ' + '; '.join(errs)))
        bad += bool(errs)
    # a front port's source GLORT comes from FFU W16A (W16A_TOP = 2); a
    # frame from the CPU keeps its tag's
    for name, k, want in (('front port: SGLORT muxed after set 0', key((IP,)), (0, 0xffff)),
                          ('from the CPU: the tag\'s SGLORT', key((ISL, DGLORT)) | 2 << L.KEYF['FFU_DATA_W16A_TOP'][0], (0, 0xffff))):
        g = prof(L.run(p, k), 'SGLORT'); got = (g.get('Select_SGLORT', 0), g.get('Mask_SGLORT', 0))
        print(('ok  ' if got == want else 'FAIL') + f' {name}' + ('' if got == want else f': {g}'))
        bad += got != want
    print(f'l3ar: {len(CASES) - bad}/{len(CASES)} cases as designed')
    # invariants over random keys: whatever arrives, the fixed-function
    # ranges leave clear, MOD's routing edits come only with ROUTE, and
    # nothing from the CPU is sent back to it
    import random
    rnd = random.Random(7); inv = 0
    for _ in range(20000):
        k = rnd.getrandbits(L.W); f = L.run(p, k)['flags']; fin = (k >> L.KEYF['ACTION_FLAGS'][0])
        cls = (f >> 44) & 15
        if f >> 29 & 0x1f or f >> 36 & 0xff or cls > 7 \
           or (cls != ROUTE and f & (1 << 14 | 1 << 16 | 1 << 17)) \
           or (fin >> ISL & 1 and cls not in (CPU_DIRECTED, CPU_SWITCHED)):
            inv += 1
            if inv <= 3: print(f'  invariant broken: class {cls} flags {f:#x} in {fin & ((1 << 52) - 1):#x}')
    print(f'l3ar: invariants over 20000 random keys: {"ok" if not inv else f"{inv} broken"}')
    bad += bool(inv)
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
