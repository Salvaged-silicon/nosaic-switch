#!/usr/bin/env python3
"""Decode every entry of the named registers in an image into fields.
usage: dumpregs.py IMAGE.pkl REG [REG...]   (REG without the FM6000_ prefix;
a trailing * matches a prefix)"""
import sys, pickle, itertools
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import fields as F
img = dict(pickle.load(open(sys.argv[1], 'rb')))
names = []
for pat in sys.argv[2:]:
    names += sorted(n for n in F.REGS if (n.startswith(pat[:-1]) if pat.endswith('*') else n == pat))
for reg in names:
    r = F.REGS[reg]
    idxs = itertools.product(*[range(e) for e in r['ents']]) if r['ents'] else [()]
    shown = 0
    for idx in idxs:
        a = F.addr(reg, *idx)
        if not any(a + k in img for k in range(r['width'])):
            continue
        d = {k: v for k, v in F.decode(reg, F.words(img, reg, *idx)).items() if v}
        if not shown:
            print(f'== {reg} @ {r["base"]:#x}')
        print('  ', list(idx), ' '.join(f'{k}={v:#x}' for k, v in d.items()) or '0')
        shown += 1
