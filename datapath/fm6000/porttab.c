/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Per-port tables whose contents follow from what a port is.
 *
 * The chip has 76 logical ports. 52 are this board's front panel
 * (fm6000_alta_of); the others that carry traffic are 0 (the host side of
 * the scheduler), 1 (the CPU, GLORT 54) and 3 (the internal port, GLORT 53).
 * Calling those three plus the front panel the ACTIVE ports, a forwarding
 * chip holds:
 *
 *   PARSER_INIT_STATE    every port; front 0x61c70000, port 0 0x6b3f0000,
 *                        1 0x08ff0000, 3 0x00c70000, the rest 0 -- the
 *                        parser state each kind of port starts a frame in
 *   MAPPER_SRC_PORT      every port; front {0x02000000, 0x21} (a routed port
 *                        is given 0x49 by fm_routed_port()), port 0 {0, 0x40},
 *                        1 {0, 0x41}, 3 {0, 0x60}, the rest 0
 *   EACL_CAM2            every port: all ones (no egress ACL key restriction)
 *   MAPPER_QOS_PER_PORT_W4, _VPRI1, _VPRI2
 *                        active ports: 0, and the identity priority map
 *                        0x76543210 / 0xfedcba98
 *   MOD_MAP_DATA_W16E/F  active ports: 0x8100, the 802.1Q TPID
 *   MOD_DST_PORT_TAG     active; front and 3: 0x130, 1: 0x132, 0: 0x2
 *   MCAST_LOOPBACK_SUPPRESS  active: 0xffff0000 | the port's GLORT (0 on port 0)
 *   ERL_CFG_IFG          active: 0x14 (inter-frame gap)
 *   MOD_TX_PORT_TAG      front 0; ports 0 and 1: 2
 *   MOD_MIN_LENGTH       front and ports 1, 3: 0x40 (64-byte frames)
 *   MOD_TX_PAUSE_QUANTA  front: 0x03aa03aa
 *
 * Compared with a forwarding chip's state, 2026-11-29: every entry equal but
 * et1's MAPPER_SRC_PORT, which fm_routed_port() writes. ESCHED's per-port
 * CFG_1/CFG_2/DRR_CFG follow rules too, but ESCHED is written only through
 * PCIe and only at a particular moment, so they stay with esched.c.
 */
#include <stdint.h>

#include "pci.h"
#include "portmap.h"
#include "porttab.h"

#define PARSER_INIT_STATE(p)	(0x108000u + 2u * (p))
#define MAPPER_SRC_PORT(p)	(0x123000u + 2u * (p))
#define EACL_CAM2(p)		(0x006100u + 2u * (p))
#define QOS_VPRI1(p)		(0x123f00u + 2u * (p))
#define QOS_VPRI2(p)		(0x124000u + 2u * (p))
#define QOS_W4(p)		(0x124100u + 2u * (p))
#define MOD_W16E(p)		(0x15f000u + (p))
#define MOD_W16F(p)		(0x15f080u + (p))
#define MOD_TX_PORT_TAG(p)	(0x15f280u + (p))
#define MOD_DST_PORT_TAG(p)	(0x15f300u + (p))
#define MOD_TX_PAUSE_QUANTA(p)	(0x15f600u + (p))
#define MOD_MIN_LENGTH(p)	(0x15f680u + (p))
#define MCAST_LB_SUPPRESS(p)	(0x15f700u + (p))
#define ERL_CFG_IFG(p)		(0x117800u + (p))

#define PORTS	76u

static int front(unsigned p)
{
	unsigned fp;

	for (fp = 1; fp <= FM6000_FRONT_PORTS; fp++)
		if (fm6000_alta_of[fp] == p)
			return 1;
	return 0;
}

static int w2(struct fm6000 *d, uint32_t a, uint32_t v0, uint32_t v1, unsigned *n)
{
	int rv;

	/* Two-word entries commit on the last word: lowest first. */
	if ((rv = fm_wr(d, a, v0)) == FM_OK && (rv = fm_wr(d, a + 1, v1)) == FM_OK)
		*n += 2;
	return rv;
}

static int w1(struct fm6000 *d, uint32_t a, uint32_t v, unsigned *n)
{
	int rv = fm_wr(d, a, v);

	if (rv == FM_OK)
		(*n)++;
	return rv;
}

int fm_porttab_init(struct fm6000 *d, unsigned *written)
{
	unsigned p, n = 0;
	int rv = FM_OK;

	for (p = 0; p < PORTS && rv == FM_OK; p++) {
		int f = front(p);
		int active = f || p == 0 || p == 1 || p == 3;
		uint32_t st, sp0, sp1;

		st = f ? 0x61c70000u : p == 0 ? 0x6b3f0000u : p == 1 ? 0x08ff0000u :
		     p == 3 ? 0x00c70000u : 0;
		sp0 = f ? 0x02000000u : 0;
		sp1 = f ? 0x21u : p == 0 ? 0x40u : p == 1 ? 0x41u : p == 3 ? 0x60u : 0;
		if ((rv = w2(d, PARSER_INIT_STATE(p), st, 0, &n)) != FM_OK ||
		    (rv = w2(d, MAPPER_SRC_PORT(p), sp0, sp1, &n)) != FM_OK ||
		    (rv = w2(d, EACL_CAM2(p), 0xffffffffu, 0xffffffffu, &n)) != FM_OK)
			break;
		if (!active)
			continue;
		if ((rv = w2(d, QOS_W4(p), 0, 0, &n)) != FM_OK ||
		    (rv = w2(d, QOS_VPRI1(p), 0x76543210u, 0xfedcba98u, &n)) != FM_OK ||
		    (rv = w2(d, QOS_VPRI2(p), 0x76543210u, 0xfedcba98u, &n)) != FM_OK ||
		    (rv = w1(d, MOD_W16E(p), 0x8100u, &n)) != FM_OK ||
		    (rv = w1(d, MOD_W16F(p), 0x8100u, &n)) != FM_OK ||
		    (rv = w1(d, MOD_DST_PORT_TAG(p), p == 0 ? 0x2u : p == 1 ? 0x132u : 0x130u, &n)) != FM_OK ||
		    (rv = w1(d, MCAST_LB_SUPPRESS(p),
			     p == 0 ? 0xffffu : 0xffff0000u | fm6000_glort_of(p), &n)) != FM_OK ||
		    (rv = w1(d, ERL_CFG_IFG(p), 0x14u, &n)) != FM_OK)
			break;
		if ((f || p == 0 || p == 1) &&
		    (rv = w1(d, MOD_TX_PORT_TAG(p), f ? 0u : 2u, &n)) != FM_OK)
			break;
		if ((f || p == 1 || p == 3) &&
		    (rv = w1(d, MOD_MIN_LENGTH(p), 0x40u, &n)) != FM_OK)
			break;
		if (f && (rv = w1(d, MOD_TX_PAUSE_QUANTA(p), 0x03aa03aau, &n)) != FM_OK)
			break;
	}
	if (written != NULL)
		*written = n;
	return rv;
}
