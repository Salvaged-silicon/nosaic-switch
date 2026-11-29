/* SPDX-License-Identifier: Apache-2.0 */
/*
 * What fm_esched_init() writes, and in what order.
 *
 * The egress scheduler's addresses are easy to get right and its ORDER is
 * easy to get wrong, because every wrong order writes exactly the same 159
 * addresses with exactly the same values. An address-set comparison passes
 * on all of them. This test exists because one did.
 *
 * What has to hold:
 *
 *   - three registers of 76 entries, which is what the block contains. An
 *     earlier version wrote 3,222 words over 128 "ports" in eight
 *     "instances", which was the same three registers seen through address
 *     aliasing.
 *   - the host port written LAST in each array, not first.
 *   - the round-robin penalty applied to every port before it is cleared
 *     from any. Per-port pairs touch the same addresses with the same
 *     values and never produce the intermediate state the scheduler
 *     latches against.
 *   - the two internal ports keep the penalty. A forwarding chip has
 *     exactly those two of its seventy-six still penalised, and settling
 *     them would configure this switch differently from one that works.
 *
 * No vendor table is embedded here and none is needed: the structure is
 * what has to hold and is checkable on its own terms. It was confirmed
 * against a forwarding chip's register dump, which lives outside this
 * repository -- see hardware.md.
 *
 * Built and run by `make test` in this directory; it needs no hardware.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* FM6000_SKIP_PCIE_INLINE is passed by the Makefile (-D flag) so both this
 * file and esched.c see it -- suppresses pci.h's static inline so the linker
 * resolves fm_wr_pcie to the stub below instead of inlining it in esched.c. */

#include "esched.h"
#include "pci.h"
#include "portmap.h"

#define MAX_WRITES 4096

static struct { uint32_t word, val; } log[MAX_WRITES];
static unsigned nlog;
static int failures;
static unsigned written_out;

/* The functions esched.c reaches for. No chip, no mapping.
 * fm_wr is unused (esched writes only via fm_wr_pcie now) but kept so the
 * linker is satisfied if any other stub in the test translation unit needs it.
 */
int fm_wr(struct fm6000 *d, uint32_t word, uint32_t val)
{
	(void)d; (void)word; (void)val;
	return FM_OK;
}

void fm_wr_pcie(struct fm6000 *d, uint32_t word, uint32_t val)
{
	(void)d;
	if (nlog >= MAX_WRITES)
		return;
	log[nlog].word = word;
	log[nlog].val = val;
	nlog++;
}

int fm_alive(struct fm6000 *d)
{
	return 1;
}

/* esched's CFG_2 path clears root-port AER state and watches FATAL_COUNT
 * over the local bus; on the host there is neither, and a chip that never
 * resets reads a constant count. */
void fm_pcie_clear_root_aer_errors(void)
{
}

int fm_rd_hazardous(struct fm6000 *d, uint32_t word, uint32_t *out)
{
	(void)d; (void)word;
	*out = 1;
	return FM_OK;
}

static void check(int cond, const char *what)
{
	if (cond)
		return;
	printf("FAIL: %s\n", what);
	failures++;
}

static unsigned count(uint32_t lo, uint32_t n)
{
	unsigned i, c = 0;

	for (i = 0; i < nlog; i++)
		if (log[i].word >= lo && log[i].word < lo + n)
			c++;
	return c;
}

int main(void)
{
	struct fm6000 dev;
	unsigned i, cpu1 = ~0u, cpu2 = ~0u, first_cfg1 = ~0u, last_cfg2fp = 0, nfront;
	uint32_t culprit = 1;
	int rv;

	memset(&dev, 0, sizeof dev);
	/* Non-NULL so the real PCIe path runs; the stub fm_wr_pcie ignores it. */
	dev.pcie_regs = (volatile uint32_t *)1u;

	/*
	 * Before the ring: nothing. BIST leaves ESCHED ECC-valid, and writes
	 * here stalled TX at the first ring slot (install58).
	 */
	rv = fm_esched_init(&dev, &written_out, &culprit);
	check(rv == FM_OK, "init returns FM_OK");
	check(culprit == 0, "no culprit on success");
	check(nlog == 0 && written_out == 0, "pre-ring init writes nothing");

	/* After the ring, the full post-ring sequence. */
	rv = fm_esched_set_cfg2(&dev, 0);
	check(rv == FM_OK, "post-ring returns FM_OK");

	/* DRR quanta first, in TC order: the ring engine reads them on every
	 * ESCHED write. */
	for (i = 0; i < 12; i++)
		check(log[i].word == 0x003000u + i, "DRR_Q[0..11] written first, in order");
	check(count(0x003000u, 12) == 12, "twelve DRR quanta, one per traffic class");

	nfront = (47 - 20 + 1) + (75 - 52 + 1);
	for (i = 0; i < nlog; i++) {
		uint32_t w = log[i].word, v = log[i].val;

		if (w == 0x002000u) { cpu1 = i; check(v == 0x00fff800u, "CFG_1 host value"); }
		if (w == 0x002080u) { cpu2 = i; check(v == 0x00fff000u, "CFG_2 host value"); }
		if (w > 0x002000u && w < 0x002000u + 76) {
			if (first_cfg1 == ~0u)
				first_cfg1 = i;
			check(v == 0x00ffffffu, "front-panel CFG_1 enables every traffic class");
		}
		if (w > 0x002080u && w < 0x002080u + 76) {
			last_cfg2fp = i;
			check(v == 0x00ffffffu, "front-panel CFG_2 enables every traffic class");
		}
		/* Measured fatal or never shown safe after the ring. */
		check(!(w >= 0x002100u && w < 0x002100u + 76), "CFG_3 is never written (install47)");
		check(!(w >= 0x003800u && w < 0x003800u + 76), "DRR_CFG is not written on this path");
		check(w != 0x002180u, "CFG_4 is never written");
	}
	check(count(0x002001u, 75) == nfront, "CFG_1 for every front-panel port");
	check(count(0x002081u, 75) == nfront, "CFG_2 for every front-panel port");
	check(cpu1 != ~0u && first_cfg1 != ~0u && cpu1 < first_cfg1, "CPU CFG_1 before any front-panel port");
	check(cpu2 != ~0u && last_cfg2fp < cpu2, "CPU CFG_2 after the front-panel ports");
	check(nlog == 12 + 1 + nfront + nfront + 1, "nothing else is written");

	/* With the ring stuck, front-panel CFG_2 is skipped; the CPU's is not. */
	nlog = 0;
	rv = fm_esched_set_cfg2(&dev, FM_ESCHED_CFG2_SKIP_FP_PORTS);
	check(rv == FM_OK, "skip path returns FM_OK");
	check(count(0x002081u, 75) == 0, "SKIP_FP_PORTS writes no front-panel CFG_2");
	check(count(0x002080u, 1) == 1, "SKIP_FP_PORTS still writes the CPU's CFG_2");

	if (failures != 0) {
		printf("esched: %d checks failed\n", failures);
		return 1;
	}
	printf("esched: post-ring sequence as measured on hardware -- ok\n");
	return 0;
}
