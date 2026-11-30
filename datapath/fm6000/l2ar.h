/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_L2AR_H
#define NOSAIC_FM6000_L2AR_H

#include <stdint.h>

struct fm6000;

/*
 * NOSaic's L2 action resolution (l2ar.c): the final disposition of every
 * frame from the class L3AR left in ACTION_FLAGS[51:44] (l3ar.h) and what
 * only L2AR sees -- the MAC-table results, the mapper's MAC classes, the
 * source port. The board's pipeline.md, "NOSaic's L3AR and L2AR".
 */

/* The learning rule: precedence set and index. fm_port_learning() admits a
 * switch port into it through its SMASK. */
#define FM_L2AR_LEARN_SET	2u
#define FM_L2AR_LEARN_RULE	0u
#define FM_L2AR_REFRESH_RULE	1u

struct fm_l2ar_image {
	uint32_t addr[32768];
	uint32_t val[32768];
	unsigned n;
};

/* Build the program; learn_ports is the 76-bit set of ports the learning
 * rule admits (bit p: physical port p). */
int fm_l2ar_build(struct fm_l2ar_image *img, const uint32_t learn_ports[3]);

int fm_l2ar_load(struct fm6000 *d, const struct fm_l2ar_image *img, unsigned *written);

/* The learning rule's CAM for a port set, as fm_l2ar_build() writes it:
 * all six segments (24 words, lowest first) from fm_l2ar_learn_cam_addr().
 * Rewriting it changes which ports learn and nothing else. */
void fm_l2ar_learn_cam(const uint32_t learn_ports[3], uint32_t w[24]);
uint32_t fm_l2ar_learn_cam_addr(void);
void fm_l2ar_refresh_cam(const uint32_t learn_ports[3], uint32_t w[24]);
uint32_t fm_l2ar_refresh_cam_addr(void);

#endif /* NOSAIC_FM6000_L2AR_H */
