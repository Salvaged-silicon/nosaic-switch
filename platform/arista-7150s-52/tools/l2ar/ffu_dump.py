#!/usr/bin/env python3
"""List what an FFU register image does, slice by slice (FM6000 datasheet
331496-002 sections 5.7.3-5.7.7): which scenarios each CAM slice is valid
for and how it builds its key, then every live rule with its decoded action.

usage: ffu_dump.py IMAGE [SLICE...]
  IMAGE: 'addr value' lines (hex), or a .pkl dict {addr: value}

The datasheet section mapping ByteMux numbers to header fields is not in our
extraction, so key bytes are shown as their mux numbers: compare rules by
the bytes they select, not by field name. A CAM bit with neither Key nor
KeyInvert set never matches; with both it is a don't-care.

Actions (FFU_SLICE_ACTION*): Route=1 -> W24 is a next-hop {base, range,
type}; otherwise Command picks a channel for Data (FFU_SLICE_ACTION_MISC),
TagCmd/TagData a 12-bit TAG, Precedence 0 = no effect."""
import sys, pickle
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import fields as F

KEYW = 38        # bits per slice key (36 data + 2 case bits)
# FFU_SLICE_ACTION_MISC.Command: the datasheet's action encodings (5.7.8);
# shown by number with the channel each one names where known.
CMD = {0: 'W8A', 1: 'W8B', 2: 'W8C', 3: 'W16A', 4: 'W16B', 5: 'W24-switch', 6: 'cmd6', 7: 'cmd7'}


def load(path):
    if path.endswith('.pkl'):
        return pickle.load(open(path, 'rb'))
    img = {}
    for l in open(path):
        p = l.split()
        if len(p) >= 2 and p[1] != '--------':
            img[int(p[0], 16)] = int(p[1], 16)
    return img


def cond(key, inv, width):
    """'1', '0', 'x' (don't care) or '!' (never) per bit, MSB first."""
    s = ''
    for b in range(width - 1, -1, -1):
        k, i = key >> b & 1, inv >> b & 1
        s += 'x' if k and i else '1' if k else '0' if i else '!'
    return s


def slice_dump(img, s):
    g = lambda reg, *i: F.decode(reg, F.words(img, reg, *i))
    mv = g('FFU_SLICE_MASTER_VALID', s)
    out = [f'slice {s}: LookupValid {mv.get("LookupValid", 0)} ActionValid {mv.get("ActionValid", 0)}']
    if not mv.get('LookupValid') and not mv.get('ActionValid'):
        return out
    for sc in range(32):
        c = g('FFU_SLICE_SCENARIO_CAM', s, sc)
        if not c.get('Key') and not c.get('KeyInvert'):
            continue
        cfg = g('FFU_SLICE_SCENARIO_CFG', s, sc)
        if not (cfg.get('ValidLow') or cfg.get('ValidHigh')):
            continue
        mux = [cfg.get(f'ByteMux_{i}', 0) for i in range(4)]
        out.append(f'  scenario {sc:2d}: key {cond(c["Key"], c["KeyInvert"], 32)}  bytes {mux} top4 {cfg.get("Top4Mux", 0)}'
                   f' case {cfg.get("Case", 0)} start{"C" if cfg.get("StartCompare") else "-"}{"S" if cfg.get("StartSet") else "-"}'
                   f' len {cfg.get("ActionLength", 0)} valid {"L" if cfg.get("ValidLow") else "-"}{"H" if cfg.get("ValidHigh") else "-"}')
    for r in range(1024):
        c = g('FFU_SLICE_CAM', s, r)
        k, i = c.get('Key', 0), c.get('KeyInvert', 0)
        m = (1 << KEYW) - 1
        if (k | i) & m != m:
            continue                                  # a never-bit: dead rule
        if k & i & m == m:
            care = 'any'
        else:
            care = cond(k, i, KEYW)
        a = g('FFU_SLICE_ACTION', s, r)
        if a.get('Route'):
            ar = g('FFU_SLICE_ACTION_ROUTE', s, r)
            act = f'route nh {ar["NextHopBaseIndex"]}+{ar["NextHopRange"]} type {ar["NextHopEntryType"]}'
        else:
            am = g('FFU_SLICE_ACTION_MISC', s, r)
            act = f'{CMD.get(am["Command"], am["Command"])} data {am["Data"]:#07x} switch {am["Switch"]}'
        if a.get('TagCmd'):
            act += f' tagcmd {a["TagCmd"]} tag {a["TagData"]:#05x}'
        act += f' prec {a.get("Precedence", 0)}'
        out.append(f'  rule {r:4d}: {care}  -> {act}')
    return out


def main():
    img = load(sys.argv[1])
    sl = [int(x) for x in sys.argv[2:]] or range(24)
    for s in sl:
        print('\n'.join(slice_dump(img, s)))


if __name__ == '__main__':
    main()
