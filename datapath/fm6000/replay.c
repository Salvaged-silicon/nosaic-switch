/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The registers NOSaic writes itself rather than taking from the capture.
 * See replay.h.
 *
 * Each range is a whole register (base to the end of its last entry), from
 * the FM6000 register map, so a playback write anywhere in it is skipped.
 * The generators were run against an empty register file and compared with
 * the capture's final state, 2026-11-29:
 *
 *   lbs     LBS_CAM                          55 of 55 equal
 *   saf     SAF_MATRIX + the rest of 0xa0000 168 of 168 equal (+216 zeros
 *                                            to ports the capture leaves at
 *                                            their reset value)
 *   cmrest  CM maps, pause, shared/soft WMs  701 of 701 equal
 *   cmwm    CM per-port watermarks           6512 of 6512 equal
 *   parser  PARSER_INIT_FIELDS               303 of 304 equal; the other is
 *                                            et1's routed VLAN, which
 *                                            fm_routed_port() writes
 *   vidtab  L2L_IVID1/EVID1/IVID2/EVID2      24568 of 24570 equal; the other
 *                                            two are VLAN 1006, rewritten by
 *                                            fm_routed_port()
 *   tables  ERL_CFG, CM_PORT_TXMP_IP_WM      1548 of 1548 equal
 *           HASH_*_PTABLE                    ours by design: well-mixed tables
 *                                            from a fixed seed, not the
 *                                            capture's (see tables.c)
 *   porttab 13 per-port tables (porttab.c)   1144 of 1145 equal; the other is
 *                                            et1's MAPPER_SRC_PORT, which
 *                                            fm_routed_port() writes
 *   fib     NEXTHOP 7, FFU_BST_KEY/ACTION    ours: the CPU receive next hop
 *           slices 2-3, partitions 14-15     (equal to the capture's), and
 *                                            the IPv4 BST cleared for
 *                                            fm_fib_program() to fill --
 *                                            the capture's are a stale FIB
 *
 * and no capture write in any of these registers is one the generator does
 * not make. That is the bar for adding a range here -- with one exception:
 *
 *   inert   CRM tables, L2AR_ACTION_MIRROR,  4189 words, every address equal
 *           EACL_CAM1, L2AR/L3AR/CM          but L2AR precedence set 7: its
 *           interrupt masks, two L2AR        rules there could never match,
 *           stats action tables, L2AR        nor can ours; equal decisions
 *           precedence set 7                 over 20,000 directed inputs in
 *                                            an L2AR simulator
 *
 *   ucode   PARSER_CAM, PARSER_RAM,          ours by design: our own parser
 *           PARSER_INIT_STATE                program (ucode.c), not the
 *                                            capture's. Its bar is what it
 *                                            does, not what it holds: over a
 *                                            6,768-frame corpus and 336,000
 *                                            generated frames, on every kind
 *                                            of port, it extracts the same
 *                                            fields and raises the same flags
 *                                            as the capture's program, but
 *                                            for five documented quirks of
 *                                            that program (the board's
 *                                            hardware.md)
 */
#include <stddef.h>
#include <stdio.h>

#include "cmrest.h"
#include "cmwm.h"
#include "aging.h"
#include "dmask.h"
#include "qos_own.h"
#include "esched_own.h"
#include "ffu_own.h"
#include "inert.h"
#include "glob_own.h"
#include "mod.h"
#include "l2ar.h"
#include "l3ar.h"
#include "lbs.h"
#include "mapper.h"
#include "parser.h"
#include "porttab.h"
#include "pci.h"
#include "routed.h"
#include "replay.h"
#include "saf.h"
#include "tables.h"
#include "ucode.h"
#include "vidtab.h"

static const struct {
	uint32_t lo, hi;
	const char *by;
} owned[] = {
	{ 0x006000u, 0x006100u, "inert" },	/* EACL_CAM1 */
	{ 0x006100u, 0x006198u, "porttab" },	/* EACL_CAM2 */
	{ 0x00b000u, 0x00b07du, "tables" },	/* HASH_LAYER2_KEY_PROFILE */
	{ 0x00b400u, 0x00bc00u, "tables" },	/* HASH_LAYER2_ROTA/ROTB_PTABLE */
	{ 0x00e000u, 0x00e400u, "dmask" },	/* GLORT_CAM */
	{ 0x00e800u, 0x00f000u, "dmask" },	/* GLORT_RAM */
	{ 0x012148u, 0x01214du, "inert" },	/* L3AR_IM */
	{ 0x014000u, 0x01404cu, "lbs" },	/* LBS_CAM */
	{ 0x018000u, 0x018600u, "inert" },	/* STATS_AR_IDX_CAM */
	{ 0x018800u, 0x0188c0u, "inert" },	/* STATS_AR_IDX_RAM */
	{ 0x018a00u, 0x018d68u, "inert" },	/* STATS_AR_FLAGS_CAM1, _CAM2 */
	{ 0x018e00u, 0x018e08u, "inert" },	/* STATS_AR_FLAGS_CAM2_POLARITY, _VALUE */
	{ 0x018f80u, 0x018fc0u, "inert" },	/* STATS_AR_RX/TX_LENGTH_COMPARE, BANK_CFG1/2 */
	{ 0x01c01fu, 0x01c020u, "glob" },	/* FRAME_TIME_OUT */
	{ 0x01c038u, 0x01c039u, "glob" },	/* LED_CFG */
	{ 0x01c049u, 0x01c04du, "glob" },	/* SWEEPER_CFG words 1-4 (word 0: aging) */
	{ 0x01f080u, 0x01f240u, "inert" },	/* CRM_COMMAND/REGISTER/PERIOD/PARAM */
	{ 0x020800u, 0x020cfcu, "tables" },	/* CM_PORT_TXMP_IP_WM */
	{ 0x022080u, 0x0220b0u, "inert" },	/* CM_PORT_TXMP_ABOVE_IM */
	{ 0x0220c0u, 0x0220f0u, "inert" },	/* CM_PORT_TXMP_BELOW_IM */
	{ 0x028000u, 0x028010u, "tables" },	/* FC_MRL_MGMT_CYCLES */
	{ 0x028010u, 0x028023u, "glob" },	/* FC_MRL sweep .. RATE_LIMITER: the cold boot's stand */
	{ 0x030000u, 0x030001u, "glob" },	/* L2L_MAC_TABLE_CFG */
	{ 0x032000u, 0x038000u, "vidtab" },	/* L2L_EVID1/IVID1/EVID2/IVID2 */
	{ 0x0a0000u, 0x0a0200u, "saf" },	/* SAF_MATRIX and its tail */
	{ 0x100000u, 0x107000u, "ucode" },	/* PARSER_CAM, PARSER_RAM */
	{ 0x108000u, 0x108098u, "ucode" },	/* PARSER_INIT_STATE */
	{ 0x108200u, 0x108330u, "parser" },	/* PARSER_INIT_FIELDS */
	{ 0x110000u, 0x110006u, "cmrest" },	/* CM_RXMP/TXMP/TC_MAP */
	{ 0x110100u, 0x110198u, "cmrest" },	/* CM_BSG_MAP */
	{ 0x112200u, 0x112201u, "cmrest" },	/* CM_GLOBAL_WM */
	{ 0x112210u, 0x112220u, "cmrest" },	/* CM_SHARED_RXMP_WM */
	{ 0x112800u, 0x112cbcu, "cmwm" },	/* CM_PORT_RXMP_PRIVATE_WM */
	{ 0x113000u, 0x1134c0u, "cmwm" },	/* CM_PORT_RXMP_HOG_WM */
	{ 0x113800u, 0x113d00u, "cmwm" },	/* CM_PORT_TXMP_PRIVATE_WM */
	{ 0x114000u, 0x114500u, "cmwm" },	/* CM_PORT_TXMP_HOG_WM */
	{ 0x114800u, 0x114810u, "cmrest" },	/* CM_RXMP_SOFT_DROP_WM */
	{ 0x115000u, 0x1154bcu, "cmwm" },	/* CM_PORT_RXMP_PAUSE_ON_WM */
	{ 0x115800u, 0x115cbcu, "cmwm" },	/* CM_PORT_RXMP_PAUSE_OFF_WM */
	{ 0x116000u, 0x11600cu, "cmrest" },	/* CM_SHARED_RXMP_PAUSE_ON_WM */
	{ 0x116010u, 0x11601cu, "cmrest" },	/* CM_SHARED_RXMP_PAUSE_OFF_WM */
	{ 0x116100u, 0x116198u, "cmrest" },	/* CM_TC_PC_MAP */
	{ 0x116200u, 0x11624cu, "cmrest" },	/* CM_PC_RXMP_MAP */
	{ 0x116400u, 0x116530u, "cmrest" },	/* CM_PAUSE_CFG */
	{ 0x117000u, 0x1174bcu, "tables" },	/* ERL_CFG */
	{ 0x117800u, 0x11784cu, "porttab" },	/* ERL_CFG_IFG */
	{ 0x120000u, 0x120004u, "mapper" },	/* MAPPER_VID_PROFILE_TABLE */
	{ 0x121000u, 0x123000u, "mapper" },	/* MAPPER_VID1/VID2_TABLE */
	{ 0x123000u, 0x123098u, "porttab" },	/* MAPPER_SRC_PORT_TABLE */
	{ 0x123100u, 0x123e00u, "mapper" },	/* MAPPER_DMAC .. L4_DST_COMPARE */
	{ 0x123f00u, 0x123f98u, "porttab" },	/* MAPPER_QOS_PER_PORT_VPRI1 */
	{ 0x124000u, 0x124098u, "porttab" },	/* MAPPER_QOS_PER_PORT_VPRI2 */
	{ 0x124100u, 0x124198u, "porttab" },	/* MAPPER_QOS_PER_PORT_W4 */
	{ 0x124200u, 0x124240u, "mapper" },	/* MAPPER_QOS_*_TO_ISL */
	{ 0x124280u, 0x124340u, "mapper" },	/* MAPPER_QOS_CAM1/2, RAM1/2 */
	{ 0x143800u, 0x144000u, "inert" },	/* L2AR_CAM, precedence set 7 */
	{ 0x144e00u, 0x145000u, "inert" },	/* L2AR_CAM_DMASK, set 7 */
	{ 0x145780u, 0x145800u, "inert" },	/* L2AR_RAM, set 7 */
	{ 0x146400u, 0x146600u, "inert" },	/* L2AR_ACTION_MIRROR */
	{ 0x146a80u, 0x146b00u, "inert" },	/* L2AR_ACTION_STATS_IDX5AB */
	{ 0x146c80u, 0x146d00u, "inert" },	/* L2AR_ACTION_STATS_IDX16A */
	{ 0x147140u, 0x147150u, "inert" },	/* L2AR_IM */
	{ 0x158000u, 0x159000u, "mod" },	/* MOD_CAM */
	{ 0x159000u, 0x159280u, "mod" },	/* MOD_COMMAND_RAM */
	{ 0x159400u, 0x159800u, "mod" },	/* MOD_VALUE_RAM */
	{ 0x15f000u, 0x15f04cu, "porttab" },	/* MOD_MAP_DATA_W16E */
	{ 0x15f080u, 0x15f0ccu, "porttab" },	/* MOD_MAP_DATA_W16F */
	{ 0x15f280u, 0x15f2ccu, "porttab" },	/* MOD_TX_PORT_TAG */
	{ 0x15f300u, 0x15f34cu, "porttab" },	/* MOD_DST_PORT_TAG */
	{ 0x15f600u, 0x15f64cu, "porttab" },	/* MOD_TX_PAUSE_QUANTA */
	{ 0x15f680u, 0x15f6ccu, "porttab" },	/* MOD_MIN_LENGTH */
	{ 0x15f700u, 0x15f74cu, "porttab" },	/* MCAST_LOOPBACK_SUPPRESS */
	{ 0x15f800u, 0x15f801u, "glob" },	/* MOD_MAP_DATA_CTRL */
	{ 0x16000eu, 0x160010u, "fib" },	/* NEXTHOP 7: CPU receive */
	{ 0x180000u, 0x1a0000u, "dmask" },	/* L2F_TABLE_4K */
	{ 0x1a0000u, 0x1a1000u, "dmask" },	/* L2F_TABLE_256 */
	{ 0x1a1000u, 0x1a10c0u, "dmask" },	/* L2F_PROFILE_TABLE */
	{ 0x327000u, 0x328000u, "fib" },	/* FFU_BST_ACTION slice 2, part 14-15 */
	{ 0x32b800u, 0x32c000u, "fib" },	/* FFU_BST_KEY    slice 2, part 14-15 */
	{ 0x337000u, 0x338000u, "fib" },	/* FFU_BST_ACTION slice 3, part 14-15 */
	{ 0x33b800u, 0x33c000u, "fib" },	/* FFU_BST_KEY    slice 3, part 14-15 */
	{ 0x3fc040u, 0x3fc080u, "tables" },	/* HASH_LAYER3_PROFILE */
	{ 0x3fc400u, 0x3fc800u, "tables" },	/* HASH_LAYER3_PTABLE */
};

#define NOWNED (sizeof owned / sizeof owned[0])

/* Owned unless /mnt/flash/pipeline-capture: NOSaic's L3AR (every table),
 * the L2 lookup command profiles, and L2AR's sets 0..6 with their action
 * tables, DMT and profiles -- not set 7, the mirror or statistics tables,
 * or the interrupt masks, which inert.c owns. */
static const struct {
	uint32_t lo, hi;
	const char *by;
} pipeline_owned[] = {
	{ 0x002000u, 0x00204cu, "esched" },	/* ESCHED_CFG_1 */
	{ 0x002080u, 0x0020ccu, "esched" },	/* ESCHED_CFG_2 */
	{ 0x003000u, 0x0034c0u, "esched" },	/* ESCHED_DRR_Q */
	{ 0x003800u, 0x00384cu, "esched" },	/* ESCHED_DRR_CFG */
	/* the per-DMASK-profile transformers (dmask.c): the profiles are our
	 * L3AR's, so with the capture's L3AR the capture's tables play */
	{ 0x006800u, 0x006810u, "dmask" },	/* EACL_PROFILE_TABLE */
	{ 0x007080u, 0x007090u, "dmask" },	/* LAG_PROFILE_TABLE */
	{ 0x007200u, 0x007330u, "dmask" },	/* LAG_FILTERING_CAM (rev B+) */
	{ 0x00b080u, 0x00b090u, "qos" },	/* HASH_LAYER2_FUNC_PROFILE */
	{ 0x00c000u, 0x00c180u, "l3ar" },	/* ALU_CMD_TABLE: the MTU check (l3ar.c) */
	{ 0x00c200u, 0x00c260u, "l3ar" },	/* ALU_Y_TABLE */
	{ 0x00d000u, 0x00d004u, "aging" },	/* L2L_SWEEPER_TIMER_CFG */
	{ 0x00d080u, 0x00d140u, "aging" },	/* L2L_SWEEPER_CAM, _RAM */
	/* the capture's write of one MAC entry through the sweeper's
	 * management port, and that port's FIFO and interrupts: NOSaic
	 * installs its entries itself (vlan.c) */
	{ 0x00d400u, 0x00d40cu, "aging" },	/* L2L_SWEEPER_FIFO_HEAD .. WRITE_DATA */
	{ 0x010000u, 0x010a00u, "l3ar" },	/* L3AR_CAM */
	{ 0x011000u, 0x01100du, "l3ar" },	/* L3AR_SLICE_CFG, KEY_CFG, ACTION_CFG */
	{ 0x011200u, 0x011b40u, "l3ar" },	/* L3AR_RAM1..5 */
	{ 0x011c00u, 0x012100u, "l3ar" },	/* L3AR_*_PROFILE_TABLE */
	{ 0x014080u, 0x014090u, "dmask" },	/* LBS_PROFILE_TABLE */
	{ 0x01c048u, 0x01c049u, "aging" },	/* SWEEPER_CFG word 0: the MAC sweep rate */
	{ 0x030010u, 0x030020u, "l3ar" },	/* L2L_CMD_PROFILE_TABLE */
	{ 0x123e00u, 0x123e04u, "ffu" },	/* MAPPER_SCENARIO_FLAGS_CFG (ffu_own.c) */
	{ 0x13c400u, 0x13c410u, "qos" },	/* POLICER_QOS_MAP1 */
	{ 0x13c440u, 0x13c480u, "qos" },	/* POLICER_QOS_MAP2 */
	{ 0x140000u, 0x143800u, "l2ar" },	/* L2AR_CAM, sets 0..6 */
	{ 0x144000u, 0x144e00u, "l2ar" },	/* L2AR_CAM_DMASK, sets 0..6 */
	{ 0x145000u, 0x145001u, "l2ar" },	/* L2AR_SLICE_CFG */
	{ 0x145400u, 0x145780u, "l2ar" },	/* L2AR_RAM, sets 0..6 */
	{ 0x145800u, 0x14580fu, "l2ar" },	/* L2AR_FLAGS_CAM_POLARITY, _VALUE (both CAMs) */
	{ 0x145c00u, 0x146000u, "l2ar" },	/* L2AR_FLAGS_CAM */
	{ 0x146000u, 0x146180u, "l2ar" },	/* L2AR_ACTION_DMT */
	{ 0x146200u, 0x146300u, "l2ar" },	/* L2AR_ACTION_CPU_CODE, _TRAP_HEADER */
	{ 0x146600u, 0x146a80u, "l2ar" },	/* L2AR_ACTION_QOS .. DMASK_IDX */
	/* (STATS_IDX5AB and 16A are inert.c's) no rule of ours selects a
	 * statistics index or a trap header */
	{ 0x146b00u, 0x146c80u, "l2ar" },	/* L2AR_ACTION_STATS_IDX5C, 12A, 12B */
	{ 0x146d00u, 0x146d80u, "l2ar" },	/* L2AR_ACTION_STATS_IDX16B */
	{ 0x146d80u, 0x147130u, "l2ar" },	/* L2AR_*_PROFILE_TABLE, TRAP_HEADER_RULE/_DATA */
	/* The FFU, around the FIB's BST partitions (owned above): ours is only
	 * what ffu_own.c and routed.c write; memfill.c leaves the rest zero,
	 * which never matches. */
	{ 0x160002u, 0x16000eu, "ffu" },	/* NEXTHOP 1-6: the capture's, cleared */
	{ 0x160010u, 0x160016u, "ffu" },	/* NEXTHOP 8-10 */
	{ 0x300000u, 0x327000u, "ffu" },	/* BST 0-1, BST 2 actions part 0-13 */
	{ 0x328000u, 0x32b800u, "ffu" },	/* BST 2 keys part 0-13 */
	{ 0x32c000u, 0x337000u, "ffu" },	/* BST 2 scenarios ..; BST 3 actions part 0-13 */
	{ 0x338000u, 0x33b800u, "ffu" },	/* BST 3 keys part 0-13 */
	{ 0x33c000u, 0x340000u, "ffu" },	/* BST 3 scenarios, root keys, enable */
	{ 0x380000u, 0x3e0000u, "ffu" },	/* CAM slices 0-23 */
	{ 0x3f0000u, 0x3f0001u, "ffu" },	/* FFU_ATOMIC_APPLY */
	{ 0x3f8000u, 0x3f8060u, "ffu" },	/* FFU_REMAP_SCENARIO_CAM, _PROFILE */
};
#define NPIPELINE (sizeof pipeline_owned / sizeof pipeline_owned[0])

int fm_replay_owned(uint32_t word)
{
	size_t i;

	if (fm_pipeline_nosaic)
		for (i = 0; i < NPIPELINE; i++)
			if (word >= pipeline_owned[i].lo && word < pipeline_owned[i].hi)
				return 1;
	if (word < owned[0].lo || word >= owned[NOWNED - 1].hi)
		return 0;
	for (i = 0; i < NOWNED; i++)
		if (word >= owned[i].lo && word < owned[i].hi)
			return 1;
	return 0;
}

unsigned fm_replay_npipeline(void)
{
	return (unsigned)NPIPELINE;
}

void fm_replay_pipeline_range(unsigned i, uint32_t *lo, uint32_t *hi)
{
	*lo = i < NPIPELINE ? pipeline_owned[i].lo : 0;
	*hi = i < NPIPELINE ? pipeline_owned[i].hi : 0;
}

/*
 * The FFU under NOSaic's own L3AR (the default): only what NOSaic puts
 * there runs. The IPv4 FIB is in the BST slices (fm_fib_program) and the
 * IPv6 FIB in CAM slices 12-15 (fm_fib6_program); every other CAM slice the
 * capture filled -- control-plane traps for EOS's L3AR, and routes EOS had
 * at capture time -- is switched off. Our L3AR does the trapping itself
 * (l3ar.c), and the stale routes forwarded prefixes the kernel has no route
 * for (the suite's v4-no-route left on et1). Measured: pipeline suite as
 * before with these slices off, but v4-no-route, which now reaches the CPU.
 *
 * MASTER_VALID is shadowed: a write takes effect only on the FFU_ATOMIC_APPLY
 * strobe (it reads back unchanged until then). The CAM and action entries
 * are not.
 *
 * The scenario configuration of those that stay -- which frames the FIB
 * lookups see, and how each builds its key -- is NOSaic's too (ffu_own.c),
 * as are the 16 SCENARIO_FLAGS it is keyed on.
 *
 * The next hops the capture left (1-6 and 8-10, EOS's encoding, read by our
 * L3AR as garbled MACs) were only ever the targets of those slices: cleared.
 * Entry 7 is the CPU's receive next hop (fm_fib_init); NOSaic's own start at
 * FIB_NH_BASE.
 */
#define FFU_SLICE_MASTER_VALID(s)	(0x381880u + 0x4000u * (s))
#define FFU_ATOMIC_APPLY		0x3f0000u
#define FFU_V6_FIRST			12u	/* routed.c's IPv6 slices, 12..15 */
#define FFU_V6_LAST			15u
#define NEXTHOP_W(i, w)			(0x160000u + 2u * (i) + (w))

static int pipeline_ffu(struct fm6000 *d, unsigned *written)
{
	unsigned s, i, n = 0;
	int rv;

	for (s = 0; s < 24u; s++) {
		if (s >= FFU_V6_FIRST && s <= FFU_V6_LAST)
			continue;
		if ((rv = fm_wr(d, FFU_SLICE_MASTER_VALID(s), 0)) != FM_OK)
			return rv;
		n++;
	}
	if ((rv = fm_wr(d, FFU_ATOMIC_APPLY, 1)) != FM_OK)
		return rv;
	n++;
	for (i = 1; i <= 10u; i++) {
		if (i == 7u)
			continue;
		if ((rv = fm_wr(d, NEXTHOP_W(i, 0), 0)) != FM_OK ||
		    (rv = fm_wr(d, NEXTHOP_W(i, 1), 0)) != FM_OK)
			return rv;
		n += 2;
	}
	/* The scenario stage of the slices that stay: the FIB lookups' own
	 * (ffu_own.c). Its last write is the FFU_ATOMIC_APPLY strobe. */
	{
		static struct fm_ffu_image f;
		unsigned m;

		if (fm_ffu_own_build(&f) != 0)
			return FM_ERR;
		if ((rv = fm_ffu_own_load(d, &f, &m)) != FM_OK)
			return rv;
		n += m;
	}
	*written = n;
	return FM_OK;
}

int fm_replay_generate(struct fm6000 *d, unsigned *written)
{
	uint8_t mac[6];
	struct fm_cmwm_report wm;
	unsigned n = 0, total = 0;
	int rv;

	*written = 0;
	if ((rv = fm_vidtab_init(d, &n)) != FM_OK)
		return rv;
	total += n;
	if ((rv = fm_porttab_init(d, &n)) != FM_OK)
		return rv;
	total += n;
	if ((rv = fm_fib_init(d, &n)) != FM_OK)
		return rv;
	total += n;
	if ((rv = fm_tables_init(d, &n)) != FM_OK)
		return rv;
	total += n;
	if ((rv = fm_saf_init(d, &n)) != FM_OK)
		return rv;
	total += n;
	if ((rv = fm_lbs_init(d, &n)) != FM_OK)
		return rv;
	total += n;
	if ((rv = fm_cmrest_init(d, &n)) != FM_OK)
		return rv;
	total += n;
	if ((rv = fm_cmwm_init(d, &wm)) != FM_OK)
		return rv;
	if ((rv = fm_parser_fields_init(d, &n)) != FM_OK)
		return rv;
	total += n;
	if ((rv = fm_inert_init(d, &n)) != FM_OK)
		return rv;
	total += n;
	if ((rv = fm_dmask_init(d, &n)) != FM_OK)
		return rv;
	total += n;
	/* The router MAC, the board's: the mapper's DMAC and SMAC classes and
	 * MOD's source address. Without one, a stand-in the same on every
	 * switch -- loudly. */
	if (fm_board_router_mac(NULL, mac) != 0)
		fprintf(stderr, "nosd-fm6000: no board MAC in /run/nosaic/base_mac; the router MAC is "
			"%02x:%02x:%02x:%02x:%02x:%02x, the same on every switch\n",
			mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	if ((rv = fm_mapper_init(d, mac, &n)) != FM_OK)
		return rv;
	total += n;
	if ((rv = fm_glob_own_init(d, &n)) != FM_OK)
		return rv;
	total += n;
	if (fm_pipeline_nosaic) {
		static struct fm_l3ar_image l3;
		static struct fm_l2ar_image l2;
		static const uint32_t none[3] = { 0, 0, 0 };

		/* the switch ports join the learning rule as they join VLANs
		 * (fm_port_learning) */
		if (fm_l3ar_build(&l3) != 0 || fm_l2ar_build(&l2, none) != 0)
			return FM_ERR;
		if ((rv = fm_l3ar_load(d, &l3, &n)) != FM_OK)
			return rv;
		total += n;
		if ((rv = fm_l2ar_load(d, &l2, &n)) != FM_OK)
			return rv;
		total += n;
		if ((rv = pipeline_ffu(d, &n)) != FM_OK)
			return rv;
		total += n;
		/* the egress scheduler (esched_own.c): after the replay, where
		 * the ring circulates and BAR0 reaches the block */
		{
			static struct fm_esched_image e;

			if (fm_esched_own_build(&e) != 0)
				return FM_ERR;
			if ((rv = fm_esched_own_load(d, &e, &n)) != FM_OK)
				return rv;
			total += n;
		}
		if ((rv = fm_qos_own_init(d, &n)) != FM_OK)
			return rv;
		total += n;
		/* MAC aging keys on our L2AR's learning tags (aging.c) */
		if ((rv = fm_aging_set(d, fm_aging_get(), &n)) != FM_OK)
			return rv;
		total += n;
	}
	{
		static struct fm_ucode u;	/* 112 KiB: not on the stack */

		if (fm_ucode_build(&u) != 0)
			return FM_ERR;
		if ((rv = fm_ucode_load(d, &u, &n)) != FM_OK)
			return rv;
		total += n;
	}
	{
		static struct fm_mod m;

		/* Routed and PAUSE frames leave with the router MAC, the one the
		 * mapper accepts. */
		if (fm_mod_build(&m, mac) != 0)
			return FM_ERR;
		if ((rv = fm_mod_load(d, &m, &n)) != FM_OK)
			return rv;
		total += n;
	}
	*written = total;
	return FM_OK;
}

unsigned fm_replay_nowned(void)
{
	return (unsigned)NOWNED;
}

void fm_replay_range(unsigned i, uint32_t *lo, uint32_t *hi, const char **by)
{
	*lo = i < NOWNED ? owned[i].lo : 0;
	*hi = i < NOWNED ? owned[i].hi : 0;
	*by = i < NOWNED ? owned[i].by : "";
}
