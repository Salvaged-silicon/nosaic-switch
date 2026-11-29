/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The IPv4 FIB against brute-force longest-prefix match, and the ECMP range
 * encoding.
 *
 * The chip's lookup is emulated exactly as the datasheet states it (5.7.12):
 * the greatest key not above the address wins, the highest index on a tie,
 * index 0 is a miss, and the action applies only if the address shares the
 * entry's prefix. So this checks the flattening of nested prefixes into
 * ranges, which is the part that is easy to get subtly wrong.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

#include "pci.h"
#include "routed.h"

pthread_mutex_t fm_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t *mem;

int fm_rd(struct fm6000 *d, uint32_t w, uint32_t *o)
{
	(void)d;
	*o = mem[w];
	return FM_OK;
}

int fm_wr(struct fm6000 *d, uint32_t w, uint32_t v)
{
	(void)d;
	mem[w] = v;
	return FM_OK;
}

#define KEY(p, i)	(0x338000u + 0x400u * (p) + (i))
#define ACT(p, i)	(0x330000u + 0x800u * (p) + 2u * (i))
#define ROOT_W1		(0x30c080u + 0x30000u + 2u * 15u + 1u)

static int lookup(unsigned part, uint32_t x)
{
	uint32_t w0, w1, m;
	unsigned lpm;
	int i, best = 0;

	for (i = 1; i < 1024; i++)
		if (mem[KEY(part, i)] <= x)
			best = i;
	if (best == 0)
		return -2;
	w0 = mem[ACT(part, best)];
	w1 = mem[ACT(part, best) + 1];
	if (!(w1 & (1u << 14)))
		return -2;
	lpm = w0 >> 24;
	m = lpm >= 32 ? 0 : ~0u << lpm;
	if ((x & m) != (mem[KEY(part, best)] & m))
		return -2;
	return (int)(w0 & 0xffffu);
}

int main(void)
{
	static const struct fm_fib_nh nh[2] = {
		{ 64, { 0x02, 0x35, 0x81, 0xca, 0xae, 0x54 }, 0x3ee },
		{ 65, { 0x02, 0x35, 0x81, 0xca, 0xae, 0x55 }, 0x3ef },
	};
	static const struct fm_fib_route rt[] = {
		{ 0x0a656500, 29, 64, 1 }, { 0x0a656508, 29, 64, 1 },
		{ 0x0a656518, 29, -1, 1 }, { 0x0a65651a, 32, -1, 1 },
		{ 0x0a656519, 32, 64, 1 }, { 0x0a656520, 29, -1, 1 },
		{ 0x0a656522, 32, -1, 1 }, { 0x0a656521, 32, 65, 1 },
		{ 0x0a65ff01, 32, -1, 1 }, { 0x0a650000, 16, 64, 1 },
		{ 0x0a000000,  8, 65, 1 }, { 0x0a656600, 24, 64, 1 },
		{ 0x00000000,  0, 64, 1 }, { 0x0a0a2102, 32, -1, 1 },
	};
	unsigned n = sizeof rt / sizeof rt[0], ne, part, k, paths;
	int bad = 0, t;

	mem = calloc(0x400000, sizeof(*mem));
	mem[ROOT_W1] = 0xe1e;			/* root key -> partition 14 */
	mem[ACT(14, 1000)] = 7;			/* the receive entry it learns from */
	mem[ACT(14, 1000) + 1] = 0x1c000;

	if (fm_fib_program(NULL, nh, 2, rt, n, &ne) != FM_OK) {
		printf("FAIL: programming the FIB\n");
		return 1;
	}
	part = (mem[ROOT_W1] >> 8) & 15u;
	if (part != 15) {
		printf("FAIL: the new table is not in the other partition\n");
		bad++;
	}
	if (mem[0x160080] != 0x81caae54u || mem[0x160081] != 0x03ee0235u) {
		printf("FAIL: next hop 64 holds %08x %08x\n", mem[0x160080], mem[0x160081]);
		bad++;
	}

	srand(1);
	for (t = 0; t < 400000; t++) {
		uint32_t x = (t & 1) ? (uint32_t)rand() * 2654435761u
				     : (0x0a000000u | ((uint32_t)rand() & 0xffffffu));
		int want = -2, bl = -1, got;

		if (t < 64)
			x = 0x0a656500u + (uint32_t)t;	/* every address near the /29s */
		for (k = 0; k < n; k++) {
			uint32_t m = rt[k].plen ? ~0u << (32 - rt[k].plen) : 0;

			if ((x & m) == (rt[k].net & m) && rt[k].plen > bl) {
				bl = rt[k].plen;
				want = rt[k].nh < 0 ? 7 : rt[k].nh;
			}
		}
		got = lookup(part, x);
		if (got != want && bad++ < 5)
			printf("FAIL: %08x looks up %d, longest match says %d\n", x, got, want);
	}

	/* Every group size the next-hop range can state exactly. */
	for (paths = 1; paths <= 16; paths++) {
		int r = fm_nh_range(paths);

		if (r < 0) {	/* each of 1..16 is odd x 2^s with odd <= 15 */
			printf("FAIL: no encoding for %u paths\n", paths);
			bad++;
			continue;
		}
		if (((2u * ((unsigned)r & 7u) + 1u) << ((unsigned)r >> 3)) != paths) {
			printf("FAIL: %u paths encode a different range\n", paths);
			bad++;
		}
	}
	if (fm_nh_range(17) != -1) {
		printf("FAIL: 17 paths has no exact encoding and must be refused\n");
		bad++;
	}

	if (bad) {
		printf("fib: %d checks failed\n", bad);
		return 1;
	}
	printf("fib: %u entries, LPM flattening (400k lookups) and ECMP ranges -- ok\n", ne);
	return 0;
}
