#!/usr/bin/env python3
"""An egress-modify simulator (datasheet 5.21, with the command encoding
measured on the chip -- hardware.md, "Egress modify"). A program is read from
a register image; run() turns a key, the data channels and a frame into the
egress frame. Used to compare two programs edit for edit.

  usage: modsim.py IMAGE          print the distinct edit programs the
                                  image's MOD selects, one per key pattern
"""
import sys, pickle, random
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import fields as F

KEYW = 48

def mnemonic(b):
    """The serial-modify command byte, as measured on the chip (2026-11-29,
    tools/lab/modexp.py): bits 7:6 class, bit 5 accumulate-for-checksum."""
    f = '+ck' if b & 0x20 else ''
    if b >> 6 == 0: return f'SKIP {(b & 31) + 1}{f}'
    if b >> 6 == 1: return f"{'DELETE' if b & 16 else 'INSERT'} {(b & 15) + 1}{f}"
    if b >> 6 == 2: return f'MASKED {b & 15:04b}{f}' if b & 16 else f'REPLACE {(b & 15) + 1}{f}'
    if b & 16: return 'CHECKSUM'
    return ['DEC', 'DEC_INSERT', 'DEC_REPLACE', 'DEC?'][b >> 2 & 3] + f

def load(img):
    """prog = {'cam': [[(key, inv) or None]*32]*32, 'cmd': [[(valid, byte)]*32]*20,
    'val': [[[(type, sel, const)]*4]*32]*15}"""
    cam = [[None] * 32 for _ in range(32)]
    for s in range(32):
        for e in range(32):
            d = F.decode('MOD_CAM', F.words(img, 'MOD_CAM', s, e))
            k, i = d['Key'], d['KeyInvert']
            if (k | i) & ((1 << KEYW) - 1) == (1 << KEYW) - 1:
                cam[s][e] = (k, i)
    cmd = [[None] * 32 for _ in range(20)]
    for r in range(20):
        for e in range(32):
            d = F.decode('MOD_COMMAND_RAM', F.words(img, 'MOD_COMMAND_RAM', r, e))
            cmd[r][e] = (d['Valid'], d['Command'])
    val = [[None] * 32 for _ in range(15)]
    for r in range(15):
        for e in range(32):
            d = F.decode('MOD_VALUE_RAM', F.words(img, 'MOD_VALUE_RAM', r, e))
            val[r][e] = [(d[L + '_Type'], d[L + '_DataSelect'], d[L + '_Constant']) for L in ('ValA', 'ValB', 'ValC', 'ValD')]
    return dict(cam=cam, cmd=cmd, val=val)

def hit(prog, s, key):
    for e in range(31, -1, -1):
        c = prog['cam'][s][e]
        if c and (key & ~c[0]) & ((1 << KEYW) - 1) == 0 and (~key & ~c[1]) & ((1 << KEYW) - 1) == 0:
            return e
    return None

def program(prog, key):
    """The command list and the value-byte specs the key selects."""
    cmds = []
    for s in range(16):
        e = hit(prog, s, key)
        if e is not None and prog['cmd'][s][e][0]:
            cmds.append(prog['cmd'][s][e][1])
    e = hit(prog, 16, key)
    if e is not None:
        cmds += [prog['cmd'][16 + j][e][1] for j in range(4) if prog['cmd'][16 + j][e][0]]
    vals = []
    for v in range(14):
        e = hit(prog, 17 + v, key)
        if e is not None:
            vals += [b + (pos,) for pos, b in enumerate(prog['val'][v][e]) if b[0]]
    return cmds, vals

def value_bytes(vals, w8, w16):
    """Resolve value specs with data channels w8[0..7], w16[0..15]. Byte
    position within its slice (A..D) picks the 16-bit half (5-96)."""
    out = []
    for t, sel, c, pos in vals:
        # within a slice, bytes A and C take the high byte of a 16-bit
        # source, B and D the low (Table 5-96)
        if sel < 8: d = w8[sel]
        else: d = (w16[sel - 16] >> (8 if pos % 2 == 0 else 0)) & 0xff
        P, Q, X, Y = d >> 4, d & 15, c >> 4, c & 15
        out.append({1: c, 2: d, 3: Q << 4 | P, 4: X << 4 | Q, 5: X << 4 | P, 6: P << 4 | Y, 7: Q << 4 | Y}[t])
    return out

def serial(cmds, vals, frame):
    """Apply the commands to the frame (datasheet 5.21.5)."""
    i = 0; out = bytearray(); v = iter(vals); acc_in = acc_out = 0
    def take(): return next(v, 0)
    def acc(lst, start, data):
        s = 0
        for k, b in enumerate(data): s += b << 8 if (start + k) % 2 == 0 else b
        return s
    for c in cmds[:20]:
        f = c & 0x20; cls = c >> 6
        if cls == 0:
            n = (c & 31) + 1
            if f: acc_in += acc(None, i, frame[i:i + n]); acc_out += acc(None, len(out), frame[i:i + n])
            out += frame[i:i + n]; i += n
        elif cls == 1:
            n = (c & 15) + 1
            if c & 16:
                if f: acc_in += acc(None, i, frame[i:i + n])
                i += n
            else:
                d = bytes(take() for _ in range(n))
                if f: acc_out += acc(None, len(out), d)
                out += d
        elif cls == 2:
            if c & 16:
                m = c & 15; L = frame[i] if i < len(frame) else 0; val = take(); r = 0
                for b in range(8): r |= ((val if m >> (b // 2) & 1 else L) >> b & 1) << b
                if f: acc_in += acc(None, i, [L]); acc_out += acc(None, len(out), [r])
                out.append(r); i += 1
            else:
                n = (c & 15) + 1; d = bytes(take() for _ in range(n))
                if f: acc_in += acc(None, i, frame[i:i + n]); acc_out += acc(None, len(out), d)
                out += d; i += n
        else:
            if c & 16:                                   # CHECKSUM
                ck = (frame[i] << 8 | frame[i + 1]) if i + 1 < len(frame) else 0
                delta = take() << 8 | take()
                s = ck + acc_in + (~acc_out & 0xffffffff) + (~delta & 0xffff)
                # ones-complement: fold, keep 16 bits (a model, not a proof)
                while s >> 16: s = (s & 0xffff) + (s >> 16)
                out += bytes([s >> 8 & 0xff, s & 0xff]); i += 2; acc_in = acc_out = 0
            else:
                sub = c >> 2 & 3
                if sub == 0:
                    L = frame[i] if i < len(frame) else 0; r = (L - 1) & 0xff
                    if f: acc_in += acc(None, i, [L]); acc_out += acc(None, len(out), [r])
                    out.append(r); i += 1
                elif sub == 1:
                    r = (take() - 1) & 0xff
                    if f: acc_out += acc(None, len(out), [r])
                    out.append(r)
                else:
                    L = frame[i] if i < len(frame) else 0; r = (take() - 1) & 0xff
                    if f: acc_in += acc(None, i, [L]); acc_out += acc(None, len(out), [r])
                    out.append(r); i += 1
    out += frame[i:]
    return bytes(out)

def run(prog, key, w8, w16, frame):
    cmds, vals = program(prog, key)
    return serial(cmds, value_bytes(vals, w8, w16), frame)

def directed_key(prog, rnd):
    live = [(s, e) for s in range(32) for e in range(32) if prog['cam'][s][e]]
    s, e = rnd.choice(live); k, i = prog['cam'][s][e]
    care = (k ^ i) & ((1 << KEYW) - 1); want = k & ~i
    return (rnd.getrandbits(KEYW) & ~care) | (want & care)

if __name__ == '__main__':
    import collections
    img = dict(pickle.load(open(sys.argv[1], 'rb')))
    prog = load(img); rnd = random.Random(1); seen = collections.OrderedDict()
    for _ in range(20000):
        key = directed_key(prog, rnd)
        cmds, vals = program(prog, key)
        sig = (tuple(cmds), tuple(vals))
        seen.setdefault(sig, []).append(key)
    for (cmds, vals), keys in sorted(seen.items(), key=lambda x: -len(x[1])):
        print(f'{len(keys):5d} keys e.g. {keys[0]:012x}: ' + ' ; '.join(mnemonic(c) for c in cmds) or '(no edit)')
        print('        values: ' + ' '.join(('c%02x' % c) if t == 1 else f't{t}s{s}' + ('/%02x' % c if t > 3 else '') for t, s, c, _ in vals))
