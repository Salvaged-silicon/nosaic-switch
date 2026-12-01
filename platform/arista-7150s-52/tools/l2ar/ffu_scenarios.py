#!/usr/bin/env python3
"""What the FFU's scenario stage selects, by meaning (datasheet 331496-002
5.6.8 and Table 5-12): the 16 SCENARIO_FLAGS the mapper picks out of
ACTION_FLAGS, MAPPER_FFU_INIT, and for chosen CAM slices and every BST slice
the scenarios that match -- their keys split into the Table 5-12 fields --
with the configuration each one selects.

usage: ffu_scenarios.py IMAGE [CAM-SLICE...]     (default: 12 13 14 15)
  IMAGE: 'addr value' lines (hex), or a .pkl dict {addr: value}

Scenario key, Table 5-12: [15:0] SCENARIO_FLAGS, [23:16] SRC_PORT_ID3,
[27:24] L2_DMAC_ID1, [29:28] VID1_TAG, [31:30] VID2_TAG."""
import sys
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import fields as F
import ffu_dump

# not indexed registers, which fields.REGS does not list: by address
SFLAGS_CFG = 0x123e00      # MAPPER_SCENARIO_FLAGS_CFG, 4 words
FFU_INIT = 0x123e04        # MAPPER_FFU_INIT
FIELDS = [('flags', 0, 16), ('src_port_id3', 16, 8), ('dmac_id1', 24, 4), ('vid1_tag', 28, 2), ('vid2_tag', 30, 2)]


def sflags(img):
    """SCENARIO_FLAGS bit i <- ACTION_FLAGS bit sel[i]."""
    ws = [img.get(SFLAGS_CFG + k, 0) for k in range(4)]
    d = F.decode('MAPPER_SCENARIO_FLAGS_CFG', ws)
    return [d.get(f'Flag{i}_MuxSelect', 0) for i in range(16)]


def skey(key, inv, sel):
    """A scenario CAM entry as conditions on the Table 5-12 fields; None if
    it can never match (a bit with neither Key nor KeyInvert)."""
    if (key | inv) & 0xffffffff != 0xffffffff:
        return None
    care = (key ^ inv) & 0xffffffff
    out = []
    for name, lo, w in FIELDS:
        m = care >> lo & ((1 << w) - 1)
        if not m:
            continue
        v = key >> lo & m
        if name == 'flags':
            out += [f'F{sel[b]}={v >> b & 1}' for b in range(16) if m >> b & 1]
        else:
            out.append(f'{name}={v:#x}/{m:#x}')
    return ' '.join(out) or 'any'


def main():
    img = ffu_dump.load(sys.argv[1])
    cams = [int(x) for x in sys.argv[2:]] or [12, 13, 14, 15]
    g = lambda reg, *i: F.decode(reg, F.words(img, reg, *i))
    sel = sflags(img)
    print('SCENARIO_FLAGS bit -> ACTION_FLAGS bit:', ' '.join(f'{i}:{s}' for i, s in enumerate(sel)))
    print('MAPPER_FFU_INIT:', {k: v for k, v in F.decode('MAPPER_FFU_INIT', [img.get(FFU_INIT, 0)]).items() if v})
    for s in cams:
        mv = g('FFU_SLICE_MASTER_VALID', s)
        print(f'CAM slice {s}: LookupValid {mv.get("LookupValid", 0)} ActionValid {mv.get("ActionValid", 0)}')
        for sc in range(32):
            c = g('FFU_SLICE_SCENARIO_CAM', s, sc)
            k = skey(c.get('Key', 0), c.get('KeyInvert', 0), sel)
            if k is None:
                continue
            cfg = g('FFU_SLICE_SCENARIO_CFG', s, sc)
            print(f'  scenario {sc:2d} [{k}] -> case {cfg.get("Case", 0)} bytes {[cfg.get(f"ByteMux_{i}", 0) for i in range(4)]}'
                  f' top4 {cfg.get("Top4Mux", 0)} start{"C" if cfg.get("StartCompare") else "-"}{"S" if cfg.get("StartSet") else "-"}'
                  f' len {cfg.get("ActionLength", 0)} valid {"L" if cfg.get("ValidLow") else "-"}{"H" if cfg.get("ValidHigh") else "-"}')
    for b in range(4):
        mv = g('FFU_BST_MASTER_VALID', b)
        print(f'BST slice {b}: {mv}')
        for sc in range(32):
            c = g('FFU_BST_SCENARIO_CAM', b, sc)
            k = skey(c.get('Key', 0), c.get('KeyInvert', 0), sel)
            if k is None:
                continue
            c1, c2 = g('FFU_BST_SCENARIO_CFG1', b, sc), g('FFU_BST_SCENARIO_CFG2', b, sc)
            rk = sum(c2.get(f'RootKeyValid_{i}', 0) << i for i in range(16))
            print(f'  scenario {sc:2d} [{k}] -> bytes {[c1.get(f"ByteMux_{i}", 0) for i in range(4)]} top4 {c1.get("Top4Mux", 0)}'
                  f' rootkeys {rk:#06x} {dict((n, v) for n, v in c2.items() if v and not n.startswith("RootKeyValid"))}')


if __name__ == '__main__':
    main()
