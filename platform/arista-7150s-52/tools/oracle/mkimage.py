#!/usr/bin/env python3
"""Build a register image -- {word address: value} -- from the captured
bring-up tables (datapath/fm6000/player*_eos.h, generated locally and never
committed), by applying their writes in boot order.

usage: mkimage.py OUT.pkl [DIR]   (DIR defaults to datapath/fm6000)

The result is the chip's configured state as the capture leaves it, but for
one word: MGMT 0x1c04c, which the boot writes differently on purpose."""
import os, pickle, re, sys
here = os.path.dirname(os.path.abspath(__file__))
d = sys.argv[2] if len(sys.argv) > 2 else os.path.join(here, '../../../../datapath/fm6000')
img = {}
for f in ('player_eos.h', 'player2_eos.h', 'player3_eos.h'):
    for op, a, v in re.findall(r'\{\s*(\d+),\s*(0x[0-9a-fA-F]+),\s*(0x[0-9a-fA-F]+)\s*\}',
                               open(os.path.join(d, f)).read()):
        if op == '0':
            img[int(a, 16)] = int(v, 16)
pickle.dump(img, open(sys.argv[1], 'wb'))
print(len(img), 'words')
