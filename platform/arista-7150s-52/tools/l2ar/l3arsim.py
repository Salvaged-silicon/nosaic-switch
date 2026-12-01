#!/usr/bin/env python3
"""An L3AR simulator per datasheet 331496-002 section 5.10, over a register
image (dict addr -> word).

L3AR_KEY_CFG decides which of the key's four 64-bit sets are compared at
all; bits of a disabled set match anything.

Five precedence sets of 32 rules over a 256-bit key (L3AR_CAM_KEYS). In each
set the highest-numbered matching rule wins; the sets apply in order, so a
later set's action overrides an earlier one's. L3AR_ACTION_CFG[set] gates
which of RAM1..RAM5 a set may act through.

SetFlags (RAM1: flags 25..0, RAM2: 51..26) is ACTION_FLAGS & Mask | Value,
measured on the chip (pipeline.md, "L3AR SetFlags, measured"): a mask bit
keeps the flag, a value bit sets it whether or not the mask does. The TCAM
keys of every set see the flags as they entered L3AR, not as earlier sets
left them.

Outputs are resolved by meaning -- each command's value, each mux action's
profile CONTENTS rather than its index -- so two images that number their
profiles differently compare equal when they decide the same.

  run(prog, key) -> {'flags': int, 'MA1_MAC': {...}, 'DMASK_CMD': n, ...}
  directed_input(prog, rnd) -> a key aimed at a random live rule
"""
import sys, random
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import fields as F

W = 256
KEYF = {n: (lo, hi) for n, (lo, hi) in F.FIELDS['L3AR_CAM_KEYS'].items() if not n.startswith('reserved')}
MUX = ['MA1_MAC', 'MA2_MAC', 'VID', 'MA_FID', 'HASH_ROT', 'ALU13_OP', 'ALU46_OP', 'POL1_IDX', 'POL2_IDX',
       'POL3_IDX', 'QOS', 'DGLORT', 'SGLORT', 'CSGLORT', 'W8ABCD', 'W8E', 'W8F', 'W16ABC', 'W16DEF', 'W16GH']
# command actions: (enable field, value field(s), RAM)
CMDS = {'L2L_CMD': ('SetL2LookupCmdProfile', ('L2L_CMD_PROFILE',), 3),
        'TRAP_HEADER': ('SetTrapHeaderCmd', ('TRAP_HEADER_ENABLE', 'TRAP_HEADER_IDX'), 3),
        'HASH': ('SetHashProfile', ('HASH_PROFILE',), 4),
        'ALU13_CMD': ('SetAlu13CmdProfile', ('ALU13_CMD_PROFILE',), 4),
        'ALU46_CMD': ('SetAlu46CmdProfile', ('ALU46_CMD_PROFILE',), 4),
        'DMASK_CMD': ('SetDestMaskCmdProfile', ('DMASK_CMD_PROFILE',), 5)}
MUX_RAM = {'MA1_MAC': 3, 'MA2_MAC': 3, 'VID': 3, 'MA_FID': 3, 'HASH_ROT': 4, 'ALU13_OP': 4, 'ALU46_OP': 4,
           'POL1_IDX': 4, 'POL2_IDX': 4, 'POL3_IDX': 4, 'QOS': 4, 'DGLORT': 5, 'SGLORT': 5, 'CSGLORT': 5,
           'W8ABCD': 5, 'W8E': 5, 'W8F': 5, 'W16ABC': 5, 'W16DEF': 5, 'W16GH': 5}
FULL52 = (1 << 52) - 1


def match(x, key, inv):
    m = (1 << W) - 1
    return (x & ~key & m) == 0 and (~x & ~inv & m) == 0


class Prog:
    def __init__(self, img):
        g = lambda reg, *i: F.decode(reg, F.words(img, reg, *i), skip_zero=False)
        self.slice_cfg = img.get(F.addr('L3AR_SLICE_CFG'), 0)
        # L3AR_KEY_CFG.EnableKeySet[3:0]: which 64-bit key sets the CAMs
        # compare. A disabled set's bits match anything (measured: with 0
        # -- it reads back 1, so set 0 is always on -- rules ignored every
        # condition above bit 63, and ISL_SGLORT reached the actions as 0).
        kc = (img.get(F.addr('L3AR_KEY_CFG'), 0) | 1) & 0xf
        self.key_cfg = kc
        self.compared = sum(((1 << 64) - 1) << (64 * k) for k in range(4) if kc >> k & 1)
        self.action_cfg = [img.get(F.addr('L3AR_ACTION_CFG', s), 0) for s in range(5)]
        self.profiles = {}
        for nm in MUX:
            reg = f'L3AR_{nm}_PROFILE_TABLE'
            n = F.REGS[reg]['ents'][0] if reg in F.REGS else 0
            self.profiles[nm] = [tuple(sorted(F.decode(reg, F.words(img, reg, p)).items())) for p in range(n)]
        self.rules = []
        for s in range(5):
            rs = []
            for r in range(32):
                key = inv = 0
                for k in range(4):
                    d = g('L3AR_CAM', s, r, k)
                    key |= d['Key'] << (64 * k); inv |= d['KeyInvert'] << (64 * k)
                if (key | inv) & ((1 << W) - 1) != (1 << W) - 1:
                    rs.append(None); continue          # a bit with neither: never matches
                r1, r2 = g('L3AR_RAM1', s, r), g('L3AR_RAM2', s, r)
                ram = {3: g('L3AR_RAM3', s, r), 4: g('L3AR_RAM4', s, r), 5: g('L3AR_RAM5', s, r)}
                act = {'mask': r1['Mask_ACTION_FLAGS_LO'] | r2['Mask_ACTION_FLAGS_HI'] << 26,
                       'value': r1['Set_ACTION_FLAGS_LO'] | r2['Set_ACTION_FLAGS_HI'] << 26, 'ram': ram}
                rs.append((key, inv, act))
            self.rules.append(rs)

    def live(self):
        return [(s, r) for s in range(5) for r in range(32) if self.rules[s][r]]


def run(p, key):
    flags_in = (key >> KEYF['ACTION_FLAGS'][0]) & FULL52
    flags = flags_in
    out = {}
    for s in range(5):
        if p.slice_cfg >> (5 + s) & 1:                 # SliceDisable
            continue
        win = None
        for r in range(31, -1, -1):
            ru = p.rules[s][r]
            if ru and match(key, ru[0] | ~p.compared, ru[1] | ~p.compared):
                win = (r, ru[2]); break
        if win is None:
            continue
        r, a = win; en = p.action_cfg[s]
        lo_m, hi_m = (1 << 26) - 1, ((1 << 26) - 1) << 26
        if en & 1:                                     # RAM1: flags 25..0
            flags = (flags & ~lo_m) | (flags & a['mask'] & lo_m) | (a['value'] & lo_m)
        if en >> 1 & 1:                                # RAM2: flags 51..26
            flags = (flags & ~hi_m) | (flags & a['mask'] & hi_m) | (a['value'] & hi_m)
        for nm, (enf, vals, ram) in CMDS.items():
            if en >> (ram - 1) & 1 and a['ram'][ram].get(enf):
                out[nm] = tuple(a['ram'][ram][v] for v in vals)
        for nm in MUX:
            ram = MUX_RAM[nm]
            if en >> (ram - 1) & 1 and a['ram'][ram].get('MuxOutput_' + nm):
                idx = a['ram'][ram][nm + '_PROFILE']
                prof = p.profiles[nm]
                out[nm] = prof[idx] if idx < len(prof) else ('profile', idx)
    out['flags'] = flags
    return out


def directed_input(p, rnd):
    """A key aimed at a random live rule: its care bits as it wants them,
    every other bit random."""
    s, r = rnd.choice(p.live())
    key, inv, _ = p.rules[s][r]
    x = rnd.getrandbits(W)
    care = (key ^ inv) & ((1 << W) - 1); want = key & ~inv
    return (x & ~care) | (want & care)


def diff(a, b):
    """The output channels on which two run() results differ."""
    return sorted(k for k in set(a) | set(b) if a.get(k) != b.get(k))


if __name__ == '__main__':
    import pickle, collections
    p = Prog(dict(pickle.load(open(sys.argv[1], 'rb'))))
    print('live rules per set:', [sum(1 for r in p.rules[s] if r) for s in range(5)],
          'ACTION_CFG', [hex(x) for x in p.action_cfg])
    rnd = random.Random(1); seen = collections.Counter()
    for _ in range(int(sys.argv[2]) if len(sys.argv) > 2 else 2000):
        o = run(p, directed_input(p, rnd))
        seen[tuple(sorted(k for k in o if k != 'flags'))] += 1
    for k, n in seen.most_common(12):
        print(f'{n:5d}', ' '.join(k))
