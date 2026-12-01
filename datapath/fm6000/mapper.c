/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The mapper's classification: what the frame's fields are, as small class
 * IDs the FFU and L3/L2 action resolution key on (datasheet 331496-002
 * section 5.6).
 *
 * Each classifier is a TCAM (Key/KeyInvert) and an ID RAM; the highest
 * matching entry's ID wins, no match is ID 0. The classes below are the
 * vocabulary L3 action resolution and the FFU's control-plane slices are
 * written against -- while those are the capture's (todo.md), the IDs are
 * kept as a forwarding chip assigns them, each named here for what it
 * matches. Only the router MAC is per switch: it is the board's, not a
 * constant (fm_board_router_mac).
 *
 *   DMAC 1   1 router MAC; 2-9 00:00:5e:00:00:01-08; 10 VRRPv4
 *            00:00:5e:00:01:xx; 11 VRRPv6 00:00:5e:00:02:xx (each also
 *            L2_DMAC_Flag); 12 IPv6 multicast 33:33:xx
 *   DMAC 3   reserved and control MACs: 2 STP 01:80:c2:00:00:00; 8 PAUSE
 *            :01; 3 slow protocols :02; 4 802.1X :03 and LLDP :0e; 5 the
 *            rest of 01:80:c2:00:00:xx; 6 GARP 01:80:c2:00:00:1x/2x; 9 GMRP
 *            :20; 10 GVRP :21; 11 IS-IS L1/L2 :14/:15; 12 09:00:2b:00:00:05;
 *            13 IPv4 multicast 01:00:5e:xx; 14 PVST+ 01:00:0c:cc:cc:cd;
 *            7 00:00:00:00:00:00; 1-9 the DMAC 1 addresses; 15 the router MAC
 *   SMAC 3   11 router MAC; 5 a group address; 6 broadcast; 4 zero
 *   TYPE 1   2 IPv4, 3 IPv6;  TYPE 2  1 MAC control, 2 ARP and RARP, 3
 *            0x22ea, 4 MVRP 0x88f5, 5 0x22f0
 *   PROT 1   1 TCP, 2 UDP;    PROT 2  1 ICMP, 2 IGMP, 3 ICMPv6, 5 UDP, 6 TCP
 *   DIP 1    1 240.0.0.0/4, 2 224.0.0.0/4, 3 224.0.0.0/24, 4 224.0.0.13,
 *            5 fe80::/10
 *   SIP 1    1 0.0.0.0/8, 127.0.0.0/8, 224.0.0.0/3; 2 ::/96; 3 fe80::/10
 *   L4       TCP 137-139 and 1024+, UDP 137-139 and 1024+, each side
 *   QoS      802.1p to ISL priority with PCP 1 below PCP 0 (background);
 *            DSCP class to ISL priority, CS1 below CS0; the precedence of
 *            the sources by parser flags and port QoS tag (QOS_CAM, whose
 *            32-bit key the datasheet does not lay out: those entries are
 *            value/mask pairs)
 *
 * IPv4 addresses are the low 32 bits of the 128-bit address keys --
 * presented, it follows, v4-mapped (::ffff:a.b.c.d): ::/96 is a class of
 * its own, and would otherwise take every IPv4 source (mapper_test.c).
 *
 * Every entry of every table is written, unused ones as zero (never match),
 * so the tables do not depend on what memory held.
 */
#include <stdio.h>
#include <string.h>

#include "mapper.h"
#include "pci.h"

#define VID_PROFILE(i)		(0x120000u + (i))
#define VID2_TABLE(v)		(0x122000u + (v))
#define DMAC_CAM(n, e)		(0x123100u + 0x40u * ((n) - 1) + 4u * (e))	/* 1-2: 16, 3: 32 */
#define DMAC_RAM(n, e)		(0x123200u + 0x10u * ((n) - 1) + (e))
#define SMAC_CAM1(e)		(0x123300u + 4u * (e))
#define SMAC_CAM3(e)		(0x123380u + 4u * (e))
#define SMAC_RAM1(e)		(0x123400u + (e))
#define SMAC_RAM3(e)		(0x123420u + (e))
#define TYPE_CAM(n, e)		(0x123440u + 0x10u * ((n) - 1) + (e))
#define TYPE_RAM(n, e)		(0x123460u + 0x10u * ((n) - 1) + (e))
#define DIP_CAM(n, e, s)	(0x123800u + 0x80u * ((n) - 1) + 8u * (e) + 4u * (s))
#define SIP_CAM(n, e, s)	(0x123a00u + 0x80u * ((n) - 1) + 8u * (e) + 4u * (s))
#define DIP_RAM(n, e)		(0x123c00u + 0x10u * ((n) - 1) + (e))
#define SIP_RAM(n, e)		(0x123c40u + 0x10u * ((n) - 1) + (e))
#define PROT_CAM(n, e)		(0x123c80u + 0x10u * ((n) - 1) + (e))
#define PROT_RAM(n, e)		(0x123ca0u + 0x10u * ((n) - 1) + (e))
#define LENGTH_COMPARE(e)	(0x123cc0u + (e))
#define L4_SRC(e)		(0x123d00u + 2u * (e))
#define L4_DST(e)		(0x123d80u + 2u * (e))
#define QOS_VPRI1_TO_ISL(i)	(0x124200u + (i))
#define QOS_VPRI2_TO_ISL(i)	(0x124210u + (i))
#define QOS_W4_TO_ISL(i)	(0x124220u + (i))
#define QOS_L3_PRI_TO_ISL(i)	(0x124230u + (i))
#define QOS_CAM(n, e)		(0x124280u + 0x40u * ((n) - 1) + 2u * (e))
#define QOS_RAM(n, e)		(0x124300u + 0x20u * ((n) - 1) + (e))

#define ALL	(~0ull)

/* ---- the router MAC ---- */

int fm_board_router_mac(const char *path, uint8_t mac[6])
{
	unsigned b[6], i;
	uint64_t m = 0;
	FILE *f = fopen(path != NULL ? path : "/run/nosaic/base_mac", "r");
	int ok = 0;

	if (f != NULL) {
		ok = fscanf(f, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6 &&
		     (b[0] & 3u) == 0;	/* universally administered unicast */
		fclose(f);
	}
	if (!ok) {
		static const uint8_t standin[6] = { 0x02, 0, 0, 0, 0, 0x51 };

		memcpy(mac, standin, 6);
		return -1;
	}
	for (i = 0; i < 6; i++)
		m = m << 8 | (b[i] & 0xffu);
	m = (m & 0xffffff000000ull) | ((m + 1) & 0xffffffull);	/* +1 within the OUI */
	for (i = 0; i < 6; i++)
		mac[i] = (uint8_t)(m >> (40 - 8 * i));
	return 0;
}

/* ---- TCAM encoding ---- */

/* A w-bit key (w <= 64) at `a`: KeyInvert in bits [w-1:0], Key in
 * [2w-1:w], over `words` 32-bit words. A 1 needs Key, a 0 KeyInvert; a
 * don't-care bit has both. */
static int cam(struct fm6000 *d, uint32_t a, unsigned w, unsigned words, uint64_t value, uint64_t mask,
	       unsigned *n)
{
	uint64_t all = w == 64 ? ALL : (1ull << w) - 1;
	uint64_t key = (value | ~mask) & all, inv = (~value | ~mask) & all;
	uint32_t out[4] = { 0, 0, 0, 0 };
	unsigned bit, k;
	int rv;

	for (bit = 0; bit < 2 * w; bit++) {
		uint64_t src = bit < w ? inv : key;
		unsigned sb = bit < w ? bit : bit - w;

		if (src >> sb & 1)
			out[bit / 32] |= 1u << (bit % 32);
	}
	for (k = 0; k < words; k++, (*n)++)
		if ((rv = fm_wr(d, a + k, out[k])) != FM_OK)
			return rv;
	return FM_OK;
}

static int zero(struct fm6000 *d, uint32_t a, unsigned words, unsigned *n)
{
	unsigned k;
	int rv;

	for (k = 0; k < words; k++, (*n)++)
		if ((rv = fm_wr(d, a + k, 0)) != FM_OK)
			return rv;
	return FM_OK;
}

static int wr(struct fm6000 *d, uint32_t a, uint32_t v, unsigned *n)
{
	(*n)++;
	return fm_wr(d, a, v);
}

struct ent {
	uint64_t value, mask;
	uint8_t id;
};

/* A classifier: RAM then CAM for every entry, unused ones zero. */
static int classifier(struct fm6000 *d, uint32_t (*camaddr)(unsigned), uint32_t (*ramaddr)(unsigned),
		      unsigned size, unsigned w, unsigned words, const struct ent *e, unsigned ne,
		      uint32_t ram_extra, unsigned *n)
{
	unsigned i;
	int rv;

	for (i = 0; i < size; i++) {
		const struct ent *x = i < ne && (e[i].mask || e[i].id) ? &e[i] : NULL;

		if ((rv = wr(d, ramaddr(i), x ? x->id | (x->id && ram_extra ? ram_extra : 0) : 0, n)) != FM_OK)
			return rv;
		if (x == NULL || (x->mask == 0 && x->value == 1)) {
			if ((rv = zero(d, camaddr(i), words, n)) != FM_OK)
				return rv;
		} else if ((rv = cam(d, camaddr(i), w, words, x->value, x->mask, n)) != FM_OK) {
			return rv;
		}
	}
	return FM_OK;
}

#define EXACT48		0xffffffffffffull
#define MAC(a, b, c, dd, e, f)	((uint64_t)(a) << 40 | (uint64_t)(b) << 32 | (uint64_t)(c) << 24 | \
				 (uint64_t)(dd) << 16 | (uint64_t)(e) << 8 | (uint64_t)(f))
#define ANY		{ 0, 0, 0 }		/* entry 0: matches everything, ID 0 */
#define NONE		{ 1, 0, 0 }		/* an entry that matches nothing */

static uint32_t dmac1_cam(unsigned e) { return DMAC_CAM(1, e); }
static uint32_t dmac1_ram(unsigned e) { return DMAC_RAM(1, e); }
static uint32_t dmac2_cam(unsigned e) { return DMAC_CAM(2, e); }
static uint32_t dmac2_ram(unsigned e) { return DMAC_RAM(2, e); }
static uint32_t dmac3_cam(unsigned e) { return DMAC_CAM(3, e); }
static uint32_t dmac3_ram(unsigned e) { return DMAC_RAM(3, e); }
static uint32_t smac1_cam(unsigned e) { return SMAC_CAM1(e); }
static uint32_t smac1_ram(unsigned e) { return SMAC_RAM1(e); }
static uint32_t smac3_cam(unsigned e) { return SMAC_CAM3(e); }
static uint32_t smac3_ram(unsigned e) { return SMAC_RAM3(e); }
static uint32_t type1_cam(unsigned e) { return TYPE_CAM(1, e); }
static uint32_t type1_ram(unsigned e) { return TYPE_RAM(1, e); }
static uint32_t type2_cam(unsigned e) { return TYPE_CAM(2, e); }
static uint32_t type2_ram(unsigned e) { return TYPE_RAM(2, e); }
static uint32_t prot1_cam(unsigned e) { return PROT_CAM(1, e); }
static uint32_t prot1_ram(unsigned e) { return PROT_RAM(1, e); }
static uint32_t prot2_cam(unsigned e) { return PROT_CAM(2, e); }
static uint32_t prot2_ram(unsigned e) { return PROT_RAM(2, e); }
static uint32_t qos1_cam(unsigned e) { return QOS_CAM(1, e); }
static uint32_t qos1_ram(unsigned e) { return QOS_RAM(1, e); }
static uint32_t qos2_cam(unsigned e) { return QOS_CAM(2, e); }
static uint32_t qos2_ram(unsigned e) { return QOS_RAM(2, e); }

/* The match-everything entry 0 the MAC and EtherType classifiers keep
 * (its ID is 0, so it is a miss by another name). */
static int match_all(struct fm6000 *d, uint32_t a, unsigned w, unsigned words, unsigned *n)
{
	return cam(d, a, w, words, 0, 0, n);
}

/* 128-bit address classifiers: two 64-bit segments, IPv4 in the low 32 of
 * segment 0, IPv6 high bits in segment 1. */
struct addr_ent {
	uint64_t lo, lo_mask, hi, hi_mask;
	uint8_t id;
};

static int addr_classifier(struct fm6000 *d, int sip, unsigned set, unsigned size,
			   const struct addr_ent *e, unsigned ne, unsigned *n)
{
	unsigned i;
	int rv;

	for (i = 0; i < size; i++) {
		const struct addr_ent *x = i < ne && e[i].id ? &e[i] : NULL;
		uint32_t ram = sip ? SIP_RAM(set, i) : DIP_RAM(set, i);
		uint32_t c0 = sip ? SIP_CAM(set, i, 0) : DIP_CAM(set, i, 0);
		uint32_t c1 = sip ? SIP_CAM(set, i, 1) : DIP_CAM(set, i, 1);

		if ((rv = wr(d, ram, x ? x->id : 0, n)) != FM_OK)
			return rv;
		if (x == NULL) {
			if ((rv = zero(d, c0, 4, n)) != FM_OK || (rv = zero(d, c1, 4, n)) != FM_OK)
				return rv;
		} else if ((rv = cam(d, c0, 64, 4, x->lo, x->lo_mask, n)) != FM_OK ||
			   (rv = cam(d, c1, 64, 4, x->hi, x->hi_mask, n)) != FM_OK) {
			return rv;
		}
	}
	return FM_OK;
}

#define V4(a, b, c, dd)	((uint64_t)(a) << 24 | (uint64_t)(b) << 16 | (uint64_t)(c) << 8 | (dd))
#define PFX4(len)	((0xffffffffull << (32 - (len))) & 0xffffffffull)
#define FE80		0xfe80000000000000ull, 0xffc0000000000000ull

int fm_mapper_init(struct fm6000 *d, const uint8_t rm[6], unsigned *written)
{
	const uint64_t router = MAC(rm[0], rm[1], rm[2], rm[3], rm[4], rm[5]);
	const struct ent dmac1[] = {
		ANY,
		{ router, EXACT48, 1 },
		{ MAC(0, 0, 0x5e, 0, 0, 1), EXACT48, 2 }, { MAC(0, 0, 0x5e, 0, 0, 2), EXACT48, 3 },
		{ MAC(0, 0, 0x5e, 0, 0, 3), EXACT48, 4 }, { MAC(0, 0, 0x5e, 0, 0, 4), EXACT48, 5 },
		{ MAC(0, 0, 0x5e, 0, 0, 5), EXACT48, 6 }, { MAC(0, 0, 0x5e, 0, 0, 6), EXACT48, 7 },
		{ MAC(0, 0, 0x5e, 0, 0, 7), EXACT48, 8 }, { MAC(0, 0, 0x5e, 0, 0, 8), EXACT48, 9 },
		NONE,
		{ MAC(0, 0, 0x5e, 0, 1, 0), 0xffffffffff00ull, 10 },	/* VRRPv4 */
		{ MAC(0, 0, 0x5e, 0, 2, 0), 0xffffffffff00ull, 11 },	/* VRRPv6 */
		{ MAC(0x33, 0x33, 0, 0, 0, 0), 0xffff00000000ull, 12 },	/* IPv6 multicast */
	};
	const struct ent dmac3[] = {
		ANY,
		{ router, EXACT48, 1 },
		{ MAC(0, 0, 0x5e, 0, 0, 1), EXACT48, 2 }, { MAC(0, 0, 0x5e, 0, 0, 2), EXACT48, 3 },
		{ MAC(0, 0, 0x5e, 0, 0, 3), EXACT48, 4 }, { MAC(0, 0, 0x5e, 0, 0, 4), EXACT48, 5 },
		{ MAC(0, 0, 0x5e, 0, 0, 5), EXACT48, 6 }, { MAC(0, 0, 0x5e, 0, 0, 6), EXACT48, 7 },
		{ MAC(0, 0, 0x5e, 0, 0, 7), EXACT48, 8 }, { MAC(0, 0, 0x5e, 0, 0, 8), EXACT48, 9 },
		{ router, EXACT48, 15 },
		{ MAC(1, 0x80, 0xc2, 0, 0, 0), 0xffffffffff00ull, 5 },	/* 01:80:c2:00:00:xx */
		{ MAC(1, 0x80, 0xc2, 0, 0, 0x20), 0xfffffffffff0ull, 6 },	/* GARP */
		{ MAC(1, 0x80, 0xc2, 0, 0, 0x10), 0xfffffffffff0ull, 6 },
		{ MAC(9, 0, 0x2b, 0, 0, 5), EXACT48, 12 },
		{ MAC(1, 0x80, 0xc2, 0, 0, 0x14), 0xfffffffffffeull, 11 },	/* IS-IS L1/L2 */
		{ 0, EXACT48, 7 },					/* all zero */
		{ MAC(1, 0x80, 0xc2, 0, 0, 0x21), EXACT48, 9 },
		{ MAC(1, 0x80, 0xc2, 0, 0, 0x20), EXACT48, 9 },		/* GMRP */
		{ MAC(1, 0x80, 0xc2, 0, 0, 3), EXACT48, 4 },		/* 802.1X */
		{ MAC(1, 0x80, 0xc2, 0, 0, 2), EXACT48, 3 },		/* slow protocols */
		{ MAC(1, 0x80, 0xc2, 0, 0, 1), EXACT48, 8 },		/* PAUSE */
		{ MAC(1, 0x80, 0xc2, 0, 0, 0x21), EXACT48, 10 },	/* GVRP (wins over 17) */
		{ MAC(1, 0, 0x5e, 0, 0, 0), 0xffffff000000ull, 13 },	/* IPv4 multicast */
		{ MAC(1, 0x80, 0xc2, 0, 0, 0x0e), EXACT48, 4 },	/* LLDP */
		{ MAC(1, 0, 0x0c, 0xcc, 0xcc, 0xcd), EXACT48, 14 },	/* PVST+ */
		{ MAC(1, 0x80, 0xc2, 0, 0, 0), EXACT48, 2 },		/* STP */
	};
	const struct ent smac3[] = {
		ANY,
		{ MAC(0, 0, 0xde, 0xad, 0xbe, 0xef), EXACT48, 10 },
		{ router, EXACT48, 11 },
		{ MAC(1, 0, 0, 0, 0, 0), MAC(1, 0, 0, 0, 0, 0), 5 },	/* group bit: never a source */
		{ EXACT48, EXACT48, 6 },				/* broadcast */
		{ 0, EXACT48, 4 },					/* zero */
	};
	const struct ent type1[] = { NONE, NONE, { 0x0800, 0xffff, 2 }, { 0x86dd, 0xffff, 3 } };
	const struct ent type2[] = {
		ANY,
		{ 0x88f5, 0xffff, 4 }, { 0x22ea, 0xffff, 3 }, { 0x8808, 0xffff, 1 },
		{ 0x0806, 0xffff, 2 }, { 0x8035, 0xffff, 2 }, { 0x22f0, 0xffff, 5 },
	};
	const struct ent prot1[] = { NONE, { 6, 0xff, 1 }, { 17, 0xff, 2 } };
	const struct ent prot2[] = { { 58, 0xff, 3 }, { 17, 0xff, 5 }, { 6, 0xff, 6 }, { 2, 0xff, 2 }, { 1, 0xff, 1 } };
	const struct addr_ent dip1[] = {
		{ 0, 0, 0, 0, 0 },
		{ V4(240, 0, 0, 0), PFX4(4), 0, 0, 1 },
		{ V4(224, 0, 0, 0), PFX4(4), 0, 0, 2 },
		{ V4(224, 0, 0, 0), PFX4(24), 0, 0, 3 },
		{ V4(224, 0, 0, 13), PFX4(32), 0, 0, 4 },
		{ 0, 0, FE80, 5 },
	};
	const struct addr_ent sip1[] = {
		{ 0, 0, 0, 0, 0 },
		{ V4(0, 0, 0, 0), PFX4(8), 0, 0, 1 },
		{ V4(127, 0, 0, 0), PFX4(8), 0, 0, 1 },
		{ V4(224, 0, 0, 0), PFX4(3), 0, 0, 1 },
		{ 0, 0xffffffff00000000ull, 0, ALL, 2 },	/* ::/96 */
		{ 0, 0, FE80, 3 },
	};
	/* QOS_CAM: key {parser flags, SRC_PORT_QOS_TAG}, layout undocumented */
	const struct ent qos1[] = { ANY, { 0x00100050, 0x00100050, 1 }, { 0x00000008, 0x00000008, 0 } };
	const struct ent qos2[] = {
		{ 0, 0, 1 },
		{ 0x00000040, 0x00000040, 1 }, { 0x00000080, 0x00000080, 2 },
		{ 0x40000000, 0x40000000, 1 }, { 0x20000000, 0x20000000, 2 },
		{ 0x80000000, 0x80000000, 0 }, { 0x10000100, 0x18000100, 4 },
		{ 0x40000040, 0x40000040, 1 }, { 0x20000080, 0x20000080, 2 },
		{ 0x18000100, 0x18000100, 4 }, { 0x80000008, 0x80000008, 0 },
	};
	unsigned n = 0, i;
	int rv;

#define NE(a) (sizeof (a) / sizeof (a)[0])
	if ((rv = classifier(d, dmac1_cam, dmac1_ram, 16, 48, 3, dmac1, NE(dmac1), 0, &n)) != FM_OK ||
	    (rv = classifier(d, dmac2_cam, dmac2_ram, 16, 48, 3, NULL, 0, 0, &n)) != FM_OK ||
	    (rv = classifier(d, dmac3_cam, dmac3_ram, 32, 48, 3, dmac3, NE(dmac3), 0, &n)) != FM_OK ||
	    (rv = classifier(d, smac1_cam, smac1_ram, 16, 48, 3, NULL, 0, 0, &n)) != FM_OK ||
	    (rv = classifier(d, smac3_cam, smac3_ram, 32, 48, 3, smac3, NE(smac3), 0, &n)) != FM_OK ||
	    (rv = classifier(d, type1_cam, type1_ram, 16, 16, 1, type1, NE(type1), 0, &n)) != FM_OK ||
	    (rv = classifier(d, type2_cam, type2_ram, 16, 16, 1, type2, NE(type2), 0, &n)) != FM_OK ||
	    (rv = classifier(d, prot1_cam, prot1_ram, 16, 8, 1, prot1, NE(prot1), 0, &n)) != FM_OK ||
	    (rv = classifier(d, prot2_cam, prot2_ram, 16, 8, 1, prot2, NE(prot2), 0, &n)) != FM_OK ||
	    (rv = classifier(d, qos1_cam, qos1_ram, 32, 32, 2, qos1, NE(qos1), 0, &n)) != FM_OK ||
	    (rv = classifier(d, qos2_cam, qos2_ram, 32, 32, 2, qos2, NE(qos2), 0, &n)) != FM_OK)
		return rv;
	/* DMAC 1's own addresses (entries 1-12 but the unused 10) carry
	 * L2_DMAC_Flag [4]; IPv6 multicast does not */
	for (i = 1; i <= 12; i++)
		if (i != 10 && (rv = wr(d, DMAC_RAM(1, i), dmac1[i].id | 1u << 4, &n)) != FM_OK)
			return rv;
	/* the match-everything entries */
	if ((rv = match_all(d, DMAC_CAM(1, 0), 48, 3, &n)) != FM_OK ||
	    (rv = match_all(d, DMAC_CAM(3, 0), 48, 3, &n)) != FM_OK ||
	    (rv = match_all(d, SMAC_CAM3(0), 48, 3, &n)) != FM_OK ||
	    (rv = match_all(d, TYPE_CAM(2, 0), 16, 1, &n)) != FM_OK ||
	    (rv = match_all(d, QOS_CAM(1, 0), 32, 2, &n)) != FM_OK ||
	    (rv = match_all(d, QOS_CAM(2, 0), 32, 2, &n)) != FM_OK)
		return rv;

	for (i = 1; i <= 3; i++)
		if ((rv = addr_classifier(d, 0, i, i == 3 ? 32 : 16, i == 1 ? dip1 : NULL, i == 1 ? NE(dip1) : 0, &n)) != FM_OK ||
		    (rv = addr_classifier(d, 1, i, i == 3 ? 32 : 16, i == 1 ? sip1 : NULL, i == 1 ? NE(sip1) : 0, &n)) != FM_OK)
			return rv;

	/* L4 port ranges: a port takes the ID of the highest valid lower bound
	 * at or below it, per protocol. Entries 1 and 5 end the 137-139 ranges
	 * (invalid, so 140-1023 is unclassified). */
	{
		static const struct { uint8_t valid, prot; uint16_t lower, id; } l4[] = {
			{ 1, 6, 137, 0x8a }, { 0, 6, 140, 0x8a }, { 1, 6, 1024, 0x401 }, { 1, 6, 0xffff, 0x401 },
			{ 1, 17, 137, 0x89 }, { 0, 17, 140, 0x89 }, { 1, 17, 1024, 0x400 }, { 1, 17, 0xffff, 0x400 },
		};

		for (i = 0; i < 64; i++) {
			uint64_t v = 0;

			if (i < NE(l4))
				v = l4[i].valid | (uint64_t)l4[i].prot << 1 | (uint64_t)l4[i].lower << 9 |
				    (uint64_t)l4[i].id << 25;
			if ((rv = wr(d, L4_SRC(i), (uint32_t)v, &n)) != FM_OK ||
			    (rv = wr(d, L4_SRC(i) + 1, (uint32_t)(v >> 32), &n)) != FM_OK ||
			    (rv = wr(d, L4_DST(i), (uint32_t)v, &n)) != FM_OK ||
			    (rv = wr(d, L4_DST(i) + 1, (uint32_t)(v >> 32), &n)) != FM_OK)
				return rv;
		}
	}

	/* QoS: 802.1p (index PCP << 1 | CFI) and DSCP class (index DSCP >> 2,
	 * four DSCPs per word) to ISL priority. VPRI1 and the DSCP class put
	 * 1 below 0; VPRI2 is the identity. */
	for (i = 0; i < 16; i++) {
		unsigned pcp = i >> 1, p1 = pcp == 0 ? 1 : pcp == 1 ? 0 : pcp;

		if ((rv = wr(d, QOS_VPRI1_TO_ISL(i), p1, &n)) != FM_OK ||
		    (rv = wr(d, QOS_VPRI2_TO_ISL(i), pcp, &n)) != FM_OK ||
		    (rv = wr(d, QOS_W4_TO_ISL(i), 0, &n)) != FM_OK ||
		    (rv = wr(d, QOS_L3_PRI_TO_ISL(i), p1 * 0x1111u, &n)) != FM_OK)
			return rv;
	}

	/* VID mapping: four profiles, each valid and untranslated; VLAN 1's
	 * MAP_VID2 class 0x401. Routed and user VLANs are written as they are
	 * configured (routed.c). */
	for (i = 0; i < 4; i++)
		if ((rv = wr(d, VID_PROFILE(i), 1u << 4, &n)) != FM_OK)
			return rv;
	if ((rv = wr(d, VID2_TABLE(1), 0x401, &n)) != FM_OK)
		return rv;
	/* no length bins */
	for (i = 0; i < 16; i++)
		if ((rv = wr(d, LENGTH_COMPARE(i), 0, &n)) != FM_OK)
			return rv;

	if (written != NULL)
		*written = n;
	return FM_OK;
}
