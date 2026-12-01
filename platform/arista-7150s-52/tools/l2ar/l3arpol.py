#!/usr/bin/env python3
"""L3AR policy (datasheet 5.10), rule by rule: key conditions and actions,
profiles resolved. Reads an image, embeds nothing. usage: l3arpol.py IMAGE"""
import sys, pickle
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import fields as F
img = dict(pickle.load(open(sys.argv[1], 'rb')))
KEYS = sorted(((n, lo, hi) for n, (lo, hi) in F.FIELDS['L3AR_CAM_KEYS'].items() if not n.startswith('reserved')),
              key=lambda x: x[1])
W = 256
def cond(key, inv, lo, hi):
    return ''.join({(1, 1): '*', (1, 0): '1', (0, 1): '0', (0, 0): 'X'}[(key >> b & 1, inv >> b & 1)]
                   for b in range(hi, lo - 1, -1))
def flagcond(c):
    return '{' + ','.join(f'{len(c)-1-i}={ch}' for i, ch in enumerate(c) if ch in '01') + '}'
PROF = {'MA1_MAC': 'L3AR_MA1_MAC_PROFILE_TABLE', 'MA2_MAC': 'L3AR_MA2_MAC_PROFILE_TABLE', 'VID': 'L3AR_VID_PROFILE_TABLE',
        'MA_FID': 'L3AR_MA_FID_PROFILE_TABLE', 'HASH_ROT': 'L3AR_HASH_ROT_PROFILE_TABLE', 'ALU13_OP': 'L3AR_ALU13_OP_PROFILE_TABLE',
        'ALU46_OP': 'L3AR_ALU46_OP_PROFILE_TABLE', 'POL1_IDX': 'L3AR_POL1_IDX_PROFILE_TABLE', 'POL2_IDX': 'L3AR_POL2_IDX_PROFILE_TABLE',
        'POL3_IDX': 'L3AR_POL3_IDX_PROFILE_TABLE', 'QOS': 'L3AR_QOS_PROFILE_TABLE', 'DGLORT': 'L3AR_DGLORT_PROFILE_TABLE',
        'SGLORT': 'L3AR_SGLORT_PROFILE_TABLE', 'CSGLORT': 'L3AR_CSGLORT_PROFILE_TABLE', 'W8ABCD': 'L3AR_W8ABCD_PROFILE_TABLE',
        'W8E': 'L3AR_W8E_PROFILE_TABLE', 'W8F': 'L3AR_W8F_PROFILE_TABLE', 'W16ABC': 'L3AR_W16ABC_PROFILE_TABLE',
        'W16DEF': 'L3AR_W16DEF_PROFILE_TABLE', 'W16GH': 'L3AR_W16GH_PROFILE_TABLE'}
print('L3AR_SLICE_CFG', hex(img.get(F.addr('L3AR_SLICE_CFG'), 0)), 'KEY_CFG', hex(img.get(F.addr('L3AR_KEY_CFG'), 0)),
      'ACTION_CFG', [hex(img.get(F.addr('L3AR_ACTION_CFG', s), 0)) for s in range(5)])
for s in range(5):
    print(f'=== slice {s}')
    for r in range(32):
        key = inv = 0
        for k in range(4):
            d = F.decode('L3AR_CAM', F.words(img, 'L3AR_CAM', s, r, k))
            key |= d['Key'] << (64 * k); inv |= d['KeyInvert'] << (64 * k)
        c = cond(key, inv, 0, W - 1)
        if 'X' in c and not any(F.addr('L3AR_CAM', s, r, 0) + j in img for j in range(4)): continue
        if 'X' in c: continue
        parts = []
        for n, lo, hi in KEYS:
            x = cond(key, inv, lo, hi)
            if set(x) == {'*'}: continue
            parts.append(f'{n}' + (flagcond(x) if n == 'ACTION_FLAGS' else '=' + x))
        acts = []
        r1 = F.decode('L3AR_RAM1', F.words(img, 'L3AR_RAM1', s, r)); r2 = F.decode('L3AR_RAM2', F.words(img, 'L3AR_RAM2', s, r))
        m = r1['Mask_ACTION_FLAGS_LO'] | r2['Mask_ACTION_FLAGS_HI'] << 26; v = r1['Set_ACTION_FLAGS_LO'] | r2['Set_ACTION_FLAGS_HI'] << 26
        # SetFlags is ACTION_FLAGS & Mask | Value (datasheet 5.10.5): a mask
        # bit KEEPS the flag; a clear one makes it the value bit. Measured
        # 2026-11-30 -- a value bit outside the mask acts (pipeline.md).
        full = (1 << 52) - 1
        if (m | v) & full != full or v:
            acts.append('flags{' + ','.join(f'{b}:={v>>b&1}' for b in range(52) if not m >> b & 1 or v >> b & 1) + '}')
        ram = {}
        for k in (3, 4, 5):
            ram.update(F.decode(f'L3AR_RAM{k}', F.words(img, f'L3AR_RAM{k}', s, r)))
        for n, v2 in ram.items():
            if n.startswith('MuxOutput_') and v2:
                nm = n[10:]; p = ram[nm + '_PROFILE']
                prof = {a: b for a, b in F.decode(PROF[nm], F.words(img, PROF[nm], p)).items() if b}
                acts.append(f'{nm}[{p}]' + '{' + ' '.join(f'{a}={b:#x}' for a, b in prof.items()) + '}')
            elif n.startswith('Set') and v2:
                rest = {a: ram[a] for a in ram if a.endswith('_PROFILE') and n[3:].upper().startswith(a.split('_PROFILE')[0].replace('_', '').upper()[:5])}
                acts.append(n[3:] + ('' if not rest else str(rest)))
        if ram.get('SetTrapHeaderCmd'): acts.append(f"trap_hdr en={ram['TRAP_HEADER_ENABLE']} idx={ram['TRAP_HEADER_IDX']}")
        if ram.get('SetL2LookupCmdProfile'): acts.append(f"L2L_CMD[{ram['L2L_CMD_PROFILE']}]")
        if ram.get('SetHashProfile'): acts.append(f"HASH[{ram['HASH_PROFILE']}]")
        if ram.get('SetAlu13CmdProfile'): acts.append(f"ALU13_CMD[{ram['ALU13_CMD_PROFILE']}]")
        if ram.get('SetAlu46CmdProfile'): acts.append(f"ALU46_CMD[{ram['ALU46_CMD_PROFILE']}]")
        if ram.get('SetDestMaskCmdProfile'): acts.append(f"DMASK_CMD[{ram['DMASK_CMD_PROFILE']}]")
        acts = [a for a in acts if not a.startswith(('TrapHeaderCmd', 'L2LookupCmdProfile', 'HashProfile', 'Alu13', 'Alu46', 'DestMask'))]
        print(f' r{r:2d} IF {" ".join(parts) or "(always)"}\n      THEN {" ; ".join(acts) or "(nothing)"}')
