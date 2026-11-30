/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NOSaic's MAC aging on the FM6000, with the MAC table's sweeper
 * (datasheet 331496-002 5.11.9).
 *
 * A learned entry -- precedence 2, as L2AR writes it (l2ar.c) -- carries
 * one bit of age in TAG bit 0, "seen": learning writes it set. The sweeper's
 * timer 0 walks the whole table, one pass every aging/2 seconds, with two
 * rules:
 *
 *   rule 0  precedence 2, not seen  ->  precedence 0: the entry is gone
 *   rule 1  precedence 2, seen      ->  TAG bit 0 cleared
 *
 * and L2AR's refresh rule writes an unseen entry back seen on the next frame
 * from it. So an address is forgotten one to two passes -- half to all of the
 * aging time -- after its last frame, and each entry costs at most one
 * write-back per pass, not one per frame. Entries NOSaic installs itself
 * (precedence 3: MLAG's synced MACs, the multicast groups) match neither
 * rule and never age. Both rules match on the entry as it was read, so an
 * entry rule 0 forgets is not also rewritten by rule 1.
 *
 * The rule keys follow the MAC entry's layout (MAC_TABLE: Prec at 72-73,
 * TAG [107:96]) but for Prec's bit order, which the sweeper key swaps:
 * measured, a learned entry (Prec 2) has key bit 72 set and 73 clear --
 * rules written for the MAC entry's order never matched, and with the
 * swap a learned entry was marked unseen within a pass and forgotten the
 * next. TAG bit 0 at key bit 96 measured too. No rule reports: the hardware forgets on its own, and nosd
 * keeps no copy of the table to update.
 *
 * Rate: SWEEPER_CFG word 0, L2LookupPeriod0, is clock cycles per entry.
 * Measured: 256 gave 5.6 passes a second over the 65,536 entries, a clock
 * of about 94 MHz. Writing it is safe after DMA init (measured, the
 * pipeline kept forwarding); SWEEPER_CFG word 4, the CM monitor tick, is
 * the one that is not, and nothing here touches it.
 */
#include <string.h>

#include "aging.h"
#include "pci.h"

#define SWEEPER_CFG_0		0x01c048u	/* L2LookupPeriod0 */
#define SW_TIMER_CFG(t, w)	(0x00d000u + 2u * (t) + (w))
#define SW_CAM(r, h, w)		(0x00d080u + 8u * (r) + 4u * (h) + (w))	/* 16 rules x 2 halves x 4 */
#define SW_RAM(r, w)		(0x00d100u + 4u * (r) + (w))		/* 3 words */

#define SWEEP_HZ		94000000u	/* measured, above */
#define MAC_ENTRIES		65536u

#define K_PREC			72u
#define K_TAG			96u
#define PREC_LEARNED		2u
#define TAG_SEEN		1u		/* l2ar.c MA_TAG_SEEN */

static int g_aging = FM_AGING_DEFAULT;

uint32_t fm_aging_period(int seconds)
{
	uint64_t p;

	if (seconds <= 0)
		return 0;
	p = (uint64_t)seconds * SWEEP_HZ / 2u / MAC_ENTRIES;
	return p == 0 ? 1u : p > 0xffffffffu ? 0xffffffffu : (uint32_t)p;
}

static void emit(struct fm_aging_image *img, uint32_t a, uint32_t v)
{
	if (img->n < sizeof img->addr / sizeof img->addr[0]) {
		img->addr[img->n] = a;
		img->val[img->n] = v;
	}
	img->n++;
}

/* {KeyInvert, Key} over a 128-bit key: Prec == 2 and TAG bit 0 == seen */
static void rule_key(uint32_t w[8], int seen)
{
	uint64_t m[2] = { 0, 0 }, v[2] = { 0, 0 }, key, inv;
	unsigned h;

	/* Prec's two bits are swapped in the sweeper key: bit 72 is
	 * Prec[1], bit 73 Prec[0] (measured, below) */
	m[K_PREC / 64] |= 3ull << (K_PREC % 64);
	v[K_PREC / 64] |= (uint64_t)((PREC_LEARNED >> 1 & 1) | (PREC_LEARNED & 1) << 1) << (K_PREC % 64);
	m[K_TAG / 64] |= (uint64_t)TAG_SEEN << (K_TAG % 64);
	if (seen)
		v[K_TAG / 64] |= (uint64_t)TAG_SEEN << (K_TAG % 64);
	for (h = 0; h < 2; h++) {
		key = v[h] | ~m[h];
		inv = ~v[h] | ~m[h];
		w[4 * h] = (uint32_t)inv;
		w[4 * h + 1] = (uint32_t)(inv >> 32);
		w[4 * h + 2] = (uint32_t)key;
		w[4 * h + 3] = (uint32_t)(key >> 32);
	}
}

/* SWEEPER_RAM: field = field & Mask | Value; keep everything but what the
 * rule changes. [15:0] VGLORT [23:16] VDATA [35:24] VTAG [37:36] VPrec
 * [53:38] MGLORT [61:54] MDATA [73:62] MTAG [75:74] MPrec [83:76] DecDATA
 * [84] ReportMatch */
static void rule_ram(uint32_t w[3], unsigned mask_tag, unsigned mask_prec)
{
	uint64_t lo = 0;	/* bits 0..63 */
	uint32_t hi = 0;	/* bits 64..95 */

	lo |= 0xffffull << 38;				/* MaskGLORT */
	lo |= 0xffull << 54;				/* MaskDATA */
	lo |= (uint64_t)(mask_tag & 0x3u) << 62;	/* MaskTAG [63:62] */
	hi |= (mask_tag >> 2) & 0x3ffu;			/* MaskTAG [73:64] */
	hi |= (mask_prec & 3u) << (74 - 64);		/* MaskPrec */
	w[0] = (uint32_t)lo;
	w[1] = (uint32_t)(lo >> 32);
	w[2] = hi;
}

int fm_aging_build(struct fm_aging_image *img, int seconds)
{
	uint32_t k[8], r[3];
	unsigned rule, i;

	memset(img, 0, sizeof *img);
	/* stop the timer while its rules change */
	emit(img, SWEEPER_CFG_0, 0);
	for (rule = 0; rule < 16; rule++) {
		if (rule == 0) {
			rule_key(k, 0);
			rule_ram(r, 0xfffu, 0u);		/* Prec := 0, forgotten */
		} else if (rule == 1) {
			rule_key(k, 1);
			rule_ram(r, 0xfffu & ~TAG_SEEN, 3u);	/* seen := 0 */
		} else {
			memset(k, 0, sizeof k);			/* never matches */
			memset(r, 0, sizeof r);
		}
		for (i = 0; i < 8; i++)
			emit(img, SW_CAM(rule, i / 4, i % 4), k[i]);
		for (i = 0; i < 3; i++)
			emit(img, SW_RAM(rule, i), r[i]);
	}
	/* timer 0: the whole table, repeatedly; timer 1 off */
	emit(img, SW_TIMER_CFG(0, 0), 0);
	emit(img, SW_TIMER_CFG(0, 1), seconds > 0 ? 1u : 0u);	/* Enable */
	emit(img, SW_TIMER_CFG(1, 0), 0);
	emit(img, SW_TIMER_CFG(1, 1), 0);
	emit(img, SWEEPER_CFG_0, fm_aging_period(seconds));
	return img->n <= sizeof img->addr / sizeof img->addr[0] ? 0 : -1;
}

int fm_aging_set(struct fm6000 *d, int seconds, unsigned *written)
{
	static struct fm_aging_image img;
	unsigned i;
	int rv;

	if (seconds != 0 && (seconds < FM_AGING_MIN || seconds > FM_AGING_MAX))
		return FM_ERR;
	if (fm_aging_build(&img, seconds) != 0)
		return FM_ERR;
	for (i = 0; i < img.n; i++)
		if ((rv = fm_wr(d, img.addr[i], img.val[i])) != FM_OK)
			return rv;
	g_aging = seconds;
	if (written != NULL)
		*written = img.n;
	return FM_OK;
}

int fm_aging_get(void)
{
	return g_aging;
}
