#!/usr/bin/env python3
"""Compare two egress modify programs frame for frame.

usage: moddiff.py IMAGE.pkl OURS.txt
  IMAGE.pkl  a register image holding the other program (oracle/mkimage.py)
  OURS.txt   ours, as datapath/fm6000 mod_dump prints it

Every realistic key -- the MOD_FLAGS combinations L2 action resolution
produces for the traffic NOSaic handles (the board's pipeline.md, "MOD,
measured"), against front ports and both CPU ports, with and without VLAN
tagging on egress; and every PAUSE and class-based PAUSE frame -- is run
through both programs on random frames and random data channels, and the
transmitted bytes compared."""
import sys, pickle, random, itertools
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import modsim as M

def keys():
    B = lambda *b: sum(1 << x for x in b)
    # a tag in and removed, in and kept; routed, and the MAC flags without
    # 14 (they come without it towards the CPU -- install384 rewrote those
    # and lost et2's traffic to the CPU)
    tags = [0, B(4, 23), B(23)]
    ips = [0, B(8), B(8, 9)]
    for f64, tag, ip, routed, v1t, v2t, (dstp, txp) in itertools.product(
            [0, B(3)], tags, ips, [0, B(14, 16, 17), B(16), B(17), B(16, 17), B(14)], [0, 1], [0, 1],
            [(0x130, 0), (0x002, 2), (0x132, 2)]):
        traps = [0, B(5), B(18), B(20), B(5, 18), B(5, 20), B(18, 20), B(5, 18, 20)] if dstp != 0x130 else [0]
        for t in traps:
            fl = f64 | tag | ip | routed | t
            yield ('normal', (txp << 10) | (dstp << 12) | (v1t << 22) | (v2t << 23) | (fl << 24))
    for tag in range(4):
        for cbp in range(256):
            yield ('pause', 1 | (0x130 << 12) | (tag << 24) | (cbp << 26))

def main():
    theirs = M.load(dict(pickle.load(open(sys.argv[1], 'rb'))))
    img = {}
    for l in open(sys.argv[2]):
        a, v = l.split(); img[int(a, 16)] = int(v, 16)
    ours = M.load(img)
    rnd = random.Random(1); bad = {}; n = 0
    for kind, key in keys():
        for _ in range(3):
            w8 = [rnd.getrandbits(8) for _ in range(8)]; w16 = [rnd.getrandbits(16) for _ in range(16)]
            frame = bytes(64) if kind == 'pause' else bytes(rnd.getrandbits(8) for _ in range(96))
            a = M.run(theirs, key, w8, w16, frame); b = M.run(ours, key, w8, w16, frame); n += 1
            if a != b:
                bad.setdefault(key, (kind, a.hex(), b.hex()))
    print(f'{n} frames over {n // 3} keys: {len(bad)} keys differ')
    for key, (kind, a, b) in list(bad.items())[:12]:
        c1, _ = M.program(theirs, key); c2, _ = M.program(ours, key)
        print(f'  {kind} key {key:012x} flags {key >> 24:06x}')
        print('    theirs', ' ; '.join(M.mnemonic(c) for c in c1), '->', a[:72])
        print('    ours  ', ' ; '.join(M.mnemonic(c) for c in c2), '->', b[:72])

if __name__ == '__main__':
    main()
