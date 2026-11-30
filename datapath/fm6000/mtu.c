/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Routed MTU classes (with our own pipeline, l3ar.c).
 *
 * A forwarding next hop carries its egress port's MTU class in TAG[1:0];
 * the class's two ALU46 operand profiles hold its MTU (IPv4, and IPv6 less
 * its header), and a routed frame longer than that is punted to the CPU,
 * whose kernel answers it with "fragmentation needed" / "packet too big".
 *
 * Four classes, given out to MTUs as next hops need them and kept for the
 * life of the datapath. A fifth distinct MTU takes the class with the
 * largest MTU not above it (so a frame is punted early rather than sent
 * too long), or the smallest if all are above. A port's MTU is what its
 * MAC accepts (sock.c port.mtu, MAC_CFG RxMaxFrameLength less 20).
 */
#include <pthread.h>
#include <stdlib.h>

#include "l3ar.h"
#include "mtu.h"
#include "pci.h"
#include "regs.h"
#include "replay.h"
#include "serdes.h"

#define PORT_MTU_OVERHEAD	20u	/* sock.c: RxMaxFrameLength = MTU + 20 */

static unsigned g_class_mtu[FM_MTU_CLASSES];	/* 0: free */
static pthread_mutex_t g_mtu_lock = PTHREAD_MUTEX_INITIALIZER;

unsigned fm_port_mtu_read(struct fm6000 *d, int front_port)
{
	const struct fm_port *p = fm_port_lookup(front_port);
	uint32_t w;

	if (p == NULL || d == NULL ||
	    fm_rd(d, FM6000_EPL_LANE(p->epl, p->lane) + FM6000_EPL_MAC_CFG + 2u, &w) != FM_OK)
		return 0;
	return (w & 0xffffu) > PORT_MTU_OVERHEAD ? (w & 0xffffu) - PORT_MTU_OVERHEAD : 0;
}

static int program(struct fm6000 *d, unsigned cls, unsigned mtu)
{
	unsigned v6, k;
	int rv;

	pthread_mutex_lock(&fm_cfg_lock);
	for (v6 = 0; v6 < 2; v6++) {
		uint32_t a, w[4];

		fm_l3ar_mtu_words(cls, v6, mtu, &a, w);
		for (k = 0; k < 4; k++)		/* every word, in order */
			if ((rv = fm_wr(d, a + k, w[k])) != FM_OK) {
				pthread_mutex_unlock(&fm_cfg_lock);
				return rv;
			}
	}
	pthread_mutex_unlock(&fm_cfg_lock);
	return FM_OK;
}

unsigned fm_mtu_class(struct fm6000 *d, unsigned mtu)
{
	unsigned c, best = FM_MTU_CLASSES, low = 0;

	if (!fm_pipeline_nosaic)
		return 0;		/* the capture's L3AR reads the tag its own way */
	if (mtu == 0)
		mtu = FM_MTU_NONE;	/* not known: no check */
	pthread_mutex_lock(&g_mtu_lock);
	for (c = 0; c < FM_MTU_CLASSES; c++)
		if (g_class_mtu[c] == mtu)
			goto out;
	for (c = 0; c < FM_MTU_CLASSES; c++)
		if (g_class_mtu[c] == 0) {
			if (program(d, c, mtu) == FM_OK)
				g_class_mtu[c] = mtu;
			goto out;
		}
	/* all four taken: the largest not above, else the smallest */
	for (c = 0; c < FM_MTU_CLASSES; c++) {
		if (g_class_mtu[c] <= mtu && (best == FM_MTU_CLASSES || g_class_mtu[c] > g_class_mtu[best]))
			best = c;
		if (g_class_mtu[c] < g_class_mtu[low])
			low = c;
	}
	c = best != FM_MTU_CLASSES ? best : low;
out:
	pthread_mutex_unlock(&g_mtu_lock);
	return c;
}

unsigned fm_mtu_class_mtu(unsigned cls)
{
	return cls < FM_MTU_CLASSES ? g_class_mtu[cls] : 0;
}
