/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Small per-port tables with a rule behind them, and the hash tables.
 *
 * ERL_CFG (egress rate limiter, 76 ports x 12 traffic classes): Capacity
 * 0x1000 throughout; Rate 0x8000 on a front-panel port and 0x4000 on an
 * internal one. The CPU port's twelve rates are a policy -- how much of each
 * class the host may be sent -- and are this board's choice; the values are
 * those a forwarding chip uses.
 *
 * CM_PORT_TXMP_IP_WM (transmit-queue interrupt watermarks): Min 0x100, Max
 * 0x200 segments on a front-panel port; 0x3bfb/0x3bfb on the CPU port.
 *
 * HASH_LAYER3_PTABLE, HASH_LAYER2_ROTA/ROTB_PTABLE (1024 x 24 bits each):
 * the substitution tables the L3 and L2 hashes are built from. All a hash
 * needs of them is that they are well mixed -- the ones a forwarding chip
 * holds are random, not permutations: each 6-bit field takes all 64 values
 * unevenly -- so these come from a fixed-seed generator, the same on every
 * switch, and are ours. ECMP spreading is the test (todo.md).
 *
 * HASH_LAYER2_KEY_PROFILE (16): what the L2 hash (LAG member choice) reads --
 * both MACs, the EtherType, both VLAN tags, and the L3 hash folded in (UseL3A,
 * UseL3B) so that routed and IP flows spread by their addresses and ports.
 * Every profile the same: the hash is the same whatever selects it.
 *
 * HASH_LAYER3_PROFILE (16): what the L3 hash (ECMP, and the L2 hash through
 * UseL3A/B) reads. Every profile: all of both addresses, protocol, both L4
 * ports. Profile 0 also uses the substitution table and a 16-bit flow label;
 * 1-15 take the full 20-bit flow label and the DSCP bits of the DS byte, and
 * no substitution table. Two forms because L3 action resolution still picks
 * between them by number (it is the capture's, todo.md); when ours is, one
 * profile will do.
 *
 * FC_MRL_MGMT_CYCLES (16): ReadInterval 255, WriteInterval 63, Cycles 0, the
 * value a forwarding chip runs with. What the fields budget is not described
 * anywhere we have; the value is kept, not chosen.
 *
 * Compared with a forwarding chip's state, 2026-11-29: ERL_CFG and
 * CM_PORT_TXMP_IP_WM all 912 and 636 entries equal; 2026-11-30: the hash
 * profiles and FC_MRL_MGMT_CYCLES every word equal.
 */
#include <stdint.h>

#include "pci.h"
#include "portmap.h"
#include "tables.h"

#define ERL_CFG(p, tc)		(0x117000u + 16u * (p) + (tc))
#define CM_TXMP_IP_WM(p, tc)	(0x020800u + 16u * (p) + (tc))
#define HASH_L3_PTABLE		0x3fc400u
#define HASH_L2_ROTA_PTABLE	0x00b400u
#define HASH_L2_ROTB_PTABLE	0x00b800u
#define HASH_L2_KEY_PROFILE(i)	(0x00b000u + 8u * (i))	/* 5 words */
#define HASH_L3_PROFILE(i)	(0x3fc040u + 4u * (i))	/* 4 words */
#define FC_MRL_MGMT_CYCLES(i)	(0x028000u + (i))

/* HASH_LAYER2_KEY_PROFILE, word 4 */
#define L2K_VPRI2_EVID2		0xffffu		/* [143:128] */
#define L2K_USE_L3A		(1u << 20)	/* [148] */
#define L2K_USE_L3B		(1u << 21)	/* [149] */
/* HASH_LAYER3_PROFILE, words 2 and 3 */
#define L3H_DS(m)		((uint32_t)(m) << 0)	/* [71:64] */
#define L3H_PROT(m)		((uint32_t)(m) << 16)	/* [87:80] */
#define L3H_FLOW(m)		((uint32_t)(m) << 0)	/* [115:96] */
#define L3H_USE_PTABLE		(1u << 22)	/* [118] */
#define L3H_COMPUTE		(1u << 23)	/* [119] */
#define MGMT_CYCLES(c, w, r)	((uint32_t)(c) | (uint32_t)(w) << 6 | (uint32_t)(r) << 12)

#define TCS	12u
#define PORTS	76u

static const uint16_t cpu_rate[TCS] = {
	0x3b, 0x13, 0x17, 0x06, 0x17, 0x06, 0x17, 0x17, 0x17, 0x0b, 0x0b, 0x06,
};

static int front(unsigned hw)
{
	unsigned fp;

	for (fp = 1; fp <= FM6000_FRONT_PORTS; fp++)
		if (fm6000_alta_of[fp] == hw)
			return 1;
	return 0;
}

/* splitmix64: a fixed, well-mixed sequence, so the tables are reproducible. */
static uint64_t mix(uint64_t *s)
{
	uint64_t z = (*s += 0x9e3779b97f4a7c15ull);

	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

int fm_tables_init(struct fm6000 *d, unsigned *written)
{
	static const uint32_t ptab[3] = { HASH_L3_PTABLE, HASH_L2_ROTA_PTABLE, HASH_L2_ROTB_PTABLE };
	uint64_t seed = 0x4e4f53416963ull;	/* "NOSAic" */
	unsigned p, tc, t, i, n = 0;
	int rv;

	for (p = 0; p < PORTS; p++) {
		int f = front(p);

		if (p != 0 && !f && p > 51u)
			continue;
		for (tc = 0; tc < TCS; tc++) {
			uint32_t rate = p == 0 ? cpu_rate[tc] : f ? 0x8000u : 0x4000u;

			if ((rv = fm_wr(d, ERL_CFG(p, tc), (rate << 16) | 0x1000u)) != FM_OK)
				return rv;
			n++;
			if (p == 0 || f) {
				uint32_t wm = p == 0 ? 0x3bfb3bfbu : 0x01000200u;

				if ((rv = fm_wr(d, CM_TXMP_IP_WM(p, tc), wm)) != FM_OK)
					return rv;
				n++;
			}
		}
	}
	for (i = 0; i < 16u; i++) {
		/* MA1, MA2 (96 bits), L2 type + VLAN 1 (32), VLAN 2 + L3 */
		const uint32_t l2[5] = { 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
					 L2K_VPRI2_EVID2 | L2K_USE_L3A | L2K_USE_L3B };
		/* SIP/DIP byte masks (16 bytes each), L4 source/destination */
		const uint32_t l3[4] = { 0xffffffffu, 0xffffffffu,
					 i == 0 ? L3H_PROT(0xff) : L3H_PROT(0xff) | L3H_DS(0xfc),
					 i == 0 ? L3H_FLOW(0xffff) | L3H_USE_PTABLE | L3H_COMPUTE
						: L3H_FLOW(0xfffff) | L3H_COMPUTE };

		for (t = 0; t < 5; t++, n++)
			if ((rv = fm_wr(d, HASH_L2_KEY_PROFILE(i) + t, l2[t])) != FM_OK)
				return rv;
		for (t = 0; t < 4; t++, n++)
			if ((rv = fm_wr(d, HASH_L3_PROFILE(i) + t, l3[t])) != FM_OK)
				return rv;
		if ((rv = fm_wr(d, FC_MRL_MGMT_CYCLES(i), MGMT_CYCLES(0, 63, 255))) != FM_OK)
			return rv;
		n++;
	}
	for (t = 0; t < 3; t++)
		for (i = 0; i < 1024u; i++) {
			if ((rv = fm_wr(d, ptab[t] + i, (uint32_t)(mix(&seed) & 0xffffffu))) != FM_OK)
				return rv;
			n++;
		}
	if (written != NULL)
		*written = n;
	return FM_OK;
}
