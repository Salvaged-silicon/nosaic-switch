/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NOSaic's egress modify program for the FM6000.
 *
 * Modify (datasheet 331496-002 section 5.21) turns the stored frame and what
 * L2 action resolution decided about it into the transmitted frame. Its
 * program is a set of TCAM slices over a 48-bit key: each command slice
 * contributes at most one serial-modify command, each value slice up to four
 * value bytes, and the serial modifier then walks the frame from its first
 * byte, applying the commands in slice order and consuming value bytes in
 * value-slice order. The 8-bit command encoding was measured on the chip
 * (the board's hardware.md, "Egress modify").
 *
 * THE KEY (Table 5-94). PAUSE, the mirror bits, VID_EQ, the per-port tags
 * MOD_TX_PORT_TAG / MOD_DST_PORT_TAG (porttab.c), the VLAN tagging bits V1T
 * / V2T (per VLAN and port), and MOD_FLAGS -- action flags 23..0 as L2 action
 * resolution leaves them. MOD_FLAGS is the interface between that stage and
 * this one; the bits used here, and what each asks for, were measured per
 * traffic class (the board's pipeline.md, "MOD, measured"):
 *
 *   3   an F64 tag is in the stored frame: delete it
 *   4   one 802.1Q tag is in the stored frame: delete it
 *   23  the stored frame has an 802.1Q tag (kept unless 4)
 *   5, 18, 20   to the CPU: the trap code the F64 tag carries
 *   8   IP: rewrite DSCP / the traffic class from QoS
 *   9   IPv6
 *   14  decrement TTL / hop limit
 *   16  source MAC := the router MAC
 *   17  destination MAC := the next hop's (MOD_DATA.W16F, E, D)
 *
 * and of the destination port tag: bit 1, a CPU port (the frame gets an F64
 * tag); bit 4, a port that takes L3 edits (front ports, and the CPU port 1;
 * port 0, the host side, takes the frame as forwarded).
 *
 * THE PROGRAM, one command slice per step, in frame order:
 *
 *    0  DMAC          replace with the next hop, or skip 6
 *    1  SMAC          replace with the router MAC, or skip 6
 *    2  F64 in        delete 8
 *    3  802.1Q in     delete 4
 *    4  F64 out       CPU port: insert the F64 tag
 *    5  VLAN 1        V1T (not to the CPU): insert a tag
 *    6  VLAN 2        V2T: insert a tag after it (towards the CPU too)
 *    7  EtherType     skip 2
 *    8.. IP           IPv4: DSCP, TTL, header checksum; IPv6: traffic
 *                     class, hop limit
 *
 * PAUSE frames are built from nothing in the same slices (an all-zero frame
 * from the scheduler): destination 01:80:c2:00:00:01, the router MAC, 0x8808,
 * then the 802.3x opcode and time, or the 802.1Qbb opcode, class vector and
 * eight class times.
 *
 * Mirroring is not configured, so mirror copies are not edited.
 */
#include <string.h>

#include "mod.h"
#include "pci.h"

/* Key bits. */
#define K_PAUSE		0
#define K_MIR_RX	1
#define K_MIR_TX	2
#define K_VID_EQ	8
#define K_DSTP_CPU	(12 + 1)	/* DST_PORT_TAG bit 1 */
#define K_DSTP_L3	(12 + 4)	/* DST_PORT_TAG bit 4 */
#define K_V1T		22
#define K_V2T		23
#define K_FLAG(n)	(24 + (n))	/* MOD_FLAGS bit n */
#define K_PFC		K_FLAG(0)	/* PAUSE frames: PAUSE_Tag bit 0, class-based */
#define K_CBP(i)	K_FLAG(2 + (i))	/* PAUSE frames: class i paused */

struct cond {
	uint64_t v, m;
};

static struct cond C(void)
{
	struct cond c = { 0, 0 };

	return c;
}

static struct cond is(struct cond c, unsigned bit, unsigned v)
{
	c.m |= 1ull << bit;
	c.v = (c.v & ~(1ull << bit)) | ((uint64_t)(v & 1) << bit);
	return c;
}

/* Every normal frame: not PAUSE, not a mirror copy. */
static struct cond normal(void)
{
	return is(is(is(C(), K_PAUSE, 0), K_MIR_RX, 0), K_MIR_TX, 0);
}

static struct cond pause_frame(void)
{
	return is(is(is(C(), K_PAUSE, 1), K_MIR_RX, 0), K_MIR_TX, 0);
}

/* Command bytes. */
#define CK		0x20u
#define SKIP(n)		((unsigned)((n) - 1))
#define INSERT(n)	(0x40u | ((n) - 1))
#define DELETE(n)	(0x50u | ((n) - 1))
#define REPLACE(n)	(0x80u | ((n) - 1))
#define MASKED(m)	(0x90u | (m))		/* dybble mask */
#define DEC		0xc0u
#define CHECKSUM	0xd0u

/* Value bytes: a constant, or a data channel (Table 5-96) with a type. */
#define V_NONE		0, 0, 0
#define V_CONST(c)	1, 0, (c)
#define V_DATA(s)	2, (s), 0
#define V_XP(s, c)	5, (s), (c)		/* 0xXP: top nibble of data low */
#define V_QY(s, c)	7, (s), (c)		/* 0xQY: bottom nibble of data high */
#define V_XQ(s, c)	4, (s), (c)		/* 0xXQ */
/* Data channels. */
#define D_QOS_PRI	0	/* {QOS.W4, QOS.ISL_PRI} */
#define D_DSCP		1	/* {DSCP, CU} as in the TOS byte */
#define D_VLAN1		16	/* {VPRI1, VID1} */
#define D_VLAN2		17	/* {VPRI2, VID2}; PAUSE frames: PAUSE_TIME1 is 16 */
#define D_TPID1		23	/* MOD_MAP_DATA.W16E */
#define D_TPID2		24	/* MOD_MAP_DATA.W16F */
#define D_MD_W16A	25	/* MOD_DATA.W16A */
#define D_MD_W16B	26	/* MOD_DATA.W16B */
#define D_MD_W16D	28
#define D_MD_W16E	29
#define D_MD_W16F	30
#define D_MD_W8DE	31	/* {MOD_DATA.W8D, W8E} */
#define D_PAUSE_TIME	16

static void cam_put(uint32_t w[4], struct cond c)
{
	const uint64_t all = (1ull << 48) - 1;
	uint64_t key = (c.v & c.m) | (~c.m & all), inv = (~c.v & c.m & all) | (~c.m & all);

	w[0] = (uint32_t)inv;
	w[1] = (uint32_t)(inv >> 32);
	w[2] = (uint32_t)key;
	w[3] = (uint32_t)(key >> 32);
}

/* A command entry: in command slice s, when c, command cmd. Entries added
 * later in a slice take precedence. */
static int command(struct fm_mod *m, unsigned s, struct cond c, unsigned cmd, unsigned jitter)
{
	unsigned e = m->used[s];

	if (e >= FM_MOD_ENTRIES)
		return -1;
	cam_put(m->cam[s][e], c);
	m->cmd[s][e] = (cmd & 0xff) | (jitter & 0x3f) << 8 | 1u << 14;
	m->used[s] = e + 1;
	return 0;
}

/* A value entry: in value slice v, when c, bytes A..D (type, select, const). */
static int value(struct fm_mod *m, unsigned v, struct cond c,
		 unsigned at, unsigned as, unsigned ac, unsigned bt, unsigned bs, unsigned bc,
		 unsigned ct, unsigned cs, unsigned cc, unsigned dt, unsigned ds, unsigned dc)
{
	unsigned s = 17 + v, e = m->used[s];

	if (e >= FM_MOD_ENTRIES)
		return -1;
	cam_put(m->cam[s][e], c);
	m->val[v][e][0] = ac << 24 | bc << 16 | cc << 8 | dc;
	m->val[v][e][1] = (at << 5 | as) << 24 | (bt << 5 | bs) << 16 | (ct << 5 | cs) << 8 | (dt << 5 | ds);
	m->used[s] = e + 1;
	return 0;
}

#define TRY(x) do { if ((x) != 0) return -1; } while (0)

/* Jitter: what the serial modifier's buffer is sized by, accumulated over a
 * frame's commands -- a base for every frame, more for each insert and
 * delete, so a frame that grows or shrinks more gets more room. */
#define J_BASE		25
#define J_INSERT	7
#define J_DELETE	14
#define J_TTL		3
#define J_PAUSE		14
#define J_PFC		49

static int build_normal(struct fm_mod *m, const uint8_t *rmac)
{
	struct cond n = normal(), l3s[2], l3, v4, v6, cpu, f;
	unsigned k;

	/* Routed edits apply on a port that takes them -- or on any port to a
	 * routed frame (flag 14) trapped with flag 20 -- unless the frame is multicast going
	 * back out its own VLAN (VID_EQ). Two conditions, so the entries that
	 * depend on them come in pairs. */
	l3s[0] = is(is(n, K_DSTP_L3, 1), K_VID_EQ, 0);
	l3s[1] = is(is(is(n, K_FLAG(20), 1), K_FLAG(14), 1), K_VID_EQ, 0);

	/* 0, 1: the MACs. */
	TRY(command(m, 0, n, SKIP(6), J_BASE));
	TRY(command(m, 1, n, SKIP(6), 0));
	for (k = 0; k < 2; k++) {
		/* The MACs only on a routed frame (flag 14); under flag 20
		 * towards port 0, only both together. */
		l3 = is(l3s[k], K_FLAG(14), 1);
		if (k == 1)
			l3 = is(is(l3, K_FLAG(16), 1), K_FLAG(17), 1);
		f = is(l3, K_FLAG(17), 1);
		TRY(command(m, 0, f, REPLACE(6), J_BASE));
		TRY(value(m, 0, f, V_DATA(D_MD_W16F), V_DATA(D_MD_W16F), V_DATA(D_MD_W16E), V_DATA(D_MD_W16E)));
		TRY(value(m, 1, f, V_DATA(D_MD_W16D), V_DATA(D_MD_W16D), V_NONE, V_NONE));
		f = is(l3, K_FLAG(16), 1);
		TRY(command(m, 1, f, REPLACE(6), 0));
		TRY(value(m, 2, f, V_CONST(rmac[0]), V_CONST(rmac[1]), V_CONST(rmac[2]), V_CONST(rmac[3])));
		TRY(value(m, 3, f, V_CONST(rmac[4]), V_CONST(rmac[5]), V_NONE, V_NONE));
	}

	/* 2, 3: tags the stored frame carries -- an F64 tag holds the VLAN, so
	 * with one there is no 802.1Q tag to remove. */
	TRY(command(m, 2, is(n, K_FLAG(3), 1), DELETE(8), J_DELETE));
	TRY(command(m, 3, is(is(n, K_FLAG(4), 1), K_FLAG(3), 0), DELETE(4), J_DELETE));

	/* 4: to the CPU, the F64 tag: {ISL priority, MOD_DATA.W8D, VLAN,
	 * MOD_DATA.W16A, MOD_DATA.W16B}. A trap rewrites it, the higher flag
	 * taking precedence: 20 sets DGLORT 0xff85; 18 sets 0xff83 and clears the
	 * VLAN; 5 sets 0xff05 and clears the VLAN -- those two VLAN clears, and
	 * flag 5's code, only on a frame that neither had a tag (flag 4) nor gets
	 * one (V1T). */
	cpu = is(n, K_DSTP_CPU, 1);
	TRY(command(m, 4, cpu, INSERT(8), J_INSERT));
	TRY(value(m, 4, cpu, V_XQ(D_QOS_PRI, 0), V_NONE, V_DATA(D_MD_W8DE), V_NONE));
	TRY(value(m, 5, cpu, V_DATA(D_VLAN1), V_DATA(D_VLAN1), V_DATA(D_MD_W16A), V_DATA(D_MD_W16A)));
	TRY(value(m, 5, is(is(is(cpu, K_FLAG(5), 1), K_V1T, 0), K_FLAG(4), 0), V_CONST(0), V_CONST(0), V_DATA(D_MD_W16A), V_DATA(D_MD_W16A)));
	TRY(value(m, 5, is(is(is(cpu, K_FLAG(18), 1), K_V1T, 0), K_FLAG(4), 0), V_CONST(0), V_CONST(0), V_DATA(D_MD_W16A), V_DATA(D_MD_W16A)));
	TRY(value(m, 5, is(cpu, K_FLAG(20), 1), V_DATA(D_VLAN1), V_DATA(D_VLAN1), V_DATA(D_MD_W16A), V_DATA(D_MD_W16A)));
	TRY(value(m, 6, cpu, V_DATA(D_MD_W16B), V_DATA(D_MD_W16B), V_NONE, V_NONE));
	TRY(value(m, 6, is(is(is(cpu, K_FLAG(5), 1), K_V1T, 0), K_FLAG(4), 0), V_CONST(0xff), V_CONST(0x05), V_NONE, V_NONE));
	TRY(value(m, 6, is(cpu, K_FLAG(18), 1), V_CONST(0xff), V_CONST(0x83), V_NONE, V_NONE));
	TRY(value(m, 6, is(cpu, K_FLAG(20), 1), V_CONST(0xff), V_CONST(0x85), V_NONE, V_NONE));

	/* 5: the VLAN tag, not towards the CPU (the F64 tag carries the VLAN). */
	f = is(is(n, K_DSTP_CPU, 0), K_V1T, 1);
	TRY(command(m, 5, f, INSERT(4), J_INSERT));
	TRY(value(m, 7, f, V_DATA(D_TPID1), V_DATA(D_TPID1), V_DATA(D_VLAN1), V_DATA(D_VLAN1)));

	/* 6: the second VLAN tag, wherever the frame goes. */
	f = is(n, K_V2T, 1);
	TRY(command(m, 6, f, INSERT(4), J_INSERT));
	TRY(value(m, 8, f, V_DATA(D_TPID2), V_DATA(D_TPID2), V_DATA(D_VLAN2), V_DATA(D_VLAN2)));

	/* 7: the EtherType -- and a tag the frame came in with and keeps
	 * (flag 23 without 4): the IP header is past it. */
	TRY(command(m, 7, n, SKIP(2), 0));
	TRY(command(m, 7, is(is(n, K_FLAG(23), 1), K_FLAG(4), 0), SKIP(6), 0));

	for (k = 0; k < 2; k++) {
		l3 = l3s[k];
		/* 8..: IPv4 -- version/IHL and TOS (DSCP rewritten, CU kept), length,
		 * identification and fragment, TTL, protocol, then the checksum,
		 * corrected for the accumulated changes. */
		v4 = is(is(l3, K_FLAG(8), 1), K_FLAG(9), 0);
		TRY(command(m, 8, v4, SKIP(1) | CK, 0));
		TRY(command(m, 9, v4, MASKED(0xe) | CK, 0));
		TRY(value(m, 9, v4, V_DATA(D_DSCP), V_CONST(0), V_CONST(0), V_NONE));
		TRY(command(m, 10, v4, SKIP(6), 0));
		TRY(command(m, 11, v4, SKIP(1) | CK, 0));
		TRY(command(m, 11, is(v4, K_FLAG(14), 1), DEC | CK, J_TTL));
		TRY(command(m, 12, v4, SKIP(1) | CK, 0));
		TRY(command(m, 13, v4, CHECKSUM, 0));

		/* IPv6 -- the traffic class straddles bytes 0 and 1: DSCP's top four
		 * bits to byte 0's low nibble, its low two to byte 1's top; then the
		 * hop limit at byte 7. */
		/* (Not under flag 20 towards port 0: there IPv6 keeps its
		 * traffic class and hop limit; only IPv4 is edited.) */
		if (k == 1)
			continue;
		v6 = is(is(l3, K_FLAG(8), 1), K_FLAG(9), 1);
		TRY(command(m, 8, v6, MASKED(0x3), 0));
		TRY(command(m, 9, v6, MASKED(0x8), 0));
		TRY(value(m, 9, v6, V_XP(D_DSCP, 0), V_QY(D_DSCP, 0), V_NONE, V_NONE));
		TRY(command(m, 10, v6, SKIP(5), 0));
		TRY(command(m, 11, is(v6, K_FLAG(14), 1), DEC, 0));
	}
	return 0;
}

static int build_pause(struct fm_mod *m, const uint8_t *rmac)
{
	struct cond p = pause_frame(), pfc = is(p, K_PFC, 1), x = is(p, K_PFC, 0), z;
	unsigned i, k;

	/* Destination 01:80:c2:00:00:01 and the router MAC. */
	TRY(command(m, 0, p, INSERT(12), J_PAUSE));
	TRY(value(m, 0, p, V_CONST(0x01), V_CONST(0x80), V_CONST(0xc2), V_CONST(0x00)));
	TRY(value(m, 1, p, V_CONST(0x00), V_CONST(0x01), V_CONST(rmac[0]), V_CONST(rmac[1])));
	TRY(value(m, 2, p, V_CONST(rmac[2]), V_CONST(rmac[3]), V_CONST(rmac[4]), V_CONST(rmac[5])));

	/* 802.3x: 0x8808, opcode 0x0001, the pause time -- zero to resume. */
	TRY(command(m, 1, x, INSERT(6), 0));
	TRY(value(m, 3, x, V_CONST(0x88), V_CONST(0x08), V_CONST(0x00), V_CONST(0x01)));
	TRY(value(m, 4, x, V_DATA(D_PAUSE_TIME), V_DATA(D_PAUSE_TIME), V_NONE, V_NONE));
	for (z = x, i = 0; i < 8; i++)
		z = is(z, K_CBP(i), 0);
	TRY(value(m, 4, z, V_CONST(0), V_CONST(0), V_NONE, V_NONE));

	/* 802.1Qbb: 0x8808, opcode 0x0101, every class's time valid, then the
	 * eight class times -- the pause time for a paused class, else zero. */
	TRY(command(m, 1, pfc, INSERT(8), J_PFC));
	TRY(value(m, 3, pfc, V_CONST(0x88), V_CONST(0x08), V_CONST(0x01), V_CONST(0x01)));
	for (i = 2; i <= 8; i++)
		TRY(command(m, i, pfc, INSERT(2), 0));
	/* Class 0 rides in the INSERT 8, value slice 4 bytes C..D; class k >= 1
	 * in slice 4 + (k + 1) / 2, the first or second half. */
	TRY(value(m, 4, pfc, V_CONST(0x00), V_CONST(0xff), V_CONST(0), V_CONST(0)));
	TRY(value(m, 4, is(pfc, K_CBP(0), 1), V_CONST(0x00), V_CONST(0xff), V_DATA(D_PAUSE_TIME), V_DATA(D_PAUSE_TIME)));
	for (k = 1; k < 8; k += 2) {
		unsigned v = 4 + (k + 1) / 2;
		struct cond a = is(pfc, K_CBP(k), 1), b = k + 1 < 8 ? is(pfc, K_CBP(k + 1), 1) : pfc;

		/* four combinations of the two classes this slice carries */
		TRY(value(m, v, pfc, V_CONST(0), V_CONST(0), V_CONST(0), V_CONST(0)));
		TRY(value(m, v, a, V_DATA(D_PAUSE_TIME), V_DATA(D_PAUSE_TIME), V_CONST(0), V_CONST(0)));
		if (k + 1 < 8) {
			TRY(value(m, v, b, V_CONST(0), V_CONST(0), V_DATA(D_PAUSE_TIME), V_DATA(D_PAUSE_TIME)));
			TRY(value(m, v, is(a, K_CBP(k + 1), 1), V_DATA(D_PAUSE_TIME), V_DATA(D_PAUSE_TIME),
				  V_DATA(D_PAUSE_TIME), V_DATA(D_PAUSE_TIME)));
		}
	}
	return 0;
}

int fm_mod_build(struct fm_mod *m, const uint8_t router_mac[6])
{
	memset(m, 0, sizeof *m);
	if (build_normal(m, router_mac) != 0 || build_pause(m, router_mac) != 0)
		return -1;
	return 0;
}

#define MOD_CAM(s, e)	(0x158000u + 0x80u * (s) + 4u * (e))
#define MOD_CMD(r, e)	(0x159000u + 0x20u * (r) + (e))
#define MOD_VAL(r, e)	(0x159400u + 0x40u * (r) + 2u * (e))

int fm_mod_load(struct fm6000 *d, const struct fm_mod *m, unsigned *written)
{
	unsigned s, e, w, n = 0;
	int rv;

	/* Every entry, used or not -- an unused one never matches. Actions
	 * before the CAM, so an entry cannot match before its action is in
	 * place; every word of a multi-word entry, in order. */
	for (s = 0; s < 20; s++)
		for (e = 0; e < FM_MOD_ENTRIES; e++, n++)
			if ((rv = fm_wr(d, MOD_CMD(s, e), m->cmd[s][e])) != FM_OK)
				return rv;
	for (s = 0; s < 15; s++)
		for (e = 0; e < FM_MOD_ENTRIES; e++)
			for (w = 0; w < 2; w++, n++)
				if ((rv = fm_wr(d, MOD_VAL(s, e) + w, m->val[s][e][w])) != FM_OK)
					return rv;
	for (s = 0; s < FM_MOD_SLICES; s++)
		for (e = 0; e < FM_MOD_ENTRIES; e++)
			for (w = 0; w < 4; w++, n++)
				if ((rv = fm_wr(d, MOD_CAM(s, e) + w, m->cam[s][e][w])) != FM_OK)
					return rv;
	if (written != NULL)
		*written = n;
	return FM_OK;
}
