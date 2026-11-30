/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_AGING_H
#define NOSAIC_FM6000_AGING_H

#include <stdint.h>

struct fm6000;

#define FM_AGING_DEFAULT	300	/* seconds, 802.1D's */
#define FM_AGING_MIN		10
#define FM_AGING_MAX		1000000

/* NOSaic's MAC aging (aging.c), as a list of writes. */
struct fm_aging_image {
	uint32_t addr[512];
	uint32_t val[512];
	unsigned n;
};

/* The sweep period for an aging time: one pass every seconds/2, 0 for never. */
uint32_t fm_aging_period(int seconds);
int fm_aging_build(struct fm_aging_image *img, int seconds);
/* Program the sweeper for seconds (0 never; FM_AGING_MIN..MAX otherwise)
 * and remember it. */
int fm_aging_set(struct fm6000 *d, int seconds, unsigned *written);
int fm_aging_get(void);

#endif
