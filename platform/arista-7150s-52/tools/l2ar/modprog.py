#!/usr/bin/env python3
"""The egress modify program (datasheet 5.21), entry by entry: each CAM slice's
key conditions (Table 5-94) and the command or value bytes it enables.
Reads an image, embeds nothing. usage: modprog.py IMAGE"""
import sys, pickle
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import fields as F
img = dict(pickle.load(open(sys.argv[1], 'rb')))
KEY = [('PAUSE', 0, 0), ('MIR_RX', 1, 1), ('MIR_TX', 2, 2), ('MIR_NUM', 3, 4), ('MAP_PRI', 5, 5), ('TRUNC', 6, 6),
       ('L2_TAG', 7, 7), ('VID_EQ', 8, 8), ('MC_TAG', 9, 9), ('TXP_TAG', 10, 11), ('DSTP_TAG', 12, 21),
       ('V1T', 22, 22), ('V2T', 23, 23), ('MOD_FLAGS', 24, 47)]
def mnemonic(b):
    """The serial-modify command byte, as measured on the chip (2026-11-29,
    tools/lab/modexp.py): bits 7:6 class, bit 5 accumulate-for-checksum."""
    f = '+ck' if b & 0x20 else ''
    if b >> 6 == 0: return f'SKIP {(b & 31) + 1}{f}'
    if b >> 6 == 1: return f"{'DELETE' if b & 16 else 'INSERT'} {(b & 15) + 1}{f}"
    if b >> 6 == 2: return f'MASKED {b & 15:04b}{f}' if b & 16 else f'REPLACE {(b & 15) + 1}{f}'
    if b & 16: return 'CHECKSUM'
    return ['DEC', 'DEC_INSERT', 'DEC_REPLACE', 'DEC?'][b >> 2 & 3] + f
def c(k, i, lo, hi):
    return ''.join({(1, 1): '*', (1, 0): '1', (0, 1): '0', (0, 0): 'X'}[(k >> b & 1, i >> b & 1)] for b in range(hi, lo - 1, -1))
for s in range(32):
    kind = f'command {s}' if s < 16 else 'commands 16-19' if s == 16 else f'value {s - 17}' if s < 31 else 'stats value'
    print(f'=== cam slice {s} ({kind})')
    for e in range(32):
        a = F.addr('MOD_CAM', s, e)
        if not any(a + j in img for j in range(4)): continue
        d = F.decode('MOD_CAM', F.words(img, 'MOD_CAM', s, e)); k, i = d['Key'], d['KeyInvert']
        if 'X' in c(k, i, 0, 47): continue
        conds = ' '.join(f'{n}={c(k, i, lo, hi)}' for n, lo, hi in KEY if set(c(k, i, lo, hi)) != {'*'})
        if s <= 16:
            rams = [F.decode('MOD_COMMAND_RAM', F.words(img, 'MOD_COMMAND_RAM', s if s < 16 else 16 + j, e))
                    for j in range(1 if s < 16 else 4)]
            out = ' | '.join(f"{mnemonic(r['Command'])}" if r['Valid'] else '-' for r in rams)
        else:
            v = F.decode('MOD_VALUE_RAM', F.words(img, 'MOD_VALUE_RAM', s - 17, e))
            out = ' '.join(f"{L}:{'-' if not v[L + '_Type'] else 't%d/s%d/c%02x' % (v[L + '_Type'], v[L + '_DataSelect'], v[L + '_Constant'])}"
                           for L in ('ValA', 'ValB', 'ValC', 'ValD'))
        print(f'  e{e:2d} IF {conds or "(always)"}  ->  {out}')
