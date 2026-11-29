#!/usr/bin/env python3
"""Measure what a MOD command byte does, on the chip.

The capture's egress modify program leaves an untagged frame flooded within a
VLAN unchanged, so one extra rule of our own -- a command-slice entry and a
value-slice entry, both matching every non-mirror, non-pause frame to a front
port (DST_PORT_TAG 0x130) -- makes its command the only edit to that frame.
The frame comes out on the AS5610, whose sniffer shows its first 128 bytes.

usage: modexp.py [--slice N] CMD[,CMD2...] [VALUES-HEX]
  e.g. modexp.py 0x43 aabbccdd     one command, four constant value bytes
       modexp.py 0x0b,0x43 aabbccdd

Needs VLAN 100 with et1 and et2 as access ports (--setup / --teardown) and
restores every entry it touched. Reads FATAL_COUNT before and after."""
import subprocess, sys, time

SW, AS = 'root@10.10.33.2', 'root@10.10.35.2'
SSH = ['ssh', '-o', 'ConnectTimeout=8', '-o', 'BatchMode=yes', '-o', 'StrictHostKeyChecking=no',
       '-o', 'UserKnownHostsFile=/dev/null', '-o', 'LogLevel=ERROR']
MOD_CAM = lambda s, e: 0x158000 + 128 * s + 4 * e
MOD_CMD = lambda s, e: 0x159000 + 32 * s + e
MOD_VAL = lambda s, e: 0x159400 + 64 * s + 2 * e
ENTRY = 30                    # unused in every slice this touches

def sh(host, cmd, timeout=120):
    return subprocess.run(SSH + [host, cmd], capture_output=True, text=True, timeout=timeout).stdout

def key_words(cares):
    """cares: list of (lo, width, value). Returns MOD_CAM's 4 words."""
    key = inv = (1 << 48) - 1
    for lo, w, v in cares:
        for i in range(w):
            b = v >> i & 1
            key = key & ~(1 << (lo + i)) | (b << (lo + i))
            inv = inv & ~(1 << (lo + i)) | ((b ^ 1) << (lo + i))
    return [inv & 0xffffffff, inv >> 32, key & 0xffffffff, key >> 32]

FRONT = key_words([(0, 1, 0), (1, 1, 0), (2, 1, 0), (12, 10, 0x130)])
NEVER = [0, 0, 0, 0]

def read(addrs):
    out = sh(SW, ' ; '.join(f'fm6000-probe --lbus --read {a:#x} | tail -1' for a in addrs))
    return [int(l.split()[1], 16) for l in out.splitlines() if l.strip().startswith('0x')]

def write(pairs):
    sh(SW, ' ; '.join(f'fm6000-probe --lbus --wr {a:#x} {v:#x} >/dev/null' for a, v in pairs))

def fatal():
    return read([0x8])[0]

import os, pipeline_suite as _ps
DMAC = '02cc%08x' % (int(time.time() * 1000) & 0xffffffff)   # never learned: always flooded
FRAME = (_ps.eth(DMAC, '02bbbbbb0012', '88b5', bytes(range(0x30, 0x70))).hex()
         if os.environ.get('MODEXP_L2') else None) or _ps.eth(DMAC, '02bbbbbb0012', '0800',
                _ps.ip4('192.168.0.10', '192.168.0.11', 17, _ps.udp(1, 2, bytes(range(0x30, 0x44))), 0x5301)).hex()

def observe():
    """Send the frame from swp7 (-> et2, flooded out et1) and return what
    swp6 received, as a hex string, or None."""
    out = sh(AS, f'(/tmp/sniff swp6 5 6 > /tmp/me.txt &) ; sleep 1; /tmp/sendraw swp7 2 {FRAME} >/dev/null; sleep 4; cat /tmp/me.txt')
    for l in out.splitlines():
        if l.startswith('RX') and ('30 31 32 33' in l or '53 01' in l or '40 41 42 43' in l):
            return ''.join(l.split(':', 1)[1].split())
    return None

def main():
    a = sys.argv[1:]
    if a and a[0] == '--setup':
        sh(SW, 'nosaic vlan add 100; nosaic switchport et1 access 100; nosaic switchport et2 access 100'); return
    if a and a[0] == '--teardown':
        sh(SW, 'nosaic switchport et1 none; nosaic switchport et2 none; nosaic vlan del 100'); return
    sl = 0
    if a and a[0] == '--slice':
        sl = int(a[1]); a = a[2:]
    cmds = [int(c, 0) for c in a[0].split(',')]
    vals = bytes.fromhex(a[1]) if len(a) > 1 else b''
    cam_slices = list(range(sl, sl + len(cmds)))
    nval = (len(vals) + 3) // 4
    touched = [MOD_CAM(s, ENTRY) + k for s in cam_slices for k in range(4)] + [MOD_CMD(s, ENTRY) for s in cam_slices] \
        + [MOD_CAM(17 + v, ENTRY) + k for v in range(nval) for k in range(4)] + [MOD_VAL(v, ENTRY) + k for v in range(nval) for k in range(2)]
    saved = dict(zip(touched, read(touched)))
    f0 = fatal()
    base = observe()
    pairs = []
    for s, c in zip(cam_slices, cmds):
        pairs += [(MOD_CMD(s, ENTRY), c | 7 << 8 | 1 << 14)]
        pairs += [(MOD_CAM(s, ENTRY) + k, FRONT[k]) for k in range(4)]
    for v in range(nval):
        chunk = vals[4 * v:4 * v + 4]
        w0 = w1 = 0
        for j, byte in enumerate(chunk):            # A, B, C, D
            w0 |= byte << (24 - 8 * j)
            w1 |= 1 << (29 - 8 * j)                 # type 1: constant
        pairs += [(MOD_VAL(v, ENTRY), w0), (MOD_VAL(v, ENTRY) + 1, w1)]
        pairs += [(MOD_CAM(17 + v, ENTRY) + k, FRONT[k]) for k in range(4)]
    write(pairs)
    got = observe()
    # restore: the CAM first (so the entry stops matching), then the RAM
    write([(x, saved[x]) for x in touched if MOD_CAM(0, 0) <= x < 0x159000] + [(x, saved[x]) for x in touched if x >= 0x159000])
    f1 = fatal()
    print('cmds', [hex(c) for c in cmds], 'values', vals.hex(), f'FATAL {f0:#x}->{f1:#x}')
    print(' before', base)
    print(' after ', got)

if __name__ == '__main__':
    main()
