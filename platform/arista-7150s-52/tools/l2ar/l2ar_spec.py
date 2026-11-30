#!/usr/bin/env python3
"""NOSaic's L2AR (datapath/fm6000/l2ar.c), run on spec cases in l2arsim.

usage: l2ar_spec.py OURS.txt          (l2ar_dump with port 20 learning)

Each case is a frame as l3ar.c leaves it -- the class in ACTION_FLAGS[47:44]
-- with what only L2AR sees (the source port's SMASK bit, the mapper's DMAC
class, the source lookup's HPV, MA2_WriteNewEnabled), and what the design
(pipeline.md, "NOSaic's L3AR and L2AR") says L2AR must do."""
import sys, random
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import l2arsim as L

SWITCH, ROUTE, RECEIVE, EXCEPTION, CONTROL, DROP, CPU_DIRECTED, CPU_SWITCHED = range(8)
D = dict(router_alt=1, stp=2, slow=3, lldp=4, reserved=5, garp=6, pause=8, gmrp=9, gvrp=10, isis=11,
         isis_dec=12, ip4mc=13, pvst=14, router=15)
LEARN_PORT, OTHER_PORT = 20, 40
K = {n: lo for n, (lo, hi) in L.KEYF.items()}


def key(cls, port=OTHER_PORT, dmac=0, hpv=0, write_new_ok=0, extra_flags=(), write_back_ok=0, ma2_tag=0):
    flags = cls << 44 | write_new_ok << 53 | write_back_ok << 52
    for f in extra_flags:
        flags |= 1 << f
    k = (1 << port) << K['SMASK'] | flags << K['ACTION_FLAGS'] | dmac << K['L2_DMAC_ID3'] | hpv << K['MA2_HPV'] \
        | ma2_tag << K['MA2_TAG']
    return k


def dmt(o):
    """None, 'drop' or 'cpu' -- what the applied DMT transforms do to the mask."""
    if not o['dmt']:
        return None
    d = dict(o['dmt'][-1])
    m = d.get('ACTION_DMASK', 0)
    if d.get('CmdA') == 1 and m == 0: return 'drop'
    if d.get('CmdA') == 1 and m == 1: return 'cpu'
    return f'other {d}'


CASES = [
    ('class DROP', key(DROP), 'drop', False),
    ('RECEIVE', key(RECEIVE), 'cpu', False),
    ('IP_EXCEPTION', key(EXCEPTION), 'cpu', False),
    ('IP_CONTROL', key(CONTROL), 'cpu', False),
    ('LLDP', key(SWITCH, dmac=D['lldp']), 'cpu', False),
    ('LACP', key(SWITCH, dmac=D['slow']), 'cpu', False),
    ('IS-IS', key(SWITCH, dmac=D['isis']), 'cpu', False),
    ('STP BPDU', key(SWITCH, dmac=D['stp']), 'drop', False),
    ('PAUSE', key(SWITCH, dmac=D['pause']), 'drop', False),
    ('GVRP', key(SWITCH, dmac=D['gvrp']), 'drop', False),
    ('PVST+', key(SWITCH, dmac=D['pvst']), 'drop', False),
    ('reserved 01:80:c2', key(SWITCH, dmac=D['reserved']), 'drop', False),
    ('unicast to the router MAC', key(SWITCH, dmac=D['router']), 'cpu', False),
    ('IPv4 multicast MAC: flooded', key(SWITCH, dmac=D['ip4mc']), None, False),
    ('plain switched', key(SWITCH), None, False),
    ('routed', key(ROUTE, dmac=D['router']), None, False),
    ('routed, longer than the egress MTU (ALU4_Overflow): to the CPU', key(ROUTE, dmac=D['router'], extra_flags=(60,)), 'cpu', False),
    ('from the CPU, directed', key(CPU_DIRECTED, port=0), None, False),
    ('from the CPU, switched', key(CPU_SWITCHED, port=0), None, False),
    ('learns: switch port, miss, allowed', key(SWITCH, LEARN_PORT, write_new_ok=1), None, True),
    ('no learning: port not admitted', key(SWITCH, OTHER_PORT, write_new_ok=1), None, False),
    ('no learning: source known (hit)', key(SWITCH, LEARN_PORT, hpv=0b1000, write_new_ok=1), None, False),
    ('no learning: write not allowed', key(SWITCH, LEARN_PORT, write_new_ok=0), None, False),
    ('no learning: routed', key(ROUTE, LEARN_PORT, write_new_ok=1), None, False),
    ('learns and floods: broadcast', key(SWITCH, LEARN_PORT, write_new_ok=1, extra_flags=(12,)), None, True),
]
# (name, key, destination, refreshes): a learned source the sweeper marked
# unseen (MA2_TAG bit 0 clear) is written back seen -- once per sweep
REFRESH = [
    ('refresh: learned, unseen', key(SWITCH, LEARN_PORT, hpv=0b0100, write_back_ok=1), None, True),
    ('no refresh: already seen', key(SWITCH, LEARN_PORT, hpv=0b0100, write_back_ok=1, ma2_tag=1), None, False),
    ('no refresh: static (prec 3)', key(SWITCH, LEARN_PORT, hpv=0b1000, write_back_ok=1), None, False),
    ('no refresh: write-back not allowed', key(SWITCH, LEARN_PORT, hpv=0b0100), None, False),
    ('no refresh: port not admitted', key(SWITCH, OTHER_PORT, hpv=0b0100, write_back_ok=1), None, False),
    ('no refresh: routed', key(ROUTE, LEARN_PORT, hpv=0b0100, write_back_ok=1), None, False),
]


def main():
    img = {}
    for l in open(sys.argv[1]):
        a, v = l.split(); img[int(a, 16)] = int(v, 16)
    p = L.Prog(img)
    bad = 0
    for name, k, want_dmt, learns in CASES + [(n, k, d, False) for n, k, d, _ in REFRESH]:
        refreshes = next((r for n, _, _, r in REFRESH if n == name), False)
        o = L.run(p, k, (1 << 76) - 1); errs = []
        if dmt(o) != want_dmt: errs.append(f'destination {dmt(o)} want {want_dmt}')
        f = o['flags']
        if bool(f >> 42 & 1) != learns: errs.append(f'MA_WriteNew {f >> 42 & 1} want {int(learns)}')
        if (learns or refreshes) and 'MAWB' not in o: errs.append('no write-back profile')
        if bool(f >> 41 & 1) != refreshes: errs.append(f'MA_WriteBack {f >> 41 & 1} want {int(refreshes)}')
        if f >> 24 & 0x3ff or f >> 36 & 0x1f or f >> 43 & 1:   # 41, 42: MA_WriteBack, MA_WriteNew, checked above
            errs.append(f'FORWARD/TAIL flags left: {f >> 24 & 0xfffff:#x}')
        w = dict(o.get('W16CDEF', ()))
        if (w.get('Select_MOD_DATA_W16D'), w.get('Select_MOD_DATA_W16E'), w.get('Select_MOD_DATA_W16F')) != (1, 1, 1):
            errs.append(f'MOD_DATA W16D/E/F not from ACTION_DATA: {w}')
        print(('ok  ' if not errs else 'FAIL') + f' {name}' + ('' if not errs else ': ' + '; '.join(errs)))
        bad += bool(errs)
    print(f'l2ar: {len(CASES) + len(REFRESH) - bad}/{len(CASES) + len(REFRESH)} cases as designed')
    rnd = random.Random(11); inv = 0
    for _ in range(20000):
        k = rnd.getrandbits(384) & ~((1 << 76) - 1) | (1 << rnd.randrange(76)) << K['SMASK']
        o = L.run(p, k, rnd.getrandbits(76)); f = o['flags']
        fin = k >> K['ACTION_FLAGS'] & ((1 << 76) - 1); port = (k >> K['SMASK'] & ((1 << 76) - 1)).bit_length() - 1
        hpv = k >> K['MA2_HPV'] & 15
        learnable = (fin >> 44 & 15) == SWITCH and fin >> 53 & 1 and not hpv >> 1 & 7 and port == LEARN_PORT
        refreshable = ((fin >> 44 & 15) == SWITCH and fin >> 52 & 1 and hpv >> 2 & 3 == 1
                       and not k >> K['MA2_TAG'] & 1 and port == LEARN_PORT)
        if f >> 24 & 0x3ff or f >> 36 & 0x1f or f >> 43 & 1 or bool(f >> 42 & 1) != bool(learnable) \
                or bool(f >> 41 & 1) != bool(refreshable):
            inv += 1
            if inv <= 3: print(f'  invariant broken: in {fin:#x} out {f:#x} port {port}')
    print(f'l2ar: invariants over 20000 random keys: {"ok" if not inv else f"{inv} broken"}')
    sys.exit(1 if bad or inv else 0)


if __name__ == '__main__':
    main()
