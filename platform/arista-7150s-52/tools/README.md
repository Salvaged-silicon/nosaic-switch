# FM6000 analysis tools

Offline tools for checking what NOSaic writes into the FM6000 against a
forwarding chip's state. They read their inputs at run time and **embed
nothing**: no capture, table or vendor file is in this repository.

Inputs, both kept outside the tree:

- `FM6000_REGS_H` -- the SDK's register header (`fm6000_api_regs_int.h`), for
  register addresses and field layouts.
- `FM6000_IMAGE` -- a register image, `{word address: value}` pickled, made by
  `mkimage.py` from the locally generated `datapath/fm6000/player*_eos.h`.

```
export FM6000_REGS_H=/path/to/fm6000_api_regs_int.h
python3 mkimage.py /tmp/image.pkl && export FM6000_IMAGE=/tmp/image.pkl
```

## `psim/` -- the parser

`psim.py` simulates the 28-slice parser per datasheet 331496-002 section 5.5.
`PSIM_SEM=sim|ds` picks a reading of `TerminateAllowed` (the datasheet's
wording allows two; a program should agree under both). `load_eos.py` reads the
parser program and initial state out of an image.

```
cc -I../../../../datapath/fm6000 -I../../../../datapath/common -o /tmp/ucode_dump \
   ../../../../datapath/fm6000/ucode_dump.c ../../../../datapath/fm6000/ucode.c
cd psim && /tmp/ucode_dump > ours.txt
python3 diff_ours.py            # the 6,768-frame corpus (corpus2.py), every port kind
python3 fuzz.py 96 1000         # 48,000 generated frames (frame shapes in fuzz.py)
PSIM_SEM=ds python3 fuzz.py 96 1000
```

`chain.justified()` names the differences that are the other program's quirks
rather than ours (hardware.md, "Where it lives, and what ours parses");
`probe.py` runs one frame through both programs with their paths.

## `l2ar/` -- L2 action resolution

- `l2arpol.py IMAGE` -- the policy, rule by rule: its key conditions and what
  it does, with every action resolved through the action and profile tables.
- `l2arsim.py` -- a simulator of datasheet 5.17 (precedence sets, packed
  per-rule action fields, banked DMASK transforms, the flags CAM), comparing
  images by decision rather than by index; `directed_input()` aims a key at a
  rule's conditions. See hardware.md, "L2 action resolution".
- `fields.py` / `regdb.py` -- register map and field layouts from the header.
