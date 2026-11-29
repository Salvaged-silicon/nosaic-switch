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
 * Compared with a forwarding chip's state, 2026-11-29: ERL_CFG and
 * CM_PORT_TXMP_IP_WM all 912 and 636 entries equal.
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
