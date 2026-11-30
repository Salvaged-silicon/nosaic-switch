/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Blocks this board does not use, written so they do nothing.
 *
 *   CRM_COMMAND, _REGISTER, _PERIOD, _PARAM   zero: the counter rate monitor
 *                                       has no commands
 *   L2AR_ACTION_MIRROR                  zero: no rule mirrors (all four
 *                                       mirrors, every rule)
 *   L2AR precedence set 7               every rule unable to match (a TCAM
 *                                       bit with Key = KeyInvert = 0 matches
 *                                       nothing), no DMASK key, no action:
 *                                       the set is left for mirror sessions,
 *                                       of which this board has none
 *   L2AR_ACTION_STATS_IDX5AB, _16A      zero: the statistics index profile
 *                                       of every rule is profile 0
 *   EACL_CAM1                           every bit don't-care (Key =
 *                                       KeyInvert = 1): egress ACL keys
 *                                       restrict nothing
 *   STATS_AR_IDX_CAM, _IDX_RAM,         zero: no statistics rule matches,
 *   _FLAGS_CAM1, _FLAGS_CAM2 (and its   so nothing is counted in the stats
 *   polarity/value), the length
 *   comparators, BANK_CFG1/2
 *                                       banks -- nothing here reads them;
 *                                       port counters, when NOSaic has
 *                                       them, are a design of their own
 *   L2AR_IM, L3AR_IM,                   all ones: these interrupts are
 *   CM_PORT_TXMP_ABOVE_IM, _BELOW_IM    masked; nothing here services them
 *
 * Compared with a forwarding chip's state, 2026-11-29: every address equal
 * but precedence set 7, whose 64 rules there are per-port mirror templates
 * with an empty source-port set -- unable to match, as ours are -- checked
 * equivalent in an L2AR simulator (the board's hardware.md).
 */
#include "inert.h"
#include "pci.h"

#define CRM_COMMAND		0x01f080u	/* 64 x 2 */
#define CRM_REGISTER		0x01f100u	/* 64 x 2 */
#define CRM_PERIOD		0x01f180u	/* 64 x 2 */
#define CRM_PARAM		0x01f200u	/* 64 x 1 */
#define L2AR_CAM(s)		(0x140000u + 0x800u * (s))	/* 64 rules x 0x20 */
#define L2AR_CAM_DMASK(s)	(0x144000u + 0x200u * (s))	/* 64 rules x 8 */
#define L2AR_RAM(s)		(0x145400u + 0x80u * (s))	/* 64 rules x 2 */
#define L2AR_ACTION_MIRROR	0x146400u	/* 4 x 128 */
#define L2AR_ACTION_STATS_IDX5AB 0x146a80u	/* 128 */
#define L2AR_ACTION_STATS_IDX16A 0x146c80u	/* 128 */
#define L2AR_IM			0x147140u	/* 8 x 2 */
#define L3AR_IM			0x012148u	/* 5 */
#define CM_TXMP_ABOVE_IM	0x022080u	/* 12 x 3, stride 4 */
#define CM_TXMP_BELOW_IM	0x0220c0u	/* 12 x 3, stride 4 */
#define EACL_CAM1		0x006000u	/* 64 x 3, stride 4 */
#define STATS_AR_IDX_CAM	0x018000u	/* 6 x 32 x 2 x 4 */
#define STATS_AR_IDX_RAM	0x018800u	/* 6 x 32 */
#define STATS_AR_FLAGS_CAM	0x018a00u	/* CAM1 64 x 2 x 4, then CAM2 90 x 4 */
#define STATS_AR_FLAGS_CAM2_POLVAL 0x018e00u	/* CAM2 POLARITY [0..2], VALUE [4..6] */
#define STATS_AR_LEN_BANK_CFG	0x018f80u	/* RX/TX_LENGTH_COMPARE, BANK_CFG1/2, 16 each */

static int fill(struct fm6000 *d, uint32_t base, unsigned n, uint32_t v, unsigned *count)
{
	unsigned i;
	int rv;

	for (i = 0; i < n; i++) {
		if ((rv = fm_wr(d, base + i, v)) != FM_OK)
			return rv;
		(*count)++;
	}
	return FM_OK;
}

/* n entries of `width` words at `stride`, each word v[k] */
static int table(struct fm6000 *d, uint32_t base, unsigned n, unsigned stride, unsigned width,
		 const uint32_t *v, unsigned *count)
{
	unsigned i, k;
	int rv;

	for (i = 0; i < n; i++)
		for (k = 0; k < width; k++) {
			if ((rv = fm_wr(d, base + stride * i + k, v[k])) != FM_OK)
				return rv;
			(*count)++;
		}
	return FM_OK;
}

int fm_inert_init(struct fm6000 *d, unsigned *written)
{
	static const uint32_t ones3[3] = { 0xffffffffu, 0xffffffffu, 0xffffffffu };
	/* EACL_CAM1 KeyInvert[37:0] and Key[75:38], all set */
	static const uint32_t dontcare[3] = { 0xffffffffu, 0xffffffffu, 0x00000fffu };
	unsigned n = 0;
	int rv;

	*written = 0;
	if ((rv = fill(d, CRM_COMMAND, 128, 0, &n)) != FM_OK ||
	    (rv = fill(d, CRM_REGISTER, 128, 0, &n)) != FM_OK ||
	    (rv = fill(d, CRM_PERIOD, 128, 0, &n)) != FM_OK ||
	    (rv = fill(d, CRM_PARAM, 64, 0, &n)) != FM_OK ||
	    (rv = fill(d, L2AR_ACTION_MIRROR, 512, 0, &n)) != FM_OK ||
	    (rv = fill(d, L2AR_ACTION_STATS_IDX5AB, 128, 0, &n)) != FM_OK ||
	    (rv = fill(d, L2AR_ACTION_STATS_IDX16A, 128, 0, &n)) != FM_OK ||
	    /* Set 7: every word of every rule zero -- the CAM's six key
	     * segments (each four words, KeyInvert then Key), its DMASK key,
	     * its action. Words in each block are written in order, so a
	     * multi-word entry commits complete. */
	    (rv = fill(d, L2AR_RAM(7), 128, 0, &n)) != FM_OK ||
	    (rv = fill(d, L2AR_CAM_DMASK(7), 0x200, 0, &n)) != FM_OK ||
	    (rv = fill(d, L2AR_CAM(7), 0x800, 0, &n)) != FM_OK ||
	    (rv = table(d, EACL_CAM1, 64, 4, 3, dontcare, &n)) != FM_OK ||
	    /* the index values before the CAMs that select them */
	    (rv = fill(d, STATS_AR_IDX_RAM, 0xc0, 0, &n)) != FM_OK ||
	    (rv = fill(d, STATS_AR_IDX_CAM, 0x600, 0, &n)) != FM_OK ||
	    (rv = fill(d, STATS_AR_FLAGS_CAM, 0x200 + 0x168, 0, &n)) != FM_OK ||
	    /* CAM2's polarity then its value (3 words each), and the
	     * length comparators and bank configuration: no bank counts */
	    (rv = fill(d, STATS_AR_FLAGS_CAM2_POLVAL, 8, 0, &n)) != FM_OK ||
	    (rv = fill(d, STATS_AR_LEN_BANK_CFG, 0x40, 0, &n)) != FM_OK ||
	    (rv = fill(d, L2AR_IM, 16, 0xffffffffu, &n)) != FM_OK ||
	    (rv = fill(d, L3AR_IM, 5, 0xffffffffu, &n)) != FM_OK ||
	    (rv = table(d, CM_TXMP_ABOVE_IM, 12, 4, 3, ones3, &n)) != FM_OK ||
	    (rv = table(d, CM_TXMP_BELOW_IM, 12, 4, 3, ones3, &n)) != FM_OK)
		return rv;
	*written = n;
	return FM_OK;
}
