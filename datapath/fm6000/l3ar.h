/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_L3AR_H
#define NOSAIC_FM6000_L3AR_H

#include <stdint.h>

struct fm6000;

/*
 * NOSaic's L3 action resolution (l3ar.c): the disposition of every frame,
 * written into ACTION_FLAGS[51:44] for L2 action resolution, and the
 * channels the later stages read. The board's pipeline.md, "NOSaic's L3AR
 * and L2AR: the design".
 */

/* The disposition class, ACTION_FLAGS[47:44]. */
enum fm_l3ar_class {
	FM_DISP_SWITCH = 0,	/* L2: switch it */
	FM_DISP_ROUTE = 1,	/* routed to a next hop */
	FM_DISP_RECEIVE = 2,	/* for the switch: to the CPU */
	FM_DISP_IP_EXCEPTION = 3,	/* TTL <= 1 routed, bad checksum: reason says */
	FM_DISP_IP_CONTROL = 4,	/* IP control plane: to the CPU */
	FM_DISP_DROP = 5,
	FM_DISP_CPU_DIRECTED = 6,	/* from the CPU, to its DGLORT */
	FM_DISP_CPU_SWITCHED = 7,	/* from the CPU, through the pipeline */
};
#define FM_DISP_SHIFT		44
#define FM_DISP_REASON_SHIFT	48

/* Reasons, ACTION_FLAGS[51:48], with the class. */
enum { FM_REASON_NONE = 0, FM_REASON_TTL = 1, FM_REASON_CHECKSUM = 2, FM_REASON_LINK_MCAST = 3 };

/* The L2 lookup command profiles l3ar.c writes and selects. */
enum { FM_L2L_SWITCH = 0, FM_L2L_NONE = 1 };

/* The L2F (DMASK) profiles, as dmask.c configures them. */
enum { FM_DMASK_FULL = 2, FM_DMASK_DEST_ONLY = 5 };

/* The CPU's receive GLORT (routed.c's receive next hop holds it too). */
#define FM_GLORT_CPU		0xff15u
#define FM_GLORT_FLOOD		0xfffeu	/* every front port */
#define FM_GLORT_FLOOD_ALL	0xffffu	/* every front port and the CPU */

/* SRC_PORT_ID4 bit 0: a routed port (written by fm_routed_port()). */
#define FM_SRC_ID4_ROUTED	0x01u

struct fm_l3ar_image {
	uint32_t addr[8192];
	uint32_t val[8192];
	unsigned n;
};

/* Build the program as an ordered list of register writes. */
int fm_l3ar_build(struct fm_l3ar_image *img);

/*
 * Routed MTU (l3ar.c): a forwarding next hop's TAG[1:0] is its egress
 * port's MTU class; the class's ALU46 operand profile (one per family)
 * holds the MTU, and a routed frame longer than it is punted to the CPU
 * (l2ar.c), whose kernel answers it. FM_MTU_NONE is a class's MTU until
 * it is given one: nothing exceeds it.
 */
#define FM_MTU_CLASSES		4u
#define FM_MTU_NONE		0xffffu
unsigned fm_l3ar_mtu_profile(unsigned cls, unsigned v6);
/* The class's two operand profiles for an MTU, as {address, 4 words} each. */
void fm_l3ar_mtu_words(unsigned cls, unsigned v6, unsigned mtu, uint32_t *addr, uint32_t w[4]);

/* Write it: profiles, then rule actions, then the CAMs. */
int fm_l3ar_load(struct fm6000 *d, const struct fm_l3ar_image *img, unsigned *written);

#endif /* NOSAIC_FM6000_L3AR_H */
