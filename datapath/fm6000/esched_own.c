/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NOSaic's egress scheduler configuration (with our own pipeline; the
 * capture's under /mnt/flash/pipeline-capture).
 *
 * Every port schedules its twelve traffic classes by strict priority, all
 * of them enabled, one priority set and one group (boundaries 4095), no
 * DRR (quanta 0) -- the CPU port included: NOSaic does not sort the CPU's
 * traffic into classes with shares, so the higher class simply goes first.
 * The internal ports 1 and 3 carry an IFG penalty of 20 in DRR_CFG.
 *
 *   ESCHED_CFG_1  [11:0] prioritySetBoundary [23:12] tcGroupBoundary
 *   ESCHED_CFG_2  [11:0] strictPriority      [23:12] tcEnable
 *   ESCHED_DRR_CFG [11:0] zeroLength [23:12] groupBoundary [31:24] ifgPenalty
 *   ESCHED_DRR_Q   per port 12 quanta at 0x3000 + 16 p + tc
 *
 * The ports written are the ones the chip schedules: the CPU (0), the
 * front ports (20-47, 52-75) and, for DRR_CFG, the ring-internal 1 and 3.
 * The other ports' entries stay as memfill left them.
 *
 * ⚠ This block is writable only over BAR0 (the local bus faults on any
 * address in 0x002000-0x003fff), and DRR_Q and DRR_CFG only once the
 * scheduler ring circulates (esched.c): the image is loaded after the
 * replay, where the capture's own writes to the same registers worked.
 * DRR quanta first, as the ring engine reads them.
 */
#include <string.h>

#include "esched_own.h"
#include "pci.h"

#define CFG_1(p)	(0x002000u + (p))
#define CFG_2(p)	(0x002080u + (p))
#define DRR_Q(p, tc)	(0x003000u + 16u * (p) + (tc))
#define DRR_CFG(p)	(0x003800u + (p))

#define ALL_TC		0xfffu
#define ONE_SET		0xfffu		/* boundary past the last class */

static void emit(struct fm_esched_image *img, uint32_t a, uint32_t v)
{
	if (img->n < sizeof img->addr / sizeof img->addr[0]) {
		img->addr[img->n] = a;
		img->val[img->n] = v;
	}
	img->n++;
}

static int scheduled(unsigned p)
{
	return p == 0 || (p >= 20 && p <= 47) || (p >= 52 && p <= 75);
}

int fm_esched_own_build(struct fm_esched_image *img)
{
	unsigned p, tc;

	memset(img, 0, sizeof *img);
	for (p = 0; p < 76; p++)
		if (scheduled(p))
			for (tc = 0; tc < 12; tc++)
				emit(img, DRR_Q(p, tc), 0);
	for (p = 0; p < 76; p++)
		if (scheduled(p) || p == 1 || p == 3)
			emit(img, DRR_CFG(p), ONE_SET | ONE_SET << 12 | (p == 1 || p == 3 ? 20u << 24 : 0));
	for (p = 0; p < 76; p++)
		if (scheduled(p))
			emit(img, CFG_1(p), ONE_SET | ONE_SET << 12);
	for (p = 0; p < 76; p++)
		if (scheduled(p))
			emit(img, CFG_2(p), ALL_TC | ALL_TC << 12);
	return img->n <= sizeof img->addr / sizeof img->addr[0] ? 0 : -1;
}

int fm_esched_own_load(struct fm6000 *d, const struct fm_esched_image *img, unsigned *written)
{
	unsigned i;
	int rv;

	for (i = 0; i < img->n; i++)
		if ((rv = fm_wr(d, img->addr[i], img->val[i])) != FM_OK)
			return rv;
	if (written != NULL)
		*written = img->n;
	return FM_OK;
}
