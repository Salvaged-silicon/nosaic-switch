/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NOSaic's L2 action resolution for the FM6000 (datasheet 331496-002
 * section 5.17), to the design in the board's pipeline.md: L3AR classifies
 * (the class in ACTION_FLAGS[47:44], l3ar.h), L2AR disposes.
 *
 * What L2AR can still change is narrow, and that keeps this small:
 *
 *   where a frame goes   only by the DMASK transformer (DMT): a constant
 *                        76-bit mask M and a command. Drop = A' = M with
 *                        M = 0; to the CPU = A' = M with M = port 0. A
 *                        DGLORT set here comes after the GLORT lookup and
 *                        changes only the tag the CPU sees.
 *   what MOD is given    MOD_DATA, from the mux sets: passed through --
 *                        W16A the source GLORT, W16B the destination,
 *                        W16D/E/F what L3AR left in ACTION_DATA W16D/E/F
 *                        (a routed frame's next-hop MAC), the rest as is
 *   learning             MA_WriteNew (flag 42) through the flags CAM, with
 *                        the write-back mux giving the entry's precedence
 *                        and GLORT (the MAC and FID are the source
 *                        lookup's own key)
 *   the output flags     the flags CAM: FORWARD_FLAGS (33..24) and TAIL_FLAGS
 *                        but PAUSE (43..36) cleared, whatever arrived -- L3AR
 *                        passes 28..24 for L2AR -- and MA_WriteNew set to learn
 *
 * THE SETS (the highest-numbered matching rule of each set wins; a later
 * set's action overrides an earlier one's):
 *
 *   0  defaults: every mux passed through
 *   1  the destination decision, one rule per frame:
 *        class DROP                          drop
 *        RECEIVE, IP_EXCEPTION, IP_CONTROL   the CPU only
 *        SWITCH, to a control MAC: LLDP / 802.1X, slow protocols, IS-IS
 *                                            the CPU only
 *        SWITCH, to STP, PAUSE, GARP, GMRP, GVRP, PVST+ or another
 *        reserved 01:80:c2:00:00:xx          drop (no spanning tree here)
 *        SWITCH, to the router MAC           the CPU only (an ARP reply, a
 *                                            unicast the FIB did not take)
 *   2  learning: SWITCH, from a port the rule admits (SMASK, kept by
 *      fm_port_learning()), no source-lookup hit, a new entry allowed
 *      (flag 53): tag it; the flags CAM sets MA_WriteNew
 *
 * Mapper MAC classes (mapper.c, DMAC_CAM3) and flags as l3ar.c leaves them.
 * Set 7 is inert.c's; sets 3..6 are unable to match.
 */
#include <string.h>

#include "l2ar.h"
#include "l3ar.h"
#include "pci.h"
#include "replay.h"

/* The pipeline mode (replay.h): set before the replay plays. */
int fm_pipeline_nosaic;

#define CAM(s, r, k)		(0x140000u + 0x800u * (s) + 0x20u * (r) + 4u * (k))	/* 6 x 4 words */
#define CAM_DMASK(s, r, k)	(0x144000u + 0x200u * (s) + 8u * (r) + 4u * (k))	/* 2 x 4 words */
#define RAM(s, r)		(0x145400u + 0x80u * (s) + 2u * (r))
#define SLICE_CFG		0x145000u
#define FLAGS_CAM(c, f)		(0x145c00u + 0x200u * (c) + 4u * (f))
#define FLAGS_POLARITY(c)	(0x145800u + 4u * (c))
#define FLAGS_VALUE(c)		(0x145808u + 4u * (c))
#define DMT(st, p)		(0x146000u + 0x80u * (st) + 4u * (p))		/* 3 words */
/* action tables, four 5-bit profile fields (or 8-bit codes) per word */
#define ACT_CPU_CODE		0x146200u
#define ACT_QOS			0x146600u
#define ACT_MA_WRITEBACK	0x146680u
#define ACT_DGLORT		0x146700u
#define ACT_W16AB		0x146780u
#define ACT_W16CDEF		0x146800u
#define ACT_W8ABCDE		0x146880u
#define ACT_W4			0x146900u
#define ACT_VID			0x146980u
#define ACT_DMASK_IDX		0x146a00u
/* profile tables */
#define P_DGLORT(p)		(0x146d80u + (p))
#define P_W16AB(p)		(0x146dc0u + 2u * (p))
#define P_W16CDEF(p)		(0x146e00u + 4u * (p))
#define P_W8ABCDE(p)		(0x146e80u + 4u * (p))
#define P_W4(p)			(0x146f00u + (p))
#define P_VID(p)		(0x146f20u + (p))
#define P_DMASK_IDX(p)		(0x146f40u + (p))
#define P_QOS(p)		(0x146f80u + 2u * (p))
#define P_MA_WRITEBACK(p)	(0x147000u + 4u * (p))

#define SETS_OURS		7u	/* 0..6; set 7 is inert.c's */
#define RULES			64u

/* key fields (L2AR_CAM_KEYS) */
#define K_SMASK			0	/* [75:0] */
#define K_FLAGS			76	/* [151:76] */
#define K_DMAC_ID3		264	/* [268:264] */
#define K_MA2_HPV		352	/* [355:352] */

#define K_MA2_TAG		178	/* [189:178] */
#define F_WRITE_BACK_OK		52	/* MA2_WriteBackEnabled */
#define F_WRITE_NEW_OK		53	/* MA2_WriteNewEnabled */
#define F_MA_WRITE_BACK		41	/* TAIL_FLAGS MA_WriteBack */
#define F_ALU4_OVERFLOW		60	/* L3AR's MTU check (l3ar.c): MTU < L3 length */
/* MOD's routed edits (mod.c): TTL, source MAC, destination MAC */
#define M_TTL			14
#define M_SMAC			16
#define M_DMAC			17
/* a frame too long for its egress MTU: set 1's tag bit 0 */
#define TAG_MTU			0x01u
#define TAG_MTU_BIT		(8u * 1u + 0u)
#define VID_INGRESS		1u	/* VID profile: L2_VID1 = IVID1 */
#define F_MA_WRITE_NEW		42	/* TAIL_FLAGS MA_WriteNew */
/* A learned entry's TAG bit 0: seen since the sweeper last passed it
 * (aging.c). Learning writes it set; a source hit on an entry the sweeper
 * has cleared writes it back set; the sweeper forgets an entry it finds
 * clear and clears the rest. */
#define MA_TAG_SEEN		1u

/* the mapper's DMAC_CAM3 classes (mapper.c) */
enum { D_ROUTER_ALT = 1, D_STP = 2, D_SLOW = 3, D_LLDP_8021X = 4, D_RESERVED = 5, D_GARP = 6,
       D_ALL_ZERO = 7, D_PAUSE = 8, D_GMRP = 9, D_GVRP = 10, D_ISIS = 11, D_ISIS_DEC = 12,
       D_IP4_MCAST = 13, D_PVST = 14, D_ROUTER = 15 };

/* DMT profiles */
enum { DMT_DROP = 0, DMT_CPU = 1 };
/* the learning FLAGS_TAG: bit 0 of set 2's tag, bit 16 of the 64-bit tag key */
#define TAG_LEARN		0x01u
#define TAG_LEARN_BIT		(8u * FM_L2AR_LEARN_SET + 0u)
/* the refresh FLAGS_TAG: bit 1 of the same set's tag */
#define TAG_REFRESH		0x02u
#define TAG_REFRESH_BIT		(8u * FM_L2AR_LEARN_SET + 1u)

struct cond {
	uint64_t v[6], m[6];
};

static void want(struct cond *c, unsigned lo, unsigned width, uint64_t value)
{
	unsigned b;

	for (b = 0; b < width; b++) {
		unsigned bit = lo + b, w = bit / 64, o = bit % 64;

		c->m[w] |= 1ull << o;
		c->v[w] = (c->v[w] & ~(1ull << o)) | ((value >> b & 1) << o);
	}
}

static void class_is(struct cond *c, unsigned cls)
{
	want(c, K_FLAGS + FM_DISP_SHIFT, 4, cls);
}

struct act {
	uint8_t tag;
	int dmt;		/* -1: none */
	int mux_all;		/* every mux to profile 0 */
	int writeback;		/* MA_WRITEBACK profile 0 */
	int vid;		/* MuxOutput_VID with the rule's ACTION_VID profile */
};

struct img_w {
	struct fm_l2ar_image *img;
};

static void emit(struct fm_l2ar_image *img, uint32_t a, uint32_t v)
{
	if (img->n < sizeof img->addr / sizeof img->addr[0]) {
		img->addr[img->n] = a;
		img->val[img->n] = v;
	}
	img->n++;
}

static void cam_words(const struct cond *c, uint32_t w[24])
{
	unsigned k;

	for (k = 0; k < 6; k++) {
		uint64_t key = c ? c->v[k] | ~c->m[k] : 0, inv = c ? ~c->v[k] | ~c->m[k] : 0;

		w[4 * k] = (uint32_t)inv;
		w[4 * k + 1] = (uint32_t)(inv >> 32);
		w[4 * k + 2] = (uint32_t)key;
		w[4 * k + 3] = (uint32_t)(key >> 32);
	}
}

/* RAM words of a rule */
static void ram_words(const struct act *a, uint32_t w[2])
{
	w[0] = a->tag;
	w[1] = 0;
	if (a->dmt >= 0)
		w[0] |= (uint32_t)a->dmt << 8 | 1u << 16;		/* DMT_PROFILE, TransformDestMask */
	if (a->mux_all)
		/* QOS 24, DGLORT 26, W16AB 27, W16CDEF 28, W8ABCDE 29, W4 30, VID 31, DMASK_IDX 32 */
		w[0] |= 1u << 24 | 1u << 26 | 1u << 27 | 1u << 28 | 1u << 29 | 1u << 30 | 1u << 31,
		w[1] |= 1u << 0;
	if (a->writeback)
		w[0] |= 1u << 25;
	if (a->vid)
		w[0] |= 1u << 31;
}

/* the learning rule's condition for a port set */
static void learn_cond(struct cond *c, const uint32_t ports[3])
{
	unsigned p;

	memset(c, 0, sizeof *c);
	class_is(c, FM_DISP_SWITCH);
	want(c, K_FLAGS + F_WRITE_NEW_OK, 1, 1);
	want(c, K_MA2_HPV + 1, 3, 0);		/* no hit at precedences 1..3 */
	/* SMASK carries one bit, the source port: a port the rule does not
	 * admit must read 0 there, an admitted one is don't-care */
	for (p = 0; p < 76; p++)
		if (!(ports[p / 32] >> (p % 32) & 1))
			want(c, K_SMASK + p, 1, 0);
}

/* the refresh rule's: a learning port's switched frame whose source is a
 * learned entry (hit at precedence 2, none at 3) the sweeper has marked
 * unseen, and the entry may be written back -- write it back seen. At most
 * one write-back per entry per sweep, not one per frame. The same write
 * also takes the frame's source GLORT, so a station that moved is moved
 * by its next frame after a sweep. */
static void refresh_cond(struct cond *c, const uint32_t ports[3])
{
	unsigned p;

	memset(c, 0, sizeof *c);
	class_is(c, FM_DISP_SWITCH);
	want(c, K_FLAGS + F_WRITE_BACK_OK, 1, 1);
	want(c, K_MA2_HPV + 2, 2, 1);		/* hit at precedence 2, not 3 */
	want(c, K_MA2_TAG, 1, 0);		/* MA_TAG_SEEN clear */
	for (p = 0; p < 76; p++)
		if (!(ports[p / 32] >> (p % 32) & 1))
			want(c, K_SMASK + p, 1, 0);
}

void fm_l2ar_learn_cam(const uint32_t learn_ports[3], uint32_t w[24])
{
	struct cond c;

	learn_cond(&c, learn_ports);
	cam_words(&c, w);
}

uint32_t fm_l2ar_learn_cam_addr(void)
{
	return CAM(FM_L2AR_LEARN_SET, FM_L2AR_LEARN_RULE, 0);
}

void fm_l2ar_refresh_cam(const uint32_t learn_ports[3], uint32_t w[24])
{
	struct cond c;

	refresh_cond(&c, learn_ports);
	cam_words(&c, w);
}

uint32_t fm_l2ar_refresh_cam_addr(void)
{
	return CAM(FM_L2AR_LEARN_SET, FM_L2AR_REFRESH_RULE, 0);
}

static void rule(struct fm_l2ar_image *img, unsigned s, unsigned r, const struct cond *c, const struct act *a)
{
	uint32_t w[24], rw[2] = { 0, 0 };
	unsigned k;

	if (a != NULL)
		ram_words(a, rw);
	/* action, empty DMASK key (it matches), then the CAM */
	emit(img, RAM(s, r), rw[0]);
	emit(img, RAM(s, r) + 1, rw[1]);
	for (k = 0; k < 8; k++)
		emit(img, CAM_DMASK(s, r, 0) + k, 0);
	cam_words(c, w);
	for (k = 0; k < 24; k++)
		emit(img, CAM(s, r, 0) + k, w[k]);
}

static void profiles(struct fm_l2ar_image *img)
{
	unsigned p, k;

	for (p = 0; p < 32; p++) {
		/* DGLORT: the GLORT as it is (Mask all ones) */
		emit(img, P_DGLORT(p), p == 0 ? 0xffffu << 16 : 0);
		/* W16AB: W16A = SGLORT (Src 0, Mask all ones), W16B = DGLORT (Src 0) */
		emit(img, P_W16AB(p), p == 0 ? 0xffffu << 16 : 0);
		emit(img, P_W16AB(p) + 1, 0);
		/* W16CDEF: C = ACTION_DATA.W16C (Src 0); D/E/F = ACTION_DATA.W16D/E/F
		 * (Src 1) -- Select D [69:67], E [72:70], F [75:73] */
		for (k = 0; k < 3; k++)
			emit(img, P_W16CDEF(p) + k, p == 0 && k == 2 ? (1u << 3 | 1u << 6 | 1u << 9) : 0);
		/* W8ABCDE: A..D = ACTION_DATA (Src 0), E = CpuCode (Src 0), masks
		 * all ones -- Mask A [47:40] .. E [79:72] */
		emit(img, P_W8ABCDE(p), 0);
		emit(img, P_W8ABCDE(p) + 1, p == 0 ? 0xffffff00u : 0);
		emit(img, P_W8ABCDE(p) + 2, p == 0 ? 0x0000ffffu : 0);
		/* W4, QOS: passed through */
		emit(img, P_W4(p), p == 0 ? (0xfu << 8 | 0xfu << 12) : 0);
		emit(img, P_QOS(p), p == 0 ? 0xfffu << 20 : 0);
		emit(img, P_QOS(p) + 1, p == 0 ? 0xffu : 0);
		/* VID: L2_VID1 = EVID1, L2_VID2 = EVID2 (Src 0) */
		emit(img, P_VID(p), p == VID_INGRESS ? 1u << 24 : 0);	/* Select_L2_VID1 [25:24] */
		/* DMASK_IDX: L2F's (Src 0) */
		emit(img, P_DMASK_IDX(p), 0);
		/* MA_WRITEBACK: Prec 2 (learned), GLORT = CSGLORT (Src 1, Mask all
		 * ones) -- the frame's source GLORT as L3AR resolved it (a front
		 * port's comes from the FFU; ISL_SGLORT is 0 there) -- TAG
		 * MA_TAG_SEEN (Value, Mask 0), DATA 0 */
		emit(img, P_MA_WRITEBACK(p), p == 0 ? (2u | MA_TAG_SEEN << 18) : 0);
		emit(img, P_MA_WRITEBACK(p) + 1, p == 0 ? (0xffffu << (38 - 32)) : 0);
		emit(img, P_MA_WRITEBACK(p) + 2, p == 0 ? 1u << (74 - 64) : 0);
	}
	/* DMT profiles, the same in each of the three stages: drop and the
	 * CPU. ACTION_DROP_CODE [7:0], CmdA [11:8], CmdB [14:12], M [95:20]. */
	for (k = 0; k < 3; k++)
		for (p = 0; p < 32; p++) {
			uint32_t w0 = 0;

			if (p == DMT_DROP || p == DMT_CPU)
				w0 = 1u << 8;			/* CmdA 1: A' = M; CmdB 0: B' = B */
			if (p == DMT_DROP)
				w0 |= 0xd1u;			/* drop code */
			if (p == DMT_CPU)
				w0 |= 1u << 20;			/* M = port 0, the CPU */
			emit(img, DMT(k, p), w0);
			emit(img, DMT(k, p) + 1, 0);
			emit(img, DMT(k, p) + 2, 0);
		}
}

static void actions(struct fm_l2ar_image *img)
{
	unsigned i;

	/* every rule's mux profile 0 and no CPU code (set 7's entries too,
	 * zero as inert.c leaves them) */
	for (i = 0; i < 128; i++) {
		emit(img, ACT_CPU_CODE + i, 0);
		emit(img, ACT_QOS + i, 0);
		emit(img, ACT_MA_WRITEBACK + i, 0);
		emit(img, ACT_DGLORT + i, 0);
		emit(img, ACT_W16AB + i, 0);
		emit(img, ACT_W16CDEF + i, 0);
		emit(img, ACT_W8ABCDE + i, 0);
		emit(img, ACT_W4 + i, 0);
		emit(img, ACT_VID + i, 0);
		emit(img, ACT_DMASK_IDX + i, 0);
	}
}

static void flags_cam(struct fm_l2ar_image *img)
{
	/* The two CAMs apply in order, CAM 1 last. CAM 0 clears, always, every
	 * output flag the scheduler and the tail act on -- FORWARD_FLAGS 33..24
	 * and TAIL_FLAGS 43..36 (not PAUSE, 35/34): this stage is the last
	 * before them, so it does not rely on L3AR having cleared them. CAM 1
	 * then sets 42, MA_WriteNew, when the learning tag is present, and 41,
	 * MA_WriteBack, when the refresh tag is. Every
	 * other entry matches nothing (polarity 0: unchanged). */
	uint32_t val1[3] = { 0, 0, 0 };
	unsigned c, f;

	val1[F_MA_WRITE_NEW / 32] |= 1u << (F_MA_WRITE_NEW % 32);
	val1[F_MA_WRITE_BACK / 32] |= 1u << (F_MA_WRITE_BACK % 32);
	for (c = 0; c < 2; c++) {
		for (f = 0; f < 76; f++) {
			uint64_t key = 0, inv = 0;

			if (c == 0 && ((f >= 24 && f <= 33) || (f >= 36 && f <= 43))) {
				key = inv = ~0ull;
			} else if (c == 1 && f == F_MA_WRITE_NEW) {
				key = ~0ull;
				inv = ~0ull & ~(1ull << TAG_LEARN_BIT);	/* tag bit must be 1 */
			} else if (c == 1 && f == F_MA_WRITE_BACK) {
				key = ~0ull;
				inv = ~0ull & ~(1ull << TAG_REFRESH_BIT);
			} else if (c == 1 && (f == M_TTL || f == M_SMAC || f == M_DMAC)) {
				key = ~0ull;			/* cleared (value 0) */
				inv = ~0ull & ~(1ull << TAG_MTU_BIT);
			}
			emit(img, FLAGS_CAM(c, f), (uint32_t)inv);
			emit(img, FLAGS_CAM(c, f) + 1, (uint32_t)(inv >> 32));
			emit(img, FLAGS_CAM(c, f) + 2, (uint32_t)key);
			emit(img, FLAGS_CAM(c, f) + 3, (uint32_t)(key >> 32));
		}
		/* Each is one 3-word register, committed on its last word
		 * through a staging register they share: all of one, then all
		 * of the other. Interleaved, POLARITY took VALUE's words --
		 * MA_WriteNew then fired on a learning tag's miss, and nothing
		 * was ever learned (measured, install405). */
		for (f = 0; f < 3; f++)
			emit(img, FLAGS_POLARITY(c) + f, 0);
		for (f = 0; f < 3; f++)
			emit(img, FLAGS_VALUE(c) + f, c == 1 ? val1[f] : 0);
	}
}

int fm_l2ar_build(struct fm_l2ar_image *img, const uint32_t learn_ports[3])
{
	static const struct { unsigned cls; int dmac; int dmt; } dest[] = {
		{ FM_DISP_DROP, -1, DMT_DROP },
		{ FM_DISP_RECEIVE, -1, DMT_CPU },
		{ FM_DISP_IP_EXCEPTION, -1, DMT_CPU },
		{ FM_DISP_IP_CONTROL, -1, DMT_CPU },
		{ FM_DISP_SWITCH, D_LLDP_8021X, DMT_CPU },
		{ FM_DISP_SWITCH, D_SLOW, DMT_CPU },
		{ FM_DISP_SWITCH, D_ISIS, DMT_CPU },
		{ FM_DISP_SWITCH, D_ISIS_DEC, DMT_CPU },
		{ FM_DISP_SWITCH, D_STP, DMT_DROP },
		{ FM_DISP_SWITCH, D_RESERVED, DMT_DROP },
		{ FM_DISP_SWITCH, D_GARP, DMT_DROP },
		{ FM_DISP_SWITCH, D_PAUSE, DMT_DROP },
		{ FM_DISP_SWITCH, D_GMRP, DMT_DROP },
		{ FM_DISP_SWITCH, D_GVRP, DMT_DROP },
		{ FM_DISP_SWITCH, D_PVST, DMT_DROP },
		{ FM_DISP_SWITCH, D_ROUTER, DMT_CPU },
		{ FM_DISP_SWITCH, D_ROUTER_ALT, DMT_CPU },
	};
	struct cond c;
	struct act a;
	unsigned s, r, used[SETS_OURS] = { 0 };

	memset(img, 0, sizeof *img);
	profiles(img);
	actions(img);
	flags_cam(img);

	/* set 0: always, every mux passed through */
	memset(&c, 0, sizeof c);
	memset(&a, 0, sizeof a);
	a.dmt = -1;
	a.mux_all = 1;
	rule(img, 0, used[0]++, &c, &a);

	/* set 1: the destination decision */
	for (r = 0; r < sizeof dest / sizeof dest[0]; r++) {
		memset(&c, 0, sizeof c);
		class_is(&c, dest[r].cls);
		if (dest[r].dmac >= 0)
			want(&c, K_DMAC_ID3, 5, (uint64_t)dest[r].dmac);
		memset(&a, 0, sizeof a);
		a.dmt = dest[r].dmt;
		rule(img, 1, used[1]++, &c, &a);
	}
	/* set 1: a routed frame too long for its egress MTU (L3AR's ALU 4
	 * says so) goes to the CPU instead, unedited -- the flags CAM clears
	 * routing's MOD edits on this tag -- and on its ingress VLAN, so it
	 * reaches the tap it came in on. The kernel then sends the ICMP
	 * "fragmentation needed" / "packet too big", or fragments it. */
	memset(&c, 0, sizeof c);
	class_is(&c, FM_DISP_ROUTE);
	want(&c, K_FLAGS + F_ALU4_OVERFLOW, 1, 1);
	memset(&a, 0, sizeof a);
	a.dmt = DMT_CPU;
	a.tag = TAG_MTU;
	a.vid = 1;
	{
		unsigned mr = used[1];

		rule(img, 1, used[1]++, &c, &a);
		/* ACTION_VID packs four rules' VID profiles, 5 bits each, by
		 * {set, rule}: this rule's alone is set in its entry */
		emit(img, ACT_VID + (64u * 1u + mr) / 4u, VID_INGRESS << (5u * (mr % 4u)));
	}

	/* set 2: learning */
	learn_cond(&c, learn_ports);
	memset(&a, 0, sizeof a);
	a.dmt = -1;
	a.tag = TAG_LEARN;
	a.writeback = 1;
	rule(img, FM_L2AR_LEARN_SET, used[FM_L2AR_LEARN_SET]++, &c, &a);
	/* set 2: refreshing a learned entry's age (exclusive with learning:
	 * a hit, not a miss) */
	refresh_cond(&c, learn_ports);
	memset(&a, 0, sizeof a);
	a.dmt = -1;
	a.tag = TAG_REFRESH;
	a.writeback = 1;
	rule(img, FM_L2AR_LEARN_SET, used[FM_L2AR_LEARN_SET]++, &c, &a);

	for (s = 0; s < SETS_OURS; s++)
		for (r = used[s]; r < RULES; r++)
			rule(img, s, r, NULL, NULL);
	emit(img, SLICE_CFG, 0);
	return img->n <= sizeof img->addr / sizeof img->addr[0] ? 0 : -1;
}

int fm_l2ar_load(struct fm6000 *d, const struct fm_l2ar_image *img, unsigned *written)
{
	unsigned i;
	int rv;

	for (i = 0; i < img->n; i++)
		if ((rv = fm_wr(d, img->addr[i], img->val[i])) != FM_OK)
			return rv;
	if (written != NULL)
		*written = img->n;
	return FM_OK;
}
