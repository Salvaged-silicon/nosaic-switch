/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_ESCHED_OWN_H
#define NOSAIC_FM6000_ESCHED_OWN_H

#include <stdint.h>

struct fm6000;

struct fm_esched_image {
	uint32_t addr[2048];
	uint32_t val[2048];
	unsigned n;
};

int fm_esched_own_build(struct fm_esched_image *img);
int fm_esched_own_load(struct fm6000 *d, const struct fm_esched_image *img, unsigned *written);

#endif
