/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NOSaic's parser microcode for the FM6000, generated from the description
 * below. The encoding is the datasheet's (331496-002 section 5.5, Tables
 * 5-3 to 5-6); the state machine is this file's.
 *
 * HOW THE PARSER RUNS. 28 slices, one per 4-byte word of the frame. Slice i
 * looks at the word at byte 4*i - window_shift and at the 32-bit state the
 * previous slice left, matches {state, word} in a 128-entry TCAM (highest
 * matching entry wins, no match is entry 0), and the winning entry's action
 * sets the next state, ORs in flags, copies the word's halfwords into the
 * 44 FIELDS channels, adds them to the checksum, holds the next window back
 * (ShiftNextSlice) or stops. A window that holds the EtherType also holds
 * the first two bytes after it, so the action after an EtherType shifts by
 * two and every L3 header starts on a slice boundary.
 *
 * THE STATE WORD.
 *   [7:0]   node: what the current window holds (N_* below)
 *   [15:8]  the protocol carried by the header being parsed (IP protocol,
 *           IPv6 next header)
 *   [23:16] a counter of header words still to come
 *   [31:24] context: C_* bits, from the port's initial state and from what
 *           has been seen
 *
 * WHAT IT PRODUCES. FIELDS slots follow the datasheet's association table
 * (Table 5-5): DMAC 7/6/5, SMAC 14/13/12, EtherType 15, VID1 1, ISL
 * FTYPE/SGLORT/DGLORT 0/3/4, L3 priority 16, IPv6 flow label 17, L3 length
 * 18, TTL/protocol 19, IPv4 SIP 21/20 and DIP 23/22, IPv6 SIP 33,32,39,38,
 * 37,36,21,20 and DIP 31,30,29,28,35,34,23,22 (the table's DIP row repeats
 * the SIP slots, a typo), L4 ports 24/25. Of the generic channels: 8 holds
 * the TCP offset/flags word or the ICMP type and code, 10/11 UDP payload
 * bytes 4..7, 41 a PTP header's first two bytes, 42 a priority tag's TCI.
 * The flag bits are listed at FL_* below. Both are an interface: the mapper, FFU and action-
 * resolution configuration downstream key on them, so they are chosen to
 * agree with that configuration bit for bit, and checked against it frame
 * by frame (the board's hardware.md says how).
 */
#include <string.h>

#include "pci.h"
#include "portmap.h"
#include "ucode.h"

/* Nodes. */
enum {
	N_DA0 = 0x01,		/* DMAC[0..3] */
	N_DA1 = 0x02,		/* DMAC[4..5] SMAC[0..1], unicast DMAC */
	N_DA1_MC = 0x03,	/*  ... multicast DMAC */
	N_DA1_BC = 0x04,	/*  ... DMAC[0..3] all ones: broadcast if [4..5] are too */
	N_SA1 = 0x05,		/* SMAC[2..5] */
	N_DA1_PTP = 0x09,	/* DMAC[4..5] SMAC[0..1] after DMAC 01:1b:19:00 */
	N_DA1_PDLY = 0x0a,	/*  ... after DMAC 01:80:c2:00 */
	N_ISL0 = 0x06,		/* F64 tag: FTYPE word, VLAN word */
	N_ISL1 = 0x07,		/* F64 tag: SGLORT, DGLORT */
	N_ET = 0x08,		/* EtherType (or an 802.1Q tag's TPID) and two more bytes */
	N_IP4_0 = 0x10,		/* version/IHL, TOS, total length */
	N_IP4_1 = 0x11,		/* identification, flags/fragment offset */
	N_IP4_2 = 0x12,		/* TTL, protocol, checksum */
	N_IP4_SIP = 0x13,
	N_IP4_DIP = 0x14,
	N_IP4_OPT = 0x15,	/* an options word */
	N_IP4_OPTX = 0x16,	/* a word of a header whose IHL is below 5 */
	N_L4_END = 0x17,	/* after one: the parse ends, the L4 header unread */
	N_L4 = 0x20,		/* the first word of the L4 header; protocol in [15:8] */
	N_TCP_SKIP = 0x21,	/* TCP sequence and acknowledgement */
	N_TCP3 = 0x22,		/* TCP data offset, flags, window */
	N_EXT_SKIP = 0x24,	/* the rest of an IPv6 extension header */
	N_UDP1 = 0x25,		/* UDP length, checksum */
	N_UDP2 = 0x26,		/* UDP payload bytes 0..3 */
	N_UDP3 = 0x27,		/* UDP payload bytes 4..7 */
	N_TCP_OPT = 0x28,	/* a TCP options word, or the first payload word */
	N_FRAG1 = 0x29,		/* the second word of an IPv6 fragment header */
	N_FRAG1_NF = 0x2a,	/*  ... of a later fragment's */
	N_L4_NF = 0x2b,		/* the header after a later fragment's fragment header */
	N_IP6_0 = 0x30,		/* version, traffic class, flow label */
	N_IP6_1 = 0x31,		/* payload length, next header, hop limit */
	N_IP6_SIP0 = 0x32,	/* ..0x35 */
	N_IP6_DIP0 = 0x36,	/* ..0x39 */
	N_ARP0 = 0x43,		/* ARP hardware and protocol type */
	N_ARP = 0x40,		/* ARP words before the target address */
	N_ARP_TPA = 0x41,
	N_DEEP = 0x42,		/* a protocol parsed to the full depth (FCoE) */
	N_PTP = 0x44,		/* a PTP header's first word, from the host port */
	N_PTP_UDP1 = 0x45,	/* UDP length/checksum before one */
	N_DEAD = 0x4f,		/* no rules: parsing goes on to the end of the frame
				 * without a result (a TCP data offset below 5) */
};

/* Context bits, state[31:24]. */
#define C_ISL		0x01u	/* the port's frames carry an F64 tag */
#define C_L2ONLY	0x02u	/* the port's frames are parsed to the EtherType only */
#define C_V6		0x04u	/* inside IPv6 */
#define C_NONFIRST	0x08u	/* an IPv4 later fragment: there is no L4 header */
#define C_TAGGED	0x10u	/* one 802.1Q tag seen */
#define C_PTPMAC	0x20u	/* the DMAC is a PTP address (01:1b:19:00:00:00, 01:80:c2:00:00:0e) */
#define C_TAGGED2	0x40u	/* a second 802.1Q tag seen */

/* Flags (HEADER.FLAGS). */
#define FL_ISL_SPECIAL	(1ull << 0)	/* F64 FTYPE bit 15: a special frame */
#define FL_PTP_HOST	(1ull << 2)	/* PTP (Ethernet, or UDP 319/320) from the host port */
#define FL_ISL		(1ull << 3)	/* carried an F64 tag */
#define FL_VLAN		(1ull << 4)	/* has a VLAN, from a tag or the F64 tag */
#define FL_VLAN1	(1ull << 6)	/*  (both bits, as the configuration expects) */
#define FL_IP		(1ull << 8)	/* IPv4 or IPv6 */
#define FL_IPV6		(1ull << 9)
#define FL_DGLORT	(1ull << 10)	/* F64 DGLORT non-zero */
#define FL_MCAST	(1ull << 11)	/* DMAC multicast, not broadcast */
#define FL_BCAST	(1ull << 12)
#define FL_MCIP		(1ull << 13)	/* DIP multicast: 224.0.0.0/4, ff00::/8 */
#define FL_HEADFRAG	(1ull << 14)	/* IP, not a later fragment, not IPv6 ESP */
#define FL_TWO_TAGS	(1ull << 15)	/* a second 802.1Q tag */
#define FL_TCP_CTL	(1ull << 16)	/* TCP SYN, RST, or FIN with ACK */
#define FL_TTL_LOW	(1ull << 17)	/* TTL / hop limit 0 or 1 */
#define FL_PTP_EVENT	(1ull << 18)	/*  ... an event message (messageType bit 3 clear) */
#define FL_PTP_EVENT2	(1ull << 19)	/*  ... with messageType bit 1 set */
#define FL_PRIO_TAG	(1ull << 20)	/* the first 802.1Q tag has VID 0 */
#define FL_L4_NOCK	(1ull << 21)	/* TCP, or UDP with no checksum */
#define FL_UDP		(1ull << 22)
#define FL_TAG		(1ull << 23)	/* an 802.1Q tag in the frame */
#define FL_OPTIONS	(1ull << 24)	/* IPv4 options or an IPv6 hop-by-hop header */
#define FL_ARP		(1ull << 26)
#define FL_FRAGMENT	(1ull << 27)
#define FL_TCP_EST	(1ull << 28)	/* TCP ACK or RST, but not SYN without ACK */
#define FL_ARP_ODD	(1ull << 36)	/* ARP, but not for IPv4 over Ethernet */
#define FL_CSUM		(1ull << 37)	/* check the header checksum (cleared if good) */

/* FIELDS channels. */
enum {
	F_ISL = 0, F_VID1 = 1, F_SGLORT = 3, F_DGLORT = 4,
	F_DMAC_LO = 5, F_DMAC_MID = 6, F_DMAC_HI = 7, F_L4X = 8,
	F_L4P_HI = 10, F_L4P_LO = 11,	/* UDP payload bytes 4..7 */
	F_PTP = 41,			/* PTP header bytes 0..1 */
	F_PRIO_TCI = 42,		/* a priority tag's TCI */
	F_SMAC_LO = 12, F_SMAC_MID = 13, F_SMAC_HI = 14, F_ETYPE = 15,
	F_L3PRI = 16, F_FLOW = 17, F_L3LEN = 18, F_TTLPROT = 19,
	F_IP_LO0 = 20, F_IP_LO1 = 21, F_IP_LO2 = 22, F_IP_LO3 = 23,
	F_L4SRC = 24, F_L4DST = 25,
};

/* An action, before encoding. */
enum { OP_ADD = 0, OP_SET = 1, OP_FD = 2, OP_FD2 = 3 };
struct act {
	uint64_t flags;
	int h0, h1;		/* FIELDS slot for the top / bottom halfword, -1 none */
	unsigned r0, r1;	/* nibble rotations */
	unsigned ben;		/* Byte0..3Enable as bits 0..3 */
	unsigned add;		/* Halfword0Add bit 0, Halfword1Add bit 1 */
	struct { unsigned op, val; } st[4];	/* per state byte; {ADD, 0} keeps */
	unsigned frot;		/* StateFrameRot */
	unsigned pad;		/* LegalPadding */
	unsigned tallow, term, shift;
};

static void put(uint32_t w[4], unsigned lo, unsigned width, uint64_t v)
{
	unsigned i;

	for (i = 0; i < width; i++)
		if (v >> i & 1)
			w[(lo + i) / 32] |= 1u << ((lo + i) % 32);
}

static void encode(uint32_t w[4], const struct act *a)
{
	unsigned n;

	memset(w, 0, 4 * sizeof(*w));
	put(w, 0, 38, a->flags);
	if (a->h0 >= 0)
		put(w, 38, 6, (unsigned)a->h0);
	if (a->h1 >= 0)
		put(w, 44, 6, (unsigned)a->h1);
	put(w, 50, 2, a->r0);
	put(w, 52, 2, a->r1);
	put(w, 54, 4, a->ben);
	put(w, 58, 2, a->add);
	for (n = 0; n < 4; n++) {
		put(w, 60 + 10 * n, 2, a->st[n].op);
		put(w, 62 + 10 * n, 8, a->st[n].val);
	}
	put(w, 100, 2, a->frot);
	put(w, 102, 2, a->pad);
	put(w, 104, 1, a->tallow);
	put(w, 105, 1, a->term);
	put(w, 106, 3, a->shift);
}

/* A TCAM entry over {state, word}: (value, care mask) for each half. */
static int rule(struct fm_ucode *u, unsigned s_lo, unsigned s_hi,
		uint32_t st, uint32_t stm, uint32_t fd, uint32_t fdm,
		const struct act *a)
{
	uint64_t v = ((uint64_t)st << 32) | fd, m = ((uint64_t)stm << 32) | fdm;
	uint64_t key = (v & m) | ~m, inv = (~v & m) | ~m;
	unsigned s;

	for (s = s_lo; s <= s_hi && s < FM_UCODE_SLICES; s++) {
		unsigned e = u->used[s];

		if (e >= FM_UCODE_ENTRIES)
			return -1;
		u->cam[s][e][0] = (uint32_t)inv;
		u->cam[s][e][1] = (uint32_t)(inv >> 32);
		u->cam[s][e][2] = (uint32_t)key;
		u->cam[s][e][3] = (uint32_t)(key >> 32);
		encode(u->ram[s][e], a);
		u->used[s] = e + 1;
	}
	return 0;
}

/* State match helpers: node in [7:0], context bits in [31:24]. */
#define NODE(n)			((uint32_t)(n))
#define NODE_M			0x000000ffu
#define CTX(b)			((uint32_t)(b) << 24)
#define PROTO(p)		((uint32_t)(p) << 8)
#define PROTO_M			0x0000ff00u
#define CTR(c)			((uint32_t)(c) << 16)
#define CTR_M			0x00ff0000u
#define CTR_AFTER_EXT		0x80u	/* the counter, at N_L4 after extension headers */

static struct act A(void)
{
	struct act a;

	memset(&a, 0, sizeof a);
	a.h0 = a.h1 = -1;
	return a;
}

static void go(struct act *a, unsigned node)
{
	a->st[0].op = OP_SET;
	a->st[0].val = node;
}

static void ctr_dec(struct act *a)
{
	a->st[2].op = OP_ADD;
	a->st[2].val = 0xff;
}

static void stop(struct act *a)
{
	a->term = 1;
	a->tallow = 1;
}

#define TRY(x) do { if ((x) != 0) return -1; } while (0)

/* Slices each node can be met in. */
#define S_L3_LO	4u
#define S_ET_LO	3u
#define S_ET_HI	9u
#define S_LAST	(FM_UCODE_SLICES - 1)
#define S_PTP_HI 24u

static int build_l2(struct fm_ucode *u)
{
	struct act a;

	/* DMAC[0..3]. */
	a = A(); a.h0 = F_DMAC_HI; a.h1 = F_DMAC_MID; a.ben = 0xf; go(&a, N_DA1);
	TRY(rule(u, 0, 0, NODE(N_DA0), NODE_M, 0, 0, &a));
	a.st[0].val = N_DA1_MC;
	TRY(rule(u, 0, 0, NODE(N_DA0), NODE_M, 0x01000000u, 0x01000000u, &a));
	a.st[0].val = N_DA1_PTP;
	TRY(rule(u, 0, 0, NODE(N_DA0), NODE_M, 0x011b1900u, 0xffffffffu, &a));
	a.st[0].val = N_DA1_PDLY;
	TRY(rule(u, 0, 0, NODE(N_DA0), NODE_M, 0x0180c200u, 0xffffffffu, &a));
	a.st[0].val = N_DA1_BC;
	TRY(rule(u, 0, 0, NODE(N_DA0), NODE_M, 0xffffffffu, 0xffffffffu, &a));

	/* DMAC[4..5] SMAC[0..1]. */
	a = A(); a.h0 = F_DMAC_LO; a.h1 = F_SMAC_HI; a.ben = 0xf; go(&a, N_SA1);
	TRY(rule(u, 1, 1, NODE(N_DA1), NODE_M, 0, 0, &a));
	a.flags = FL_MCAST;
	TRY(rule(u, 1, 1, NODE(N_DA1_MC), NODE_M, 0, 0, &a));
	TRY(rule(u, 1, 1, NODE(N_DA1_BC), NODE_M, 0, 0, &a));
	TRY(rule(u, 1, 1, NODE(N_DA1_PTP), NODE_M, 0, 0, &a));
	TRY(rule(u, 1, 1, NODE(N_DA1_PDLY), NODE_M, 0, 0, &a));
	a.st[3].op = OP_ADD; a.st[3].val = C_PTPMAC;
	TRY(rule(u, 1, 1, NODE(N_DA1_PTP), NODE_M, 0x00000000u, 0xffff0000u, &a));
	TRY(rule(u, 1, 1, NODE(N_DA1_PDLY), NODE_M, 0x000e0000u, 0xffff0000u, &a));
	a.st[3].op = OP_ADD; a.st[3].val = 0;
	a.flags = FL_BCAST;
	TRY(rule(u, 1, 1, NODE(N_DA1_BC), NODE_M, 0xffff0000u, 0xffff0000u, &a));

	/* SMAC[2..5], then the F64 tag or the EtherType. */
	a = A(); a.h0 = F_SMAC_MID; a.h1 = F_SMAC_LO; a.ben = 0xf; go(&a, N_ET);
	TRY(rule(u, 2, 2, NODE(N_SA1), NODE_M, 0, 0, &a));
	a.st[0].val = N_ISL0;
	TRY(rule(u, 2, 2, NODE(N_SA1) | CTX(C_ISL), NODE_M | CTX(C_ISL), 0, 0, &a));

	/*
	 * The F64 tag. FTYPE word to FIELDS 0; the VLAN word to FIELDS 1 with
	 * the VLAN flags if its VID is non-zero or FTYPE bit 14 says it is
	 * valid, and without them on a special frame (FTYPE bit 15), which sets
	 * its own. A VID of 0 leaves FIELDS 1 at the port's default.
	 */
	a = A(); a.flags = FL_ISL | FL_VLAN | FL_VLAN1; a.h0 = F_ISL; a.h1 = F_VID1;
	a.ben = 0xf; go(&a, N_ISL1);
	TRY(rule(u, 3, 3, NODE(N_ISL0), NODE_M, 0, 0, &a));
	a.flags = FL_ISL; a.ben = 0x3;
	TRY(rule(u, 3, 3, NODE(N_ISL0), NODE_M, 0x00000000u, 0xc0000fffu, &a));
	a.flags = FL_ISL | FL_ISL_SPECIAL; a.ben = 0xf;
	TRY(rule(u, 3, 3, NODE(N_ISL0), NODE_M, 0x80000000u, 0x80000000u, &a));

	/* SGLORT and DGLORT, each only if non-zero: a zero SGLORT leaves FIELDS
	 * 3 at the port's own GLORT. */
	a = A(); a.flags = FL_DGLORT; a.h0 = F_SGLORT; a.h1 = F_DGLORT; a.ben = 0xf;
	go(&a, N_ET);
	TRY(rule(u, 4, 4, NODE(N_ISL1), NODE_M, 0, 0, &a));
	a.flags = 0; a.ben = 0x3;
	TRY(rule(u, 4, 4, NODE(N_ISL1), NODE_M, 0, 0x0000ffffu, &a));
	a.flags = FL_DGLORT; a.ben = 0xc;
	TRY(rule(u, 4, 4, NODE(N_ISL1), NODE_M, 0, 0xffff0000u, &a));
	a.flags = 0; a.ben = 0;
	TRY(rule(u, 4, 4, NODE(N_ISL1), NODE_M, 0, 0xffffffffu, &a));
	return 0;
}

static int build_ethertype(struct fm_ucode *u)
{
	static const uint16_t tpid[] = { 0x8100, 0x88a8 };
	struct act a;
	unsigned i;

	/* Anything else: the EtherType, and stop. */
	a = A(); a.h0 = F_ETYPE; a.ben = 0x3; stop(&a);
	TRY(rule(u, S_ET_LO, S_ET_HI, NODE(N_ET), NODE_M, 0, 0, &a));

	/* FCoE: flagged, and parsed to the full depth. */
	a = A(); a.flags = FL_IPV6; a.h0 = F_ETYPE; a.ben = 0x3; go(&a, N_DEEP);
	TRY(rule(u, S_ET_LO, S_ET_HI, NODE(N_ET), NODE_M, 0x89060000u, 0xffff0000u, &a));

	/* IPv4, IPv6, ARP: the L3 header starts two bytes on. */
	/* An IP EtherType counts only if the header after it carries the
	 * matching version nibble. */
	a = A(); a.flags = FL_IP; a.h0 = F_ETYPE; a.ben = 0x3; a.shift = 2; go(&a, N_IP4_0);
	TRY(rule(u, S_ET_LO, S_ET_HI, NODE(N_ET), NODE_M, 0x08004000u, 0xfffff000u, &a));
	a.flags = FL_IP | FL_IPV6; a.st[0].val = N_IP6_0;
	a.st[3].op = OP_ADD; a.st[3].val = C_V6;
	TRY(rule(u, S_ET_LO, S_ET_HI, NODE(N_ET), NODE_M, 0x86dd6000u, 0xfffff000u, &a));
	a = A(); a.flags = FL_ARP; a.h0 = F_ETYPE; a.ben = 0x3; a.shift = 2; go(&a, N_ARP0);
	a.st[2].op = OP_SET; a.st[2].val = 6;	/* words before the target address */
	TRY(rule(u, S_ET_LO, S_ET_HI, NODE(N_ET), NODE_M, 0x08060000u, 0xffff0000u, &a));

	/* L2-only ports: the EtherType, and stop -- outranking the L3 rules
	 * above, but not the tags below, which an L2-only port still parses. */
	a = A(); a.h0 = F_ETYPE; a.ben = 0x3; stop(&a);
	TRY(rule(u, S_ET_LO, S_ET_HI, NODE(N_ET) | CTX(C_L2ONLY), NODE_M | CTX(C_L2ONLY), 0, 0, &a));

	/* 802.1Q / 802.1ad tags: the first keeps its TCI as VID1. Not after
	 * an F64 tag, which carries the VLAN itself: there a TPID is just the
	 * EtherType. */
	for (i = 0; i < 2; i++) {
		uint32_t t = (uint32_t)tpid[i] << 16;

		a = A(); a.flags = FL_VLAN | FL_VLAN1 | FL_TAG; a.h1 = F_VID1; a.ben = 0xc;
		go(&a, N_ET); a.st[3].op = OP_ADD; a.st[3].val = C_TAGGED;
		TRY(rule(u, S_ET_LO, S_ET_HI, NODE(N_ET), NODE_M | CTX(C_TAGGED | C_ISL),
			 t, 0xffff0000u, &a));
		/* A priority tag (VID 0) carries no VLAN: its TCI goes elsewhere. */
		a.flags |= FL_PRIO_TAG; a.h1 = F_PRIO_TCI;
		TRY(rule(u, S_ET_LO, S_ET_HI, NODE(N_ET), NODE_M | CTX(C_TAGGED | C_ISL),
			 t, 0xffff0fffu, &a));
		a = A(); a.flags = FL_TWO_TAGS; go(&a, N_ET);
		a.st[3].op = OP_ADD; a.st[3].val = C_TAGGED2;
		TRY(rule(u, S_ET_LO, S_ET_HI, NODE(N_ET) | CTX(C_TAGGED),
			 NODE_M | CTX(C_TAGGED | C_TAGGED2 | C_ISL), t, 0xffff0000u, &a));
		/* A third tag is more than the parser follows: stop, with no
		 * EtherType. */
		a = A(); stop(&a);
		TRY(rule(u, S_ET_LO, S_ET_HI, NODE(N_ET) | CTX(C_TAGGED2),
			 NODE_M | CTX(C_TAGGED2 | C_ISL), t, 0xffff0000u, &a));
	}

	/* PTP from the host port, to the PTP multicast address. */
	a = A(); a.h0 = F_ETYPE; a.ben = 0x3; a.shift = 2; go(&a, N_PTP);
	TRY(rule(u, S_ET_LO, S_ET_HI, NODE(N_ET) | CTX(C_ISL | C_PTPMAC),
		 NODE_M | CTX(C_ISL | C_PTPMAC | C_L2ONLY), 0x88f70000u, 0xffff0000u, &a));
	return 0;
}

static int build_ipv4(struct fm_ucode *u)
{
	struct act a;
	unsigned i;

	/* Version/IHL, TOS, length. The counter starts at IHL - 1 (kept with
	 * the version nibble above it, so only the low nibble is tested), and
	 * every header word goes into the checksum. */
	a = A(); a.flags = FL_CSUM; a.h0 = F_L3PRI; a.h1 = F_L3LEN; a.ben = 0xe; a.add = 3;
	go(&a, N_IP4_1); a.st[2].op = OP_FD; a.st[2].val = 0xff; a.frot = 2;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_0), NODE_M, 0, 0, &a));

	/* Identification, flags/offset. Offset non-zero: a later fragment,
	 * no L4 header. Offset zero: the head, a fragment if MF is set. */
	a = A(); a.flags = FL_FRAGMENT; a.add = 3; go(&a, N_IP4_2); ctr_dec(&a);
	a.st[3].op = OP_ADD; a.st[3].val = C_NONFIRST;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_1), NODE_M, 0, 0, &a));
	a.st[3].val = 0; a.flags = FL_HEADFRAG;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_1), NODE_M, 0, 0x00003fffu, &a));
	a.flags = FL_HEADFRAG | FL_FRAGMENT;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_1), NODE_M, 0x00002000u, 0x00003fffu, &a));

	/* TTL, protocol, checksum. The protocol is kept for the L4 header. */
	a = A(); a.h0 = F_TTLPROT; a.ben = 0x3; a.add = 3; go(&a, N_IP4_SIP); ctr_dec(&a);
	a.st[1].op = OP_FD; a.frot = 0;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_2), NODE_M, 0, 0, &a));
	a.flags = FL_TTL_LOW;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_2), NODE_M, 0, 0xfe000000u, &a));

	a = A(); a.h0 = F_IP_LO1; a.h1 = F_IP_LO0; a.ben = 0xf; a.add = 3; go(&a, N_IP4_DIP); ctr_dec(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_SIP), NODE_M, 0, 0, &a));

	/* DIP. With the counter at 1 the header ends here; otherwise options
	 * follow (flagged here, before they are read). */
	a = A(); a.flags = FL_OPTIONS; a.h0 = F_IP_LO3; a.h1 = F_IP_LO2; a.ben = 0xf; a.add = 3;
	go(&a, N_IP4_OPT); ctr_dec(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_DIP), NODE_M, 0, 0, &a));
	a.flags = FL_OPTIONS | FL_MCIP;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_DIP), NODE_M, 0xe0000000u, 0xf0000000u, &a));
	a.flags = 0; go(&a, N_L4);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_DIP) | CTR(1), NODE_M | CTR(0x0f), 0, 0, &a));
	a.flags = FL_MCIP;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_DIP) | CTR(1), NODE_M | CTR(0x0f),
		 0xe0000000u, 0xf0000000u, &a));
	/* IHL below 5 (the counter's low nibble 0 or 12..15 here): the
	 * counter runs on through the nibble's wrap, so IHL n is read as n + 16
	 * words, and the L4 header after it is not parsed. */
	for (i = 0; i < 2; i++) {
		static const uint8_t c[2][2] = { { 0x00, 0x0f }, { 0x0c, 0x0c } };

		a.flags = FL_OPTIONS; go(&a, N_IP4_OPTX);
		TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_DIP) | CTR(c[i][0]), NODE_M | CTR(c[i][1]),
			 0, 0, &a));
		a.flags = FL_OPTIONS | FL_MCIP;
		TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_DIP) | CTR(c[i][0]), NODE_M | CTR(c[i][1]),
			 0xe0000000u, 0xf0000000u, &a));
	}

	/* Options. */
	a = A(); a.flags = FL_OPTIONS; a.add = 3; go(&a, N_IP4_OPT); ctr_dec(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_OPT), NODE_M, 0, 0, &a));
	go(&a, N_L4);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_OPT) | CTR(1), NODE_M | CTR(0x0f), 0, 0, &a));
	a = A(); a.flags = FL_OPTIONS; a.add = 3; go(&a, N_IP4_OPTX); ctr_dec(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_OPTX), NODE_M, 0, 0, &a));
	go(&a, N_L4_END);	/* (a later fragment's never ends) */
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP4_OPTX) | CTR(1),
		 NODE_M | CTR(0x0f) | CTX(C_NONFIRST), 0, 0, &a));
	a = A(); stop(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_L4_END), NODE_M, 0, 0, &a));
	return 0;
}

static int build_ipv6(struct fm_ucode *u)
{
	/* SIP and DIP slots, two per word. */
	static const int sip[4][2] = { { 33, 32 }, { 39, 38 }, { 37, 36 }, { F_IP_LO1, F_IP_LO0 } };
	static const int dip[4][2] = { { 31, 30 }, { 29, 28 }, { 35, 34 }, { F_IP_LO3, F_IP_LO2 } };
	struct act a;
	unsigned i;

	/* Version/traffic class/flow label: rotated so the traffic class is
	 * FIELDS16[7:0] and flow label [19:16] lands in [15:12]. */
	a = A(); a.h0 = F_L3PRI; a.r0 = 3; a.h1 = F_FLOW; a.ben = 0xf; go(&a, N_IP6_1);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP6_0), NODE_M, 0, 0, &a));

	/* Payload length; next header to FIELDS19[7:0] -- the second halfword
	 * is {next header, hop limit}, rotated by 8 so next header is the low
	 * byte, and only that byte written; the hop limit is only tested. */
	a = A(); a.h0 = F_L3LEN; a.h1 = F_TTLPROT; a.r1 = 2; a.ben = 0xb; go(&a, N_IP6_SIP0);
	a.st[1].op = OP_FD; a.frot = 1;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP6_1), NODE_M, 0, 0, &a));
	a.flags = FL_TTL_LOW;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP6_1), NODE_M, 0, 0x000000feu, &a));

	for (i = 0; i < 4; i++) {
		a = A(); a.h0 = sip[i][0]; a.h1 = sip[i][1]; a.ben = 0xf; go(&a, N_IP6_SIP0 + i + 1);
		TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP6_SIP0 + i), NODE_M, 0, 0, &a));
	}
	for (i = 0; i < 4; i++) {
		a = A(); a.h0 = dip[i][0]; a.h1 = dip[i][1]; a.ben = 0xf;
		go(&a, i < 3 ? N_IP6_DIP0 + i + 1 : N_L4);
		TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP6_DIP0 + i), NODE_M, 0, 0, &a));
		if (i == 0) {
			a.flags = FL_MCIP;
			TRY(rule(u, S_L3_LO, S_LAST, NODE(N_IP6_DIP0), NODE_M,
				 0xff000000u, 0xff000000u, &a));
		}
	}

	return 0;
}

/* An IPv6 header that is followed to the next one: {next header, length, ...}.
 * FIELDS19's protocol byte follows the chain ({nh, len} rotated by 8 puts nh
 * in the low byte, the only one written) and the state keeps it. */
static struct act ext_hdr(uint64_t flags, unsigned node)
{
	struct act a = A();

	a.flags = flags; go(&a, node);
	a.h0 = F_TTLPROT; a.r0 = 2; a.ben = 0x2;
	a.st[1].op = OP_FD; a.frot = 3;		/* byte (1 + 3) % 4 = 0: nh */
	return a;
}

/*
 * IPv6 extension headers, the window at node `at` their first word.
 * Hop-by-hop, routing and destination options are 8 octets plus 8 per
 * length unit: 2 words a unit and the one word of the first 8 still to
 * come. AH is 4 octets per unit plus 8: one word a unit and one more. The
 * fragment header is two words, {nh, -, offset << 3 | M} and an
 * identification; after a later fragment's (offset non-zero) there is no
 * upper-layer header, though further extension headers are still followed.
 */
static int build_ext6(struct fm_ucode *u, unsigned at)
{
	static const uint8_t ext6[] = { 0, 43, 60 };	/* hop-by-hop, routing, destination */
	const uint32_t st = NODE(at) | CTX(C_V6), stm = NODE_M | PROTO_M | CTX(C_V6);
	struct act a;
	unsigned i;

	for (i = 0; i < sizeof ext6; i++) {
		a = ext_hdr(ext6[i] == 0 ? FL_OPTIONS : 0, N_EXT_SKIP);
		a.st[2].op = OP_FD2; a.st[2].val = 1;	/* byte 1: length */
		TRY(rule(u, S_L3_LO, S_LAST, st | PROTO(ext6[i]), stm, 0, 0, &a));
	}
	a = ext_hdr(0, N_EXT_SKIP);
	a.st[2].op = OP_FD; a.st[2].val = 1;
	TRY(rule(u, S_L3_LO, S_LAST, st | PROTO(51), stm, 0, 0, &a));

	a = ext_hdr(FL_FRAGMENT, N_FRAG1_NF);
	TRY(rule(u, S_L3_LO, S_LAST, st | PROTO(44), stm, 0, 0, &a));
	a = ext_hdr(FL_HEADFRAG, N_FRAG1);
	TRY(rule(u, S_L3_LO, S_LAST, st | PROTO(44), stm, 0, 0x0000fff8u, &a));
	a = ext_hdr(FL_HEADFRAG | FL_FRAGMENT, N_FRAG1);
	TRY(rule(u, S_L3_LO, S_LAST, st | PROTO(44), stm, 0x00000001u, 0x0000fff9u, &a));
	return 0;
}

/*
 * The first word after the IP header(s), at node `at`. Anything not parsed
 * further ends here -- the frame may end here too (TerminateAllowed). The
 * headers that are parsed further need their words in the frame.
 */
static int l4_proto(struct fm_ucode *u, unsigned at)
{
	struct act a;

	a = A(); a.flags = FL_HEADFRAG; stop(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(at), NODE_M, 0, 0, &a));
	a.flags = 0;				/* ESP */
	TRY(rule(u, S_L3_LO, S_LAST, NODE(at) | PROTO(50), NODE_M | PROTO_M, 0, 0, &a));
	/* 4 and 66 straight after an IPv6 header (the counter is not
	 * CTR_AFTER_EXT): likewise. */
	TRY(rule(u, S_L3_LO, S_LAST, NODE(at) | PROTO(4) | CTX(C_V6),
		 NODE_M | PROTO_M | CTX(C_V6) | CTR(CTR_AFTER_EXT), 0, 0, &a));
	TRY(rule(u, S_L3_LO, S_LAST, NODE(at) | PROTO(66) | CTX(C_V6),
		 NODE_M | PROTO_M | CTX(C_V6) | CTR(CTR_AFTER_EXT), 0, 0, &a));
	a = A(); a.flags = FL_HEADFRAG; a.h0 = F_L4X; a.ben = 0x3; stop(&a);	/* ICMP type, code */
	TRY(rule(u, S_L3_LO, S_LAST, NODE(at) | PROTO(1), NODE_M | PROTO_M, 0, 0, &a));
	TRY(rule(u, S_L3_LO, S_LAST, NODE(at) | PROTO(58) | CTX(C_V6),
		 NODE_M | PROTO_M | CTX(C_V6), 0, 0, &a));

	a = A(); a.flags = FL_HEADFRAG | FL_UDP; a.h0 = F_L4SRC; a.h1 = F_L4DST; a.ben = 0xf;
	go(&a, N_UDP1);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(at) | PROTO(17), NODE_M | PROTO_M, 0, 0, &a));
	a = A(); a.flags = FL_HEADFRAG | FL_L4_NOCK; a.h0 = F_L4SRC; a.h1 = F_L4DST; a.ben = 0xf;
	go(&a, N_TCP_SKIP); a.st[2].op = OP_SET; a.st[2].val = 2;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(at) | PROTO(6), NODE_M | PROTO_M, 0, 0, &a));

	/* PTP over UDP (destination port 319 or 320) from the host port: not
	 * flagged as UDP; its header is parsed as PTP's. */
	a = A(); a.h0 = F_L4SRC; a.h1 = F_L4DST; a.ben = 0xf;
	go(&a, N_PTP_UDP1);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(at) | PROTO(17) | CTX(C_ISL),
		 NODE_M | PROTO_M | CTX(C_ISL), 319, 0x0000ffffu, &a));
	TRY(rule(u, S_L3_LO, S_LAST, NODE(at) | PROTO(17) | CTX(C_ISL),
		 NODE_M | PROTO_M | CTX(C_ISL), 320, 0x0000ffffu, &a));
	return build_ext6(u, at);
}

static int build_l4(struct fm_ucode *u)
{
	/* TCP flags word {offset, flags, window}: the flags byte is [23:16]. */
	static const struct { uint32_t v, m; uint64_t fl; } tcpfl[] = {
		{ 0x00100000u, 0x00100000u, FL_TCP_EST },		/* ACK */
		{ 0x00040000u, 0x00040000u, FL_TCP_CTL | FL_TCP_EST },	/* RST */
		{ 0x00020000u, 0x00020000u, FL_TCP_CTL },		/* SYN */
		{ 0x00120000u, 0x00120000u, FL_TCP_CTL | FL_TCP_EST },	/* SYN ACK */
		{ 0x00110000u, 0x00110000u, FL_TCP_CTL | FL_TCP_EST },	/* FIN ACK */
	};
	struct act a;
	unsigned i;

	TRY(l4_proto(u, N_L4));

	/* An IPv4 later fragment has no L4 header: outranks everything above. */
	a = A(); stop(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_L4) | CTX(C_NONFIRST), NODE_M | CTX(C_NONFIRST), 0, 0, &a));

	/* After an IPv6 later fragment's fragment header. */
	a = A(); stop(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_L4_NF), NODE_M, 0, 0, &a));
	TRY(build_ext6(u, N_L4_NF));

	/* The rest of an extension header, and of a fragment header. The
	 * frame may end in a header's last word (TerminateAllowed without
	 * Terminate): what follows decides whether that is incomplete. */
	a = A(); go(&a, N_EXT_SKIP); ctr_dec(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_EXT_SKIP), NODE_M, 0, 0, &a));
	go(&a, N_L4); a.tallow = 1; a.st[2].op = OP_SET; a.st[2].val = CTR_AFTER_EXT;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_EXT_SKIP) | CTR(1), NODE_M | CTR_M, 0, 0, &a));
	a = A(); go(&a, N_L4); a.tallow = 1; a.st[2].op = OP_SET; a.st[2].val = CTR_AFTER_EXT;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_FRAG1), NODE_M, 0, 0, &a));
	go(&a, N_L4_NF);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_FRAG1_NF), NODE_M, 0, 0, &a));

	/* UDP: length and checksum (none: flagged), then payload bytes 4..7
	 * to FIELDS 10 and 11. */
	a = A(); go(&a, N_UDP2);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_UDP1), NODE_M, 0, 0, &a));
	a.flags = FL_L4_NOCK | FL_UDP;
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_UDP1), NODE_M, 0, 0x0000ffffu, &a));
	a = A(); go(&a, N_UDP3);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_UDP2), NODE_M, 0, 0, &a));
	a = A(); a.h0 = F_L4P_HI; a.h1 = F_L4P_LO; a.ben = 0xf; stop(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_UDP3), NODE_M, 0, 0, &a));

	/* TCP: skip sequence and acknowledgement; then the flags word, whose
	 * data offset (byte 0, the offset in its top nibble) counts the
	 * options words down to the payload. */
	a = A(); go(&a, N_TCP_SKIP); ctr_dec(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_TCP_SKIP), NODE_M, 0, 0, &a));
	go(&a, N_TCP3);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_TCP_SKIP) | CTR(1), NODE_M | CTR_M, 0, 0, &a));
	a = A(); a.h0 = F_L4X; a.ben = 0x3; go(&a, N_TCP_OPT);
	a.st[2].op = OP_FD; a.frot = 2;		/* byte (2 + 2) % 4 = 0 */
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_TCP3), NODE_M, 0, 0, &a));
	for (i = 0; i < sizeof tcpfl / sizeof tcpfl[0]; i++) {
		a.flags = tcpfl[i].fl;
		TRY(rule(u, S_L3_LO, S_LAST, NODE(N_TCP3), NODE_M, tcpfl[i].v, tcpfl[i].m, &a));
	}
	a = A(); go(&a, N_TCP_OPT);
	a.st[2].op = OP_ADD; a.st[2].val = 0xf0;	/* one word less */
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_TCP_OPT), NODE_M, 0, 0, &a));
	a = A(); stop(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_TCP_OPT) | CTR(0x50), NODE_M | CTR(0xf0), 0, 0, &a));
	/* An offset below 5 never reaches the payload. */
	a = A(); go(&a, N_DEAD);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_TCP_OPT), NODE_M | CTR(0xc0), 0, 0, &a));
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_TCP_OPT) | CTR(0x40), NODE_M | CTR(0xf0), 0, 0, &a));

	/* A PTP header: {transportSpecific:messageType, version, ...}, after
	 * the EtherType or after UDP's length and checksum. */
	a = A(); go(&a, N_PTP);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_PTP_UDP1), NODE_M, 0, 0, &a));
	/* (Read up to slice 24: later, the header is left unparsed.) */
	a = A(); a.flags = FL_PTP_HOST; a.h0 = F_PTP; a.ben = 0x3; stop(&a);
	TRY(rule(u, S_L3_LO, S_PTP_HI, NODE(N_PTP), NODE_M, 0, 0, &a));
	a.flags = FL_PTP_HOST | FL_PTP_EVENT;
	TRY(rule(u, S_L3_LO, S_PTP_HI, NODE(N_PTP), NODE_M, 0, 0x0a000000u, &a));
	a.flags = FL_PTP_HOST | FL_PTP_EVENT | FL_PTP_EVENT2;
	TRY(rule(u, S_L3_LO, S_PTP_HI, NODE(N_PTP), NODE_M, 0x02000000u, 0x0a000000u, &a));

	/* ARP: only Ethernet/IPv4 ARP is parsed, down to the target protocol
	 * address. */
	a = A(); a.flags = FL_ARP_ODD; stop(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_ARP0), NODE_M, 0, 0, &a));
	a = A(); go(&a, N_ARP); ctr_dec(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_ARP0), NODE_M, 0x00010800u, 0xffffffffu, &a));
	a = A(); go(&a, N_ARP); ctr_dec(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_ARP), NODE_M, 0, 0, &a));
	go(&a, N_ARP_TPA);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_ARP) | CTR(1), NODE_M | CTR_M, 0, 0, &a));
	a = A(); a.h0 = F_IP_LO3; a.h1 = F_IP_LO2; a.ben = 0xf; stop(&a);
	TRY(rule(u, S_L3_LO, S_LAST, NODE(N_ARP_TPA), NODE_M, 0, 0, &a));
	return 0;
}

int fm_ucode_build(struct fm_ucode *u)
{
	unsigned s;

	memset(u, 0, sizeof *u);
	/* Entry 0 of every slice is the no-match action: change nothing and
	 * require a full word. A frame still being parsed (FCoE, or a node a
	 * slice has no rule for) that ends early is an incomplete header. Its
	 * CAM entry can never match (Key = KeyInvert = 0). */
	for (s = 0; s < FM_UCODE_SLICES; s++) {
		struct act a = A();

		encode(u->ram[s][0], &a);
		u->used[s] = 1;
	}
	if (build_l2(u) || build_ethertype(u) || build_ipv4(u) || build_ipv6(u) || build_l4(u))
		return -1;
	return 0;
}

uint32_t fm_ucode_init_state(enum fm_ucode_port kind)
{
	switch (kind) {
	case FM_UCODE_PORT_ETHERNET:	return NODE(N_DA0);
	case FM_UCODE_PORT_HOST:	return NODE(N_DA0) | CTX(C_ISL);
	case FM_UCODE_PORT_CPU:		return NODE(N_DA0) | CTX(C_ISL | C_L2ONLY);
	case FM_UCODE_PORT_INTERNAL:	return NODE(N_DA0) | CTX(C_L2ONLY);
	default:			return 0;
	}
}

#define PARSER_CAM(s, e)	(0x100000u + 0x400u * (s) + 4u * (e))
#define PARSER_RAM(s, e)	(0x100200u + 0x400u * (s) + 4u * (e))
#define PARSER_INIT_STATE(p)	(0x108000u + 2u * (p))

static enum fm_ucode_port port_kind(unsigned p)
{
	unsigned fp;

	if (p == 0)
		return FM_UCODE_PORT_HOST;
	if (p == 1)
		return FM_UCODE_PORT_CPU;
	if (p == 3)
		return FM_UCODE_PORT_INTERNAL;
	for (fp = 1; fp <= FM6000_FRONT_PORTS; fp++)
		if (fm6000_alta_of[fp] == p)
			return FM_UCODE_PORT_ETHERNET;
	return FM_UCODE_PORT_UNUSED;
}

int fm_ucode_load(struct fm6000 *d, const struct fm_ucode *u, unsigned *written)
{
	unsigned s, e, w, p, n = 0;
	int rv;

	/* Every entry, used or not: an unused one must never match. All four
	 * words of each, lowest first -- an entry commits on its last word. */
	for (s = 0; s < FM_UCODE_SLICES; s++)
		for (e = 0; e < FM_UCODE_ENTRIES; e++) {
			for (w = 0; w < 4; w++)
				if ((rv = fm_wr(d, PARSER_RAM(s, e) + w, u->ram[s][e][w])) != FM_OK)
					return rv;
			for (w = 0; w < 4; w++)
				if ((rv = fm_wr(d, PARSER_CAM(s, e) + w, u->cam[s][e][w])) != FM_OK)
					return rv;
			n += 8;
		}
	for (p = 0; p < 76u; p++) {
		if ((rv = fm_wr(d, PARSER_INIT_STATE(p), fm_ucode_init_state(port_kind(p)))) != FM_OK ||
		    (rv = fm_wr(d, PARSER_INIT_STATE(p) + 1, 0)) != FM_OK)
			return rv;
		n += 2;
	}
	if (written != NULL)
		*written = n;
	return FM_OK;
}
