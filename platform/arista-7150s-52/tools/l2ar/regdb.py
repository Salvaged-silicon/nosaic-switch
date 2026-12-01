"""The FM6000 register map -- base, entry counts, strides, width -- read from
the SDK's register header at run time (the header is not in this repository)."""
import re

def load(header):
    src = open(header).read()
    consts = {}
    for m in re.finditer(r'#define (FM6000_\w+)\s+(\(?0x[0-9A-Fa-f]+\)?|\d+)\s*$', src, re.M):
        consts[m.group(1)] = int(m.group(2).strip('()'), 0)
    regs = []
    for m in re.finditer(r'#define (FM6000_\w+)\(([^)]*)\)\s+(.*)$', src, re.M):
        name, args, body = m.group(1), [a.strip() for a in m.group(2).split(',')], m.group(3)
        if 'word' in args:
            body = re.sub(r'\bword\b', '0', body)
            args = [a for a in args if a != 'word']
        if not args:
            continue
        def ev(vals, body=body, args=args):
            b = body
            for a, v in zip(args, vals):
                b = re.sub(r'\b%s\b' % a, str(v), b)
            b = re.sub(r'\b(FM6000_\w+)\b', lambda x: str(consts.get(x.group(1), 'X')), b)
            return eval(b)
        try:
            n = len(args)
            base = ev([0] * n)
            strides = [ev([1 if j == i else 0 for j in range(n)]) - base for i in range(n)]
        except Exception:
            continue
        ents = [consts.get(name + '_ENTRIES', 1) if n == 1 else consts.get(name + '_ENTRIES_' + a[-1], 1)
                for a in args]
        regs.append(dict(name=name, base=base, width=consts.get(name + '_WIDTH', 1), args=args,
                         strides=strides, ents=ents))
    for m in re.finditer(r'#define (FM6000_\w+)\s+\(\((0x[0-9A-Fa-f]+)\) \+ \((FM6000_\w+_BASE)\)\)', src):
        regs.append(dict(name=m.group(1), base=int(m.group(2), 16) + consts.get(m.group(3), 0),
                         width=consts.get(m.group(1) + '_WIDTH', 1), args=[], strides=[], ents=[]))
    return regs
