/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_DMASK_H
#define NOSAIC_FM6000_DMASK_H

struct fm6000;

/* The destination-mask pipeline's tables -- GLORT map, L2 filtering profiles
 * and tables -- generated from the port map (dmask.c). */
int fm_dmask_init(struct fm6000 *d, unsigned *written);

#endif /* NOSAIC_FM6000_DMASK_H */
