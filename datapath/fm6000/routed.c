/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Routed front-panel ports, the router MAC, and punting connected subnets to
 * the CPU.
 *
 * ⚠ EVERY MULTI-WORD ENTRY HERE IS WRITTEN IN FULL, LOWEST WORD FIRST. The
 * chip stages the words of a table entry in one shared register and commits
 * on the last one. A lone write to word 1 commits word 1 together with
 * whatever some other entry last staged as word 0 -- which is how
 * MAPPER_SRC_PORT[20] once acquired 0x00010000 and how a polarity "fix" to
 * SERDES_TX_CFG appeared not to work. [hardware-confirmed 2026-11-29]
 *
 * Register addresses and field positions are from the FM6000 register map;
 * the values are what a forwarding chip holds for a routed port, read back
 * from one, and each is explained where it is written.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "pci.h"
#include "portmap.h"
#include "l2ar.h"
#include "l3ar.h"
#include "replay.h"
#include "routed.h"

/* Table bases (word addresses) and strides. */
#define PARSER_INIT_FIELDS(p)	(0x108200u + 4u * (p))		/* [p][0], 2 words */
#define L2L_IVID1(v)		(0x034000u + 2u * (v))		/* 2 words */
#define L2L_EVID1(v)		(0x032000u + 2u * (v))		/* 2 words */
#define MAPPER_VID1(v)		(0x121000u + (v))
#define MAPPER_VID2(v)		(0x122000u + (v))
#define MAPPER_SRC_PORT(p)	(0x123000u + 2u * (p))		/* 2 words */
#define MAPPER_DMAC_CAM1(i)	(0x123100u + 4u * (i))		/* 3 words */
#define L2F_4K(t, v)		(0x180000u + 0x4000u * (t) + 4u * (v))	/* 3 words */
#define L2F_256(t, i)		(0x1a0000u + 0x400u * (t) + 4u * (i))	/* 3 words */
#define MOD_VLAN1_TX_TAGGED(v)	(0x150000u + 4u * (v))		/* 3 words */
#define MOD_DST_PORT_TAG(p)	(0x15f300u + (p))

#define BST_SLICE		3u	/* the IPv4 unicast FIB */
#define BST_ROOT		15u	/* its one valid root key */
#define BST_KEY(s, part, i)	(0x308000u + 0x10000u * (s) + 0x400u * (part) + (i))
#define BST_ACTION(s, part, i)	(0x300000u + 0x10000u * (s) + 0x800u * (part) + 2u * (i))
#define BST_ROOT_KEYS(s, r)	(0x30c080u + 0x10000u * (s) + 2u * (r))
#define FFU_ATOMIC_APPLY	0x3f0000u
#define FFU_ATOMIC_BST		0x2u

#define BST_ENTRIES		1024u
#define BST_ACT_ROUTE		(1u << 14)	/* w1: Route */
#define BST_ACT_PREC(w1)	(((w1) >> 15) & 7u)
#define BST_ACT_LPM(w0)		((w0) >> 24)
#define BST_PLACEHOLDER_W0	0x00700000u	/* what an unused slot holds */

#define CPU_PORT		0u

static int wr_n(struct fm6000 *d, uint32_t a, const uint32_t *v, unsigned n)
{
	unsigned w;
	int rv = FM_OK;

	for (w = 0; w < n && rv == FM_OK; w++)
		rv = fm_wr(d, a + w, v[w]);
	return rv;
}

static void portbit(uint32_t m[3], unsigned p)
{
	m[p / 32u] |= 1u << (p % 32u);
}

int fm_routed_port(struct fm6000 *d, const struct fm_routed_port *rp)
{
	uint32_t m[3] = { 0, 0, 0 }, v[3];
	unsigned t;
	int rv;

	if (rp->hwport >= 76u || rp->vlan == 0 || rp->vlan >= 4096u ||
	    rp->glort > 0xffu)
		return FM_ERR;

	/* Parser defaults for the port: default VLAN in [31:16], and the source
	 * GLORT -- in [7:0] of word 0 with 0x100 above it, and again in
	 * [31:16] of word 1 with 1 below it. Every port of a forwarding chip
	 * reads this shape; only the VLAN and GLORT vary. */
	v[0] = (rp->vlan << 16) | 0x100u | rp->glort;
	v[1] = (rp->glort << 16) | 1u;
	if ((rv = wr_n(d, PARSER_INIT_FIELDS(rp->hwport), v, 2)) != FM_OK)
		return rv;

	/* Source-port mapper entry for a routed port, as et1 holds it; with
	 * NOSaic's own L3AR, SRC_PORT_ID4 bit 0 marks the port routed. */
	v[0] = fm_pipeline_nosaic ? 0x02000000u | (uint32_t)FM_SRC_ID4_ROUTED << 24 : 0x02000000u;
	v[1] = 0x00000049u;
	if ((rv = wr_n(d, MAPPER_SRC_PORT(rp->hwport), v, 2)) != FM_OK)
		return rv;

	/* The VLAN: ingress and egress VID entries flagged routed (bit 25), the
	 * egress one with bit 14 as well; the mapper's VID profile. */
	v[0] = 0x02000000u | rp->vlan;
	v[1] = 0;
	if ((rv = wr_n(d, L2L_IVID1(rp->vlan), v, 2)) != FM_OK)
		return rv;
	v[0] = 0x02004000u | rp->vlan;
	if ((rv = wr_n(d, L2L_EVID1(rp->vlan), v, 2)) != FM_OK)
		return rv;
	if ((rv = fm_wr(d, MAPPER_VID1(rp->vlan), 0x00010000u)) != FM_OK ||
	    (rv = fm_wr(d, MAPPER_VID2(rp->vlan), 0x0000001bu)) != FM_OK)
		return rv;

	/* Membership: the CPU and this port, in the flood (3) and egress (4)
	 * masks; forwarding state (5) open for every port. */
	portbit(m, CPU_PORT);
	portbit(m, rp->hwport);
	if ((rv = wr_n(d, L2F_4K(3, rp->vlan), m, 3)) != FM_OK ||
	    (rv = wr_n(d, L2F_4K(4, rp->vlan), m, 3)) != FM_OK)
		return rv;
	v[0] = v[1] = v[2] = 0xffffffffu;
	if ((rv = wr_n(d, L2F_4K(5, rp->vlan), v, 3)) != FM_OK)
		return rv;

	/* Egress tagging: only the CPU receives the VLAN tag. */
	v[0] = 1u << CPU_PORT;
	v[1] = v[2] = 0;
	if ((rv = wr_n(d, MOD_VLAN1_TX_TAGGED(rp->vlan), v, 3)) != FM_OK)
		return rv;
	if ((rv = fm_wr(d, MOD_DST_PORT_TAG(rp->hwport), 0x130u)) != FM_OK)
		return rv;

	/* A routed port does not learn MAC addresses. */
	{
		unsigned nr;

		if ((rv = fm_port_learning(d, rp->hwport, 0, &nr)) != FM_OK)
			return rv;
	}

	/* Spanning-tree index 1 (entry 1 of L2F stages 8-10, dmask.c)
	 * must include the port, read-modify-write. */
	for (t = 0; t < 3; t++) {
		unsigned w;

		for (w = 0; w < 3; w++)
			if ((rv = fm_rd(d, L2F_256(t, 1) + w, &v[w])) != FM_OK)
				return rv;
		portbit(v, rp->hwport);
		if ((rv = wr_n(d, L2F_256(t, 1), v, 3)) != FM_OK)
			return rv;
	}
	return FM_OK;
}

/* A port's default VLAN: untagged frames it receives land in vid. */
int fm_port_pvid(struct fm6000 *d, unsigned hwport, unsigned glort, unsigned vid)
{
	uint32_t v[2];

	if (hwport >= 76u || vid == 0 || vid >= 4096u || glort > 0xffu)
		return FM_ERR;
	int rv;

	v[0] = (vid << 16) | 0x100u | glort;
	v[1] = (glort << 16) | 1u;
	if ((rv = wr_n(d, PARSER_INIT_FIELDS(hwport), v, 2)) != FM_OK)
		return rv;
	/* With NOSaic's own L3AR a switched port must not read routed
	 * (SRC_PORT_ID4 bit 0): the source-port entry porttab.c gives a front
	 * port. fm_routed_port() writes the routed one. */
	if (fm_pipeline_nosaic) {
		v[0] = 0x02000000u;
		v[1] = 0x00000021u;
		return wr_n(d, MAPPER_SRC_PORT(hwport), v, 2);
	}
	return FM_OK;
}

/*
 * A VLAN's own entries -- the shape a forwarding chip gives a routed VLAN,
 * which on this chip both switches between its members and routes (both
 * measured on hardware with ports 20 and 40 in one) -- and its membership:
 * mask[] the members, tagged[] those that send it tagged. CPU included by
 * the caller when the VLAN has an SVI. Empty masks retire a VLAN.
 */
int fm_vlan_entries(struct fm6000 *d, unsigned vid, const uint32_t mask[3],
		    const uint32_t tagged[3])
{
	uint32_t v[3];
	int rv;

	if (vid == 0 || vid >= 4096u)
		return FM_ERR;
	v[0] = 0x02000000u | vid;
	v[1] = 0;
	if ((rv = wr_n(d, L2L_IVID1(vid), v, 2)) != FM_OK)
		return rv;
	v[0] = 0x02004000u | vid;
	if ((rv = wr_n(d, L2L_EVID1(vid), v, 2)) != FM_OK)
		return rv;
	if ((rv = fm_wr(d, MAPPER_VID1(vid), 0x00010000u)) != FM_OK ||
	    (rv = fm_wr(d, MAPPER_VID2(vid), 0x0000001bu)) != FM_OK)
		return rv;
	return fm_vlan_members(d, vid, mask, tagged);
}

/* Only a VLAN's membership and egress tagging; its definition untouched. */
int fm_vlan_members(struct fm6000 *d, unsigned vid, const uint32_t mask[3],
		    const uint32_t tagged[3])
{
	uint32_t v[3];
	int rv;

	if (vid == 0 || vid >= 4096u)
		return FM_ERR;
	if ((rv = wr_n(d, L2F_4K(3, vid), mask, 3)) != FM_OK ||
	    (rv = wr_n(d, L2F_4K(4, vid), mask, 3)) != FM_OK)
		return rv;
	v[0] = v[1] = v[2] = 0xffffffffu;
	if ((rv = wr_n(d, L2F_4K(5, vid), v, 3)) != FM_OK)
		return rv;
	return wr_n(d, MOD_VLAN1_TX_TAGGED(vid), tagged, 3);
}

/* Spanning-tree index 1 -- entry 1 of L2F stages 8-10 (dmask.c) -- must hold
 * the port, or it is filtered from every frame of a routed or user VLAN.
 * dmask.c already puts every front port there; this keeps a port that is
 * added at run time right whatever the tables held. */
int fm_dmask_add_port(struct fm6000 *d, unsigned hwport)
{
	uint32_t v[3];
	unsigned t, w;
	int rv;

	for (t = 0; t < 3; t++) {
		for (w = 0; w < 3; w++)
			if ((rv = fm_rd(d, L2F_256(t, 1) + w, &v[w])) != FM_OK)
				return rv;
		portbit(v, hwport);
		if ((rv = wr_n(d, L2F_256(t, 1), v, 3)) != FM_OK)
			return rv;
	}
	return FM_OK;
}

/*
 * MAC learning on a port, on or off.
 *
 * Learning is an L2AR action: a rule whose action enables
 * MuxOutput_MA_WRITEBACK (L2AR_RAM bit 25) writes the frame's source MAC
 * back into the MAC table. The policy in the chip restricts those rules by
 * ingress port through the key's SMASK -- bits 0..75 of the 384-bit L2AR key
 * (FM6000_L2AR_CAM_KEYS), six 64-bit segments, Key in words 2-3 and
 * KeyInvert in 0-1 -- and leaves routed ports out, as a router should: a
 * routed port has no business filling the MAC table. So a port joining a
 * VLAN must be put into those rules, and a port that is routed again taken
 * out. Found because et1, the capture's routed port, never learned while
 * et2, its switch port, did.
 *
 * Only rules already restricted by port are touched (some SMASK bit forced
 * to zero), and only the one port's bit: set means the rule may match frames
 * from that port, clear means it may not.
 */
#define L2AR_CAM(s, r, k)	(0x140000u + 0x800u * (s) + 0x20u * (r) + 4u * (k))
#define L2AR_RAM(s, r)		(0x145400u + 0x80u * (s) + 2u * (r))
#define L2AR_RAM_MA_WRITEBACK	(1u << 25)

/*
 * Which rules are the learning rules is decided once, on first use, and
 * remembered: write-back rules whose SMASK lets in at least one front-panel
 * port and keeps out at least one. That is the switch-port set. It must not
 * be re-derived later, because a rule that comes to admit every port no
 * longer looks restricted; and rules that admit NO port are left alone --
 * the policy keeps per-port templates (static and secure MAC handling) with
 * empty port sets, and letting a port into those would switch them on.
 */
#define LEARN_MAX 32
static struct { uint8_t s, r; } learn_rule[LEARN_MAX];
static int learn_n = -1;

static int smask_bit(const uint32_t w[2][4], unsigned p, int *key, int *inv)
{
	unsigned k = (p % 64u) / 32u;
	uint32_t b = 1u << (p % 32u);

	*key = (w[p / 64u][2 + k] & b) != 0;
	*inv = (w[p / 64u][k] & b) != 0;
	return 0;
}

static int find_learning_rules(struct fm6000 *d)
{
	unsigned s, r, i, fp;
	int rv;

	learn_n = 0;
	for (s = 0; s < 8; s++)
		for (r = 0; r < 64; r++) {
			uint32_t ram, w[2][4];
			int in = 0, out = 0, key, inv;

			if ((rv = fm_rd(d, L2AR_RAM(s, r), &ram)) != FM_OK)
				return rv;
			if (!(ram & L2AR_RAM_MA_WRITEBACK))
				continue;
			for (unsigned k = 0; k < 2; k++)
				for (i = 0; i < 4; i++)
					if ((rv = fm_rd(d, L2AR_CAM(s, r, k) + i, &w[k][i])) != FM_OK)
						return rv;
			for (fp = 1; fp <= FM6000_FRONT_PORTS; fp++) {
				smask_bit((const uint32_t (*)[4])w, fm6000_alta_of[fp], &key, &inv);
				if (key && inv)
					in++;		/* don't care: the port may match */
				else if (!key && inv)
					out++;		/* must be 0: the port is kept out */
			}
			if (in > 0 && out > 0 && learn_n < LEARN_MAX) {
				learn_rule[learn_n].s = (uint8_t)s;
				learn_rule[learn_n].r = (uint8_t)r;
				learn_n++;
			}
		}
	return FM_OK;
}

int fm_port_learning(struct fm6000 *d, unsigned hwport, int on, unsigned *rules)
{
	unsigned i, k, seg;
	int rv;

	*rules = 0;
	if (hwport >= 76u)
		return FM_ERR;
	if (fm_pipeline_nosaic) {
		/* NOSaic's L2AR has one learning rule; its SMASK is the port set */
		static uint32_t ports[3];
		uint32_t w[24];

		if (on)
			ports[hwport / 32u] |= 1u << (hwport % 32u);
		else
			ports[hwport / 32u] &= ~(1u << (hwport % 32u));
		fm_l2ar_learn_cam(ports, w);
		if ((rv = wr_n(d, fm_l2ar_learn_cam_addr(), w, 24)) != FM_OK)
			return rv;
		fm_l2ar_refresh_cam(ports, w);
		if ((rv = wr_n(d, fm_l2ar_refresh_cam_addr(), w, 24)) != FM_OK)
			return rv;
		*rules = 2;
		return FM_OK;
	}
	if (learn_n < 0 && (rv = find_learning_rules(d)) != FM_OK)
		return rv;
	seg = hwport / 64u;
	k = (hwport % 64u) / 32u;
	for (i = 0; i < (unsigned)learn_n; i++) {
		uint32_t w[4], bit = 1u << (hwport % 32u);
		unsigned j;

		for (j = 0; j < 4; j++)
			if ((rv = fm_rd(d, L2AR_CAM(learn_rule[i].s, learn_rule[i].r, seg) + j, &w[j])) != FM_OK)
				return rv;
		if (!(w[k] & bit))
			continue;	/* KeyInvert clear: "must be 1", not ours to change */
		if (on)
			w[2 + k] |= bit;
		else
			w[2 + k] &= ~bit;
		/* All four words, lowest first: the entry commits on the last. */
		if ((rv = wr_n(d, L2AR_CAM(learn_rule[i].s, learn_rule[i].r, seg), w, 4)) != FM_OK)
			return rv;
		(*rules)++;
	}
	return FM_OK;
}

int fm_router_mac(struct fm6000 *d, uint8_t mac[6])
{
	uint32_t w[3];
	uint64_t key, inv;
	unsigned i;
	int rv;

	for (i = 0; i < 3; i++)
		if ((rv = fm_rd(d, MAPPER_DMAC_CAM1(1) + i, &w[i])) != FM_OK)
			return rv;
	/* KeyInvert in [47:0], Key in [95:48]. An exact-match entry has one
	 * the complement of the other; anything else is not a router MAC. */
	inv = (uint64_t)w[0] | ((uint64_t)(w[1] & 0xffffu) << 32);
	key = (uint64_t)(w[1] >> 16) | ((uint64_t)w[2] << 16);
	if (key == 0 || (key ^ inv) != 0xffffffffffffULL)
		return FM_ERR;
	for (i = 0; i < 6; i++)
		mac[i] = (uint8_t)(key >> (40 - 8 * i));
	return FM_OK;
}

#define NEXTHOP(i)		(0x160000u + 2u * (i))		/* NARROW, 2 words */
#define NH_RECV_W1		(BST_ACT_ROUTE | (3u << 15))	/* receive: precedence 3 */
#define NH_ROUTE_W1		(BST_ACT_ROUTE | (2u << 15))	/* forward: precedence 2 */

/*
 * The CPU's receive next hop: entry 7, whose W16A is GLORT 0xff15 -- inside
 * the 0xff00-0xffff GLORT range that resolves to the CPU -- with the
 * entry's TAG nibble 4 and W12A 0xfff, as a forwarding chip holds it.
 * Written by fm_fib_init(), so the FIB no longer has to find it in a table
 * someone else built.
 */
#define NH_RECV		7
#define NH_RECV_W0	0x0000ff15u
#define NH_RECV_W1W	0x4fff0000u
static int g_recv_nh = -1;

/*
 * ECMP: the next hop is base + (L3_HASH x range_size) / 65536, with
 * range_size = (2 x NextHopRange[2:0] + 1) << NextHopRange[6:3] (datasheet
 * 5.9.3). So a group of n paths is n consecutive entries and n written as
 * an odd number times a power of two.
 */
int fm_nh_range(unsigned n)
{
	unsigned s = 0;

	if (n < 1)
		return -1;
	while (!(n & 1u)) {
		n >>= 1;
		s++;
	}
	if (n > 15u || s > 12u)
		return -1;
	return (int)((s << 3) | ((n - 1u) / 2u));
}

/* The W24 routing command for a route: base, range, narrow. */
static uint32_t nh_cmd(int nh, unsigned paths)
{
	uint32_t base = nh < 0 ? (uint32_t)g_recv_nh : (uint32_t)nh;
	int r = paths > 1 ? fm_nh_range(paths) : 0;

	return (base & 0xffffu) | ((uint32_t)(r < 0 ? 0 : r) << 16);
}

int fm_fib_init(struct fm6000 *d, unsigned *written)
{
	uint32_t w[2] = { NH_RECV_W0, NH_RECV_W1W }, a[2] = { BST_PLACEHOLDER_W0, 0 };
	unsigned s3, part, i, n = 0;
	int rv;

	if ((rv = wr_n(d, NEXTHOP(NH_RECV), w, 2)) != FM_OK)
		return rv;
	n += 2;
	/*
	 * Both IPv4 BST slices, both partitions, empty: no key, no route.
	 * Slice 3 is filled within a second by fm_fib_program(); slice 2, a
	 * table of connected subnets in the capture, has nothing to do that
	 * slice 3's connected routes do not already do.
	 */
	for (s3 = 2; s3 <= 3; s3++)
		for (part = 14; part <= 15; part++)
			for (i = 1; i < BST_ENTRIES; i++) {
				if ((rv = fm_wr(d, BST_KEY(s3, part, i), 0)) != FM_OK ||
				    (rv = wr_n(d, BST_ACTION(s3, part, i), a, 2)) != FM_OK)
					return rv;
				n += 3;
			}
	g_recv_nh = NH_RECV;
	if (written != NULL)
		*written = n;
	return FM_OK;
}

int fm_fib_program(struct fm6000 *d, const struct fm_fib_nh *nh, unsigned nnh,
		   const struct fm_fib_route *rt, unsigned nrt, unsigned *nent)
{
	uint64_t *b;
	uint32_t r0, r1, (*ent)[3];
	unsigned part, q, i, k, nb = 0, ne = 0;
	int rv, prev = -2;

	*nent = 0;
	if ((rv = fm_rd(d, BST_ROOT_KEYS(BST_SLICE, BST_ROOT), &r0)) != FM_OK ||
	    (rv = fm_rd(d, BST_ROOT_KEYS(BST_SLICE, BST_ROOT) + 1, &r1)) != FM_OK)
		return rv;
	part = (r1 >> 8) & 0xfu;
	q = part == 15u ? 14u : 15u;
	if (g_recv_nh < 0)
		g_recv_nh = NH_RECV;	/* fm_fib_init() writes it */

	/* Next hops first, so nothing the new table points at is unwritten. */
	for (i = 0; i < nnh; i++) {
		uint32_t w[2];

		w[0] = ((uint32_t)nh[i].mac[2] << 24) | ((uint32_t)nh[i].mac[3] << 16) |
		       ((uint32_t)nh[i].mac[4] << 8) | nh[i].mac[5];
		w[1] = ((uint32_t)nh[i].vlan << 16) | ((uint32_t)nh[i].mac[0] << 8) |
		       nh[i].mac[1] | (uint32_t)(nh[i].mtu_class & 3u) << 28;	/* TAG[1:0] */
		if ((rv = wr_n(d, NEXTHOP(nh[i].index), w, 2)) != FM_OK)
			return rv;
	}

	/*
	 * The BST is a sorted array of range starts, not a TCAM: a frame takes
	 * the entry with the greatest key not above its address, then checks
	 * that entry's prefix. So nested prefixes are flattened into disjoint
	 * ranges -- every prefix start and end is a boundary, each boundary gets
	 * the longest prefix covering it, and runs of the same route merge.
	 */
	b = calloc(2 * nrt + 1, sizeof(*b));
	ent = calloc(2 * nrt + 1, sizeof(*ent));
	if (b == NULL || ent == NULL) {
		rv = FM_ERR;
		goto out;
	}
	for (k = 0; k < nrt; k++) {
		uint64_t size = 1ull << (32 - rt[k].plen);
		uint64_t start = rt[k].net & ~(uint32_t)(size - 1);

		b[nb++] = start;
		if (start + size < (1ull << 32))
			b[nb++] = start + size;
	}
	for (i = 1; i < nb; i++) {		/* insertion sort; nb is small */
		uint64_t x = b[i];

		for (k = i; k > 0 && b[k - 1] > x; k--)
			b[k] = b[k - 1];
		b[k] = x;
	}
	for (i = 0; i < nb; i++) {
		int best = -1;

		if (i > 0 && b[i] == b[i - 1])
			continue;
		for (k = 0; k < nrt; k++) {
			uint64_t size = 1ull << (32 - rt[k].plen);
			uint64_t start = rt[k].net & ~(uint32_t)(size - 1);

			if (b[i] >= start && b[i] < start + size &&
			    (best < 0 || rt[k].plen > rt[best].plen))
				best = (int)k;
		}
		if (best == prev)
			continue;
		prev = best;
		ent[ne][0] = (uint32_t)b[i];
		if (best < 0) {
			ent[ne][1] = BST_PLACEHOLDER_W0;	/* no route: miss */
			ent[ne][2] = 0;
		} else {
			const struct fm_fib_route *r = &rt[best];
			ent[ne][1] = ((uint32_t)(32 - r->plen) << 24) | nh_cmd(r->nh, r->paths);
			ent[ne][2] = r->nh < 0 ? NH_RECV_W1 : NH_ROUTE_W1;
		}
		ne++;
	}
	if (ne > BST_ENTRIES - 1) {
		rv = FM_ERR;
		goto out;
	}

	for (i = 1; i < BST_ENTRIES; i++) {
		unsigned j = BST_ENTRIES - i;
		uint32_t key = 0, a[2] = { BST_PLACEHOLDER_W0, 0 };

		if (j <= ne) {
			key = ent[ne - j][0];
			a[0] = ent[ne - j][1];
			a[1] = ent[ne - j][2];
		}
		if ((rv = fm_wr(d, BST_KEY(BST_SLICE, q, i), key)) != FM_OK ||
		    (rv = wr_n(d, BST_ACTION(BST_SLICE, q, i), a, 2)) != FM_OK)
			goto out;
	}
	r1 = (r1 & ~0xf00u) | (q << 8);
	if ((rv = fm_wr(d, BST_ROOT_KEYS(BST_SLICE, BST_ROOT), r0)) == FM_OK &&
	    (rv = fm_wr(d, BST_ROOT_KEYS(BST_SLICE, BST_ROOT) + 1, r1)) == FM_OK)
		rv = fm_wr(d, FFU_ATOMIC_APPLY, FFU_ATOMIC_BST);
	if (rv == FM_OK)
		*nent = ne;
out:
	free(b);
	free(ent);
	return rv;
}

/*
 * IPv6: a 128-bit TCAM made of four cascaded 32-bit CAM slices. Slice 15
 * matches address bits [127:96], 14 [95:64], 13 [63:32], 12 [31:0]; a rule
 * matches when the same index matches in all four, and its action is slice
 * 15's. Within a slice the HIGHEST matching index wins, so rules are placed
 * in ascending prefix length. Each 38-bit slice key carries a fixed 6-bit
 * qualifier above the address chunk ("10****", the routed-IPv6 case the
 * scenario configuration selects), kept exactly as a forwarding chip has it.
 */
#define FFU_CAM(s, r)		(0x380000u + 0x4000u * (s) + 4u * (r))	/* 4 words */
#define FFU_ACTION(s, r)	(0x381000u + 0x4000u * (s) + 2u * (r))	/* 2 words */
#define V6_SLICE_TOP		15u
#define V6_RULES		512u	/* the low half, valid in all four slices */
#define V6_QUAL_INV		0x1fu	/* qualifier: bit 37 = 1, bit 36 = 0, 35:32 any */
#define V6_QUAL_KEY		0x2fu
#define V6_ACT_W1		0xc0u	/* Route, precedence 1 */

static unsigned g_v6_used;

static int v6_rule(struct fm6000 *d, unsigned r, const struct fm_fib6_route *rt,
		   uint32_t nhi)
{
	uint32_t w[4], a[2];
	int s, rv;

	/* Invalidate the top slice first so a half-written rule cannot match,
	 * write the rest, then the action, then the top slice's key last. */
	w[0] = w[1] = w[2] = w[3] = 0;
	if ((rv = wr_n(d, FFU_CAM(V6_SLICE_TOP, r), w, 4)) != FM_OK)
		return rv;
	for (s = 12; s <= 15; s++) {
		unsigned chunk = 15u - (unsigned)s;	/* 0 = bits 127:96 */
		uint32_t val = ((uint32_t)rt->addr[4 * chunk] << 24) |
			       ((uint32_t)rt->addr[4 * chunk + 1] << 16) |
			       ((uint32_t)rt->addr[4 * chunk + 2] << 8) |
			       rt->addr[4 * chunk + 3];
		int bits = (int)rt->plen - 32 * (int)chunk;
		uint32_t m = bits >= 32 ? ~0u : bits <= 0 ? 0u : ~0u << (32 - bits);

		w[0] = (~val & m) | ~m;		/* KeyInvert */
		w[1] = V6_QUAL_INV;
		w[2] = (val & m) | ~m;		/* Key */
		w[3] = V6_QUAL_KEY;
		if (s == 15)
			continue;
		if ((rv = wr_n(d, FFU_CAM(s, r), w, 4)) != FM_OK)
			return rv;
	}
	a[0] = nhi & 0xffffffu;
	a[1] = V6_ACT_W1;
	if ((rv = wr_n(d, FFU_ACTION(V6_SLICE_TOP, r), a, 2)) != FM_OK)
		return rv;
	return wr_n(d, FFU_CAM(V6_SLICE_TOP, r), w, 4);	/* w holds slice 15 */
}

static int cmp_plen(const void *a, const void *b)
{
	const struct fm_fib6_route *x = a, *y = b;

	return (int)x->plen - (int)y->plen;
}

int fm_fib6_program(struct fm6000 *d, struct fm_fib6_route *rt, unsigned nrt)
{
	uint32_t zero[4] = { 0, 0, 0, 0 };
	unsigned r;
	int rv;

	if (g_recv_nh < 0)
		return FM_ERR;		/* learned by the IPv4 programming */
	if (nrt > V6_RULES)
		return FM_ERR;
	qsort(rt, nrt, sizeof(*rt), cmp_plen);
	for (r = 0; r < nrt; r++) {
		uint32_t nhi = nh_cmd(rt[r].nh, rt[r].paths);

		if ((rv = v6_rule(d, r, &rt[r], nhi)) != FM_OK)
			return rv;
	}
	/* Rules no longer used: never-match (Key = KeyInvert = 0). */
	for (; r < g_v6_used || r < 16u; r++) {
		if ((rv = wr_n(d, FFU_CAM(V6_SLICE_TOP, r), zero, 4)) != FM_OK)
			return rv;
	}
	g_v6_used = nrt;
	return FM_OK;
}

