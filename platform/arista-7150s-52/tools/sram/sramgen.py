#!/usr/bin/env python3
"""Generate datapath/fm6000/sram_tab.c: the FM6000's SRAM-backed tables and
the CRM "set memory" command that initialises each one's ECC at cold boot.

Which tables are SRAM is a hardware fact (all SRAM blocks carry ECC and must
be written before they are read -- datasheet 4.4.1; an uninitialised bank
read by the pipeline takes the chip off the bus). The datasheet numbers the
blocks but does not name them, so the list below is NOSaic's own, of table
names, checked against what a vendor boot fills. The geometry of each fill
comes from the register header (not in this repository: FM6000_REGS_H), and
the value from NOSaic's design (VALUE below). Order: SRAMs a later fill
depends on come first; CM_QUEUE_STATE_INIT is initialised again once the CM
watermark tables it is computed against are set.

The CRM walk (datasheet 9.3):
    address = base + count0*size0 + count1*stride1 + count2*stride2
with size0 the register's width in words (1, 2 or 4), size1/size2 the block
lengths as shifts, and stride1/stride2 in units of 64 bits (shift + 1 words).
For a table of index ranges [.., n_mid, n_in] and strides [.., s_mid, s_in]:
size0 = s_in; size1 = n_in rounded up to the stride above it, so a block
with unused entries (the CM tables: 12 TCs in 16 words) is filled whole;
count runs from the first entry to the last one used.

Usage: FM6000_REGS_H=.../fm6000_api_regs_int.h sramgen.py > sram_tab.c
       sramgen.py --check crm_capture.h   (the oracle: a vendor boot's fills)
"""
import os, re, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'l2ar'))
import regdb  # noqa: E402

TABLES = '''
PARSER_RAM PARSER_INIT_STATE PARSER_INIT_FIELDS
MAPPER_VID1_TABLE MAPPER_VID2_TABLE MAPPER_SRC_PORT_TABLE
MAPPER_DMAC_CAM1 MAPPER_DMAC_CAM2 MAPPER_DMAC_CAM3 MAPPER_DMAC_RAM1 MAPPER_DMAC_RAM2 MAPPER_DMAC_RAM3
MAPPER_SMAC_CAM1 MAPPER_SMAC_CAM3 MAPPER_SMAC_RAM1 MAPPER_SMAC_RAM3
MAPPER_TYPE_CAM1 MAPPER_TYPE_CAM2 MAPPER_TYPE_RAM1 MAPPER_TYPE_RAM2
MAPPER_DIP_CAM1 MAPPER_DIP_CAM2 MAPPER_DIP_CAM3 MAPPER_SIP_CAM1 MAPPER_SIP_CAM2 MAPPER_SIP_CAM3
MAPPER_DIP_RAM1 MAPPER_DIP_RAM2 MAPPER_DIP_RAM3 MAPPER_SIP_RAM1 MAPPER_SIP_RAM2 MAPPER_SIP_RAM3
MAPPER_PROT_CAM1 MAPPER_PROT_CAM2 MAPPER_PROT_RAM1 MAPPER_PROT_RAM2
MAPPER_L4_DST_COMPARE MAPPER_L4_SRC_COMPARE MAPPER_LENGTH_COMPARE
MAPPER_QOS_CAM1 MAPPER_QOS_CAM2 MAPPER_QOS_RAM1 MAPPER_QOS_RAM2
FFU_BST_ACTION_MISC FFU_BST_KEY FFU_BST_SCENARIO_CAM FFU_BST_SCENARIO_CFG1 FFU_BST_SCENARIO_CFG2
FFU_BST_ROOT_KEYS FFU_SLICE_ACTION_MISC FFU_SLICE_CAM FFU_SLICE_SCENARIO_CAM FFU_SLICE_SCENARIO_CFG
FFU_REMAP_SCENARIO_CAM HASH_LAYER3_PTABLE NEXTHOP_WIDE HASH_LAYER2_ROTA_PTABLE HASH_LAYER2_ROTB_PTABLE
L2L_MAC_TABLE L2L_EVID1_TABLE L2L_IVID1_TABLE L2L_EVID2_TABLE L2L_IVID2_TABLE L2L_SWEEPER_FIFO
L2F_TABLE_4K L2F_TABLE_256 GLORT_RAM
POLICER_CFG_4K POLICER_CFG_1K POLICER_STATE_4K POLICER_STATE_1K
L2AR_ACTION_CPU_CODE L2AR_ACTION_TRAP_HEADER L2AR_ACTION_MIRROR L2AR_ACTION_QOS L2AR_ACTION_MA_WRITEBACK
L2AR_ACTION_DGLORT L2AR_ACTION_W16AB L2AR_ACTION_W16CDEF L2AR_ACTION_W8ABCDE L2AR_ACTION_W4
L2AR_ACTION_VID L2AR_ACTION_DMASK_IDX L2AR_ACTION_STATS_IDX5AB L2AR_ACTION_STATS_IDX5C
L2AR_ACTION_STATS_IDX12A L2AR_ACTION_STATS_IDX12B L2AR_ACTION_STATS_IDX16A L2AR_ACTION_STATS_IDX16B
CM_QUEUE_STATE_INIT CM_PORT_RXMP_PRIVATE_WM CM_PORT_RXMP_HOG_WM CM_PORT_RXMP_PAUSE_ON_WM
CM_PORT_RXMP_PAUSE_OFF_WM ERL_CFG CM_PORT_TXMP_IP_WM CM_PORT_TXMP_SAMPLING_PERIOD CM_PAUSE_PACING_CFG
ERL_CFG_IFG CM_TC_PC_MAP CM_PC_RXMP_MAP CM_PORT_TXMP_HOG_WM
MCAST_DEST_TABLE MCAST_VLAN_TABLE ESCHED_DRR_Q ESCHED_DRR_DC_INIT
MOD_L2_VLAN1_TX_TAGGED MOD_MAP_DATA_V2T MOD_MAP_IDX12A MOD_MAP_DATA_W16A MOD_MAP_DATA_W16B
MOD_MAP_DATA_W16C MOD_MAP_DATA_W16D CRM_DATA
CM_QUEUE_STATE_INIT
STATS_BANK_COUNTER PARSER_CAM L2L_SWEEPER_CAM EACL_CAM1 EACL_CAM2 LBS_CAM L2AR_CAM_DMASK L3AR_CAM
GLORT_CAM STATS_AR_IDX_CAM STATS_AR_FLAGS_CAM1 STATS_AR_FLAGS_CAM2 MOD_CAM L2L_LOCK_TABLE
'''.split()

# NOSaic's values; every other table starts at zero.
NO_LIMIT = 'every field at its maximum: no threshold until cmwm.c sets one'
VALUE = {
    'CM_PORT_RXMP_PRIVATE_WM': (0xffffffff, NO_LIMIT),
    'CM_PORT_RXMP_HOG_WM': (0xffffffff, NO_LIMIT),
    'CM_PORT_RXMP_PAUSE_ON_WM': (0xffffffff, NO_LIMIT),
    'CM_PORT_RXMP_PAUSE_OFF_WM': (0xffffffff, NO_LIMIT),
    'CM_PORT_TXMP_HOG_WM': (0x3fff, NO_LIMIT + ' (HogSegmentLimit is 14 bits)'),
    # 5.14: Rate in 1/16 B per 96 ns sweeper period, 8192 = 5.3 GB/s, the
    # documented maximum, above any port's line rate; Capacity in 64 B,
    # 0xffff = 4 MB, the documented maximum. No shaping.
    'ERL_CFG': (8192 << 16 | 0xffff, 'unshaped: the documented maximum rate and capacity'),
}
SIZE = {1: 0, 2: 1, 4: 3}       # CRM_REGISTER.Size by register stride in words


def log2(x):
    assert x > 0 and x & (x - 1) == 0, x
    return x.bit_length() - 1


def fill(r):
    ents, strides = r['ents'], r['strides']
    size0 = strides[-1]
    n_in = ents[-1]
    if len(ents) == 1:
        return dict(count=n_in, size=SIZE[size0], bs1=15, st1=0, bs2=15, st2=0)
    block = strides[-2] // size0 if n_in & (n_in - 1) else n_in     # entries per block
    bs1, st1 = log2(block), log2(strides[-2]) - 1
    if len(ents) == 2:
        count = (ents[0] - 1) * block + n_in
        return dict(count=count, size=SIZE[size0], bs1=bs1, st1=st1, bs2=15, st2=0)
    assert len(ents) == 3 and ents[1] & (ents[1] - 1) == 0
    count = (ents[0] * ents[1] - 1) * block + n_in
    return dict(count=count, size=SIZE[size0], bs1=bs1, st1=st1, bs2=log2(ents[1]), st2=log2(strides[0]) - 1)


def words(f, base):
    """CRM_COMMAND, CRM_REGISTER (two words each) as the engine takes them."""
    c = f['count']
    return (0 | (c & 0x3ffff) << 14, c >> 18,
            base | f['size'] << 22 | f['bs1'] << 24 | f['st1'] << 28, f['bs2'] | f['st2'] << 4)


def build():
    regs = {r['name'][len('FM6000_'):]: r for r in regdb.load(os.environ['FM6000_REGS_H']) if r['args']}
    out = []
    for name in TABLES:
        r = regs[name]
        f = fill(r)
        out.append((name, r['base'], words(f, r['base']), VALUE.get(name, (0, None))))
    return out


def emit(tab):
    print('/* SPDX-License-Identifier: Apache-2.0 */')
    print('/* GENERATED by platform/arista-7150s-52/tools/sram/sramgen.py from the FM6000')
    print(' * register header: the SRAM tables and the CRM command that initialises')
    print(' * each. See sramgen.py for the list, the walk and the values. */')
    print('#include "sram.h"\n')
    print('const struct fm_sram_fill fm_sram_fills[] = {')
    for name, base, w, (v, why) in tab:
        note = f'\t/* {why} */' if why else ''
        print(f'\t{{ "{name}", {w[0]:#010x}, {w[1]:#x}, {w[2]:#010x}, {w[3]:#x}, {v:#010x} }},{note}')
    print('};\n')
    print(f'const unsigned fm_sram_nfills = {len(tab)};')


def check(tab, capture):
    """Compare with a vendor boot's fills: (cmd_lo, cmd_hi, reg_lo, reg_hi, param, ..)."""
    rows = []
    for l in open(capture):
        m = re.findall(r'0x[0-9a-f]+', l)
        if len(m) == 7 and l.strip().startswith('{'):
            rows.append([int(x, 16) for x in m])
    bad = 0
    if len(rows) != len(tab):
        print(f'{len(tab)} fills, the capture has {len(rows)}'); bad += 1
    for (name, base, w, (v, _)), row in zip(tab, rows):
        if tuple(w) != tuple(row[:4]):
            print(f'{name}: ours {[hex(x) for x in w]} capture {[hex(x) for x in row[:4]]}'); bad += 1
        elif v != row[4]:
            print(f'{name}: value ours {v:#x}, capture {row[4]:#x} (by design)')
    print(f'sramgen: {len(tab)} fills, command words {"identical" if not bad else "DIFFER"} to the capture\'s')
    return bad


if __name__ == '__main__':
    t = build()
    if len(sys.argv) > 2 and sys.argv[1] == '--check':
        sys.exit(1 if check(t, sys.argv[2]) else 0)
    emit(t)
