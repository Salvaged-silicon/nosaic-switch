#!/usr/bin/env python3
"""Measure the MOD_FLAGS each kind of traffic reaches egress modify with.

For each flag bit k, one probe rule of ours in command slice 0 -- matching
frames to front ports with MOD_FLAGS bit k set -- inserts a single marker
byte. A traffic class whose egress frame changes has bit k set. The classes
are sent from the AS5610 (routed transit v4/v6, or VLAN flooding) or from the
7150S itself (a ping: CPU-originated), and observed on the AS5610's swp6.

usage: modflags.py routed|vlan          (vlan sets VLAN 100 up and down)"""
import sys, time
import modexp as M
import pipeline_suite as P

def classes(mode):
    if mode == 'routed':
        f4 = P.eth(P.RMAC, P.PMAC2, '0800', P.ip4(P.PEER2, P.PEER1, 17, P.udp(40000, 40001), 0x5401))
        f6 = P.eth(P.RMAC, P.PMAC2, '86dd', P.ip6('2001:470:882d:1032::2', P.PEER1_V6, 17, P.udp(40000, 40001), 0x54002))
        return [('v4-transit', 'swp7', f4, '54 01'), ('v6-transit', 'swp7', f6, '05 40 02'), ('cpu-ping', None, None, '45 4e 4f')]
    dm = '02cc%08x' % (int(time.time() * 1000) & 0xffffffff)
    if mode == 'trunk-in':
        # tagged 100 into et2 (a trunk), out et1 (access): the AS5610 strips
        # one tag on transmit, so send two
        f = P.eth(dm, '02bbbbbb0014', '8100', bytes.fromhex('0064') + bytes.fromhex('81000064') + bytes.fromhex('0800')
                  + P.ip4('10.200.0.1', '10.200.0.2', 17, P.udp(1, 2), 0x5403))
        return [('tagged-in', 'swp7', f, '54 03')]
    f = P.eth(dm, '02bbbbbb0013', '0800', P.ip4('10.200.0.1', '10.200.0.2', 17, P.udp(1, 2), 0x5402))
    return [('l2-flood', 'swp7', f, '54 02')]

def observe(cs):
    import threading
    res = {}
    def sniff():
        res['out'] = M.sh(M.AS, '/tmp/sniff swp6 40 7')
    t = threading.Thread(target=sniff); t.start(); time.sleep(1.5)
    send = ' ; '.join(f'/tmp/sendraw {i} 2 {f.hex()} >/dev/null' for _, i, f, _ in cs if i)
    if send:
        M.sh(M.AS, send)
    if any(i is None for _, i, _, _ in cs):
        M.sh(M.SW, 'ping -c 2 -s 24 -p 45 -W 1 10.101.101.25 >/dev/null')     # payload 45 45 ..
    t.join(); out = res.get('out', '')
    got = {}
    for name, _, _, sig in cs:
        for l in out.splitlines():
            if l.startswith('RX') and sig in l:
                got[name] = l.split(':', 1)[1].strip(); break
    return got

def main():
    mode = sys.argv[1]
    if mode == 'vlan':
        M.sh(M.SW, 'nosaic vlan add 100; nosaic switchport et1 access 100; nosaic switchport et2 access 100'); time.sleep(4)
    if mode == 'trunk-in':
        M.sh(M.SW, 'nosaic vlan add 100; nosaic switchport et1 access 100; nosaic switchport et2 trunk 100'); time.sleep(4)
    if mode == 'trunk-out':
        M.sh(M.SW, 'nosaic vlan add 100; nosaic switchport et1 trunk 100; nosaic switchport et2 access 100'); time.sleep(4)
    cs = classes(mode)
    if mode == 'routed':
        # the ping's payload is 0x45 repeated: match "45 45 45" past the IP header
        cs[2] = ('cpu-ping', None, None, '45 45 45 45')
    base = observe(cs)
    print('baseline', {k: v[:60] for k, v in base.items()})
    s, e = 0, M.ENTRY
    touched = [M.MOD_CAM(s, e) + k for k in range(4)] + [M.MOD_CMD(s, e)] + \
              [M.MOD_CAM(17, e) + k for k in range(4)] + [M.MOD_VAL(0, e), M.MOD_VAL(0, e) + 1]
    saved = dict(zip(touched, M.read(touched)))
    f0 = M.fatal(); result = {c[0]: [] for c in cs}
    for k in range(24):
        key = M.key_words([(0, 1, 0), (1, 1, 0), (2, 1, 0), (12, 10, 0x130), (24 + k, 1, 1)])
        pairs = [(M.MOD_CMD(s, e), 0x40 | 7 << 8 | 1 << 14),               # INSERT 1
                 (M.MOD_VAL(0, e), 0xee000000), (M.MOD_VAL(0, e) + 1, 1 << 29)]
        pairs += [(M.MOD_CAM(s, e) + j, key[j]) for j in range(4)] + [(M.MOD_CAM(17, e) + j, key[j]) for j in range(4)]
        M.write(pairs)
        got = observe(cs)
        M.write([(a, saved[a]) for a in touched if a < 0x159000] + [(a, saved[a]) for a in touched if a >= 0x159000])
        for name, *_ in cs:
            b, g = base.get(name), got.get(name)
            v = '?' if b is None or g is None else ('1' if g[:47] != b[:47] else '0')   # the first 16 bytes: where the marker lands
            result[name].append(v)
        print(f'bit {k:2d}:', {n: r[-1] for n, r in result.items()}, flush=True)
    print(f'FATAL {f0:#x} -> {M.fatal():#x}')
    for n, r in result.items():
        print(f'{n:12s} MOD_FLAGS[23:0] = ' + ''.join(reversed(r)))
    if mode in ('vlan', 'trunk-in', 'trunk-out'):
        M.sh(M.SW, 'nosaic switchport et1 none; nosaic switchport et2 none; nosaic vlan del 100')

if __name__ == '__main__':
    main()
