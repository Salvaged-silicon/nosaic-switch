/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_RING_OWN_H
#define NOSAIC_FM6000_RING_OWN_H

#include <stdint.h>

#define FM_RING_MAX	256u

/* The cold boot's segment-scheduler ring set-up, in order (ring_own.c). */
struct fm_ring_image {
	uint32_t addr[FM_RING_MAX];
	uint32_t val[FM_RING_MAX];
	unsigned n;
};

void fm_ring_own_build(struct fm_ring_image *r);

#endif
