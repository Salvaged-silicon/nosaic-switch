/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Two small tables of our own pipeline's (the capture's under
 * /mnt/flash/pipeline-capture).
 *
 * POLICER_QOS_MAP1 (16) / MAP2 (64) give the tri-color mark-down of a
 * policed frame's QoS (5.12): First and Second, the first- and second-order
 * marked-down values L2AR may choose between. NOSaic configures no policer
 * and its L2AR passes QoS through, so nothing is marked down: both values
 * are the index itself.
 *
 * HASH_LAYER2_FUNC_PROFILE (16) says how each L2 hash profile computes its
 * two rotations -- the hash LAG filtering bins on (5.14.4). Every profile
 * computes both from the key (ComputeRotA/B), with no constant, permutation
 * table or randomisation: this board has no LAGs, and a LAG wants a hash
 * that follows the frame, nothing more.
 */
#include "pci.h"
#include "qos_own.h"

#define QOS_MAP1(i)		(0x13c400u + (i))	/* [3:0] First [7:4] Second */
#define QOS_MAP2(i)		(0x13c440u + (i))	/* [7:0] First [15:8] Second */
#define HASH_L2_FUNC(i)		(0x00b080u + (i))
#define FUNC_COMPUTE_ROT_AB	(1u << 22 | 1u << 23)

int fm_qos_own_init(struct fm6000 *d, unsigned *written)
{
	unsigned i, n = 0;
	int rv;

	for (i = 0; i < 16; i++, n++)
		if ((rv = fm_wr(d, QOS_MAP1(i), i | i << 4)) != FM_OK)
			return rv;
	for (i = 0; i < 64; i++, n++)
		if ((rv = fm_wr(d, QOS_MAP2(i), i | i << 8)) != FM_OK)
			return rv;
	for (i = 0; i < 16; i++, n++)
		if ((rv = fm_wr(d, HASH_L2_FUNC(i), FUNC_COMPUTE_ROT_AB)) != FM_OK)
			return rv;
	*written = n;
	return FM_OK;
}
