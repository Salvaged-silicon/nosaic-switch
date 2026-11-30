/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_FFU_OWN_H
#define NOSAIC_FM6000_FFU_OWN_H

#include <stdint.h>

struct fm6000;

/* NOSaic's FFU scenario stage (the default; not with pipeline-capture), as a list of writes. */
struct fm_ffu_image {
	uint32_t addr[2048];
	uint32_t val[2048];
	unsigned n;
};

int fm_ffu_own_build(struct fm_ffu_image *img);
int fm_ffu_own_load(struct fm6000 *d, const struct fm_ffu_image *img, unsigned *written);

#endif
