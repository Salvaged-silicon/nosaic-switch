/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NOSaic's L3 action resolution for the FM6000 (datasheet 331496-002
 * section 5.10). The design is the board's pipeline.md, "NOSaic's L3AR and
 * L2AR: the design": L3AR classifies, L2AR disposes. Every frame leaves
 * here with a disposition in ACTION_FLAGS[51:44] -- class [47:44], reason
 * [51:48] (l3ar.h) -- and the channels its class needs set; everything L2
 * (ARP, LLDP, STP, MAC-table results) is L2AR's to act on.
 *
 * THE SETS. Five precedence sets apply in order, a later set's action
 * overriding an earlier one's; in each the highest-numbered matching rule
 * wins; every set's key sees the flags as they entered L3AR.
 *
 *   0  defaults: one rule, always
 *                       keep the parser's 28..0 but 14/16/17/20, and PAUSE
 *                       (35, 34); clear the rest; class SWITCH; every channel passed
 *                       through; L2 lookup SWITCH; DMASK FULL
 *   1  routing: FFU_Route, to the router MAC, not from the CPU
 *        next-hop tag 0          ROUTE: MOD 14/16/17; egress VLAN = next
 *                                hop W12A; DGLORT flood 0xfffe (VLAN
 *                                membership leaves the one port); MOD's
 *                                DMAC = next hop W16C/B/A; no lookup
 *        next-hop tag 4          RECEIVE: to the CPU
 *        tag 0, TTL <= 1         IP_EXCEPTION (TTL): to the CPU, no MOD edit
 *   2  IP on a routed port, not from the CPU
 *        224.0.0.0/24            IP_CONTROL: to the CPU
 *        IPv6 multicast          IP_CONTROL: to the CPU (ND, RA, OSPFv3, MLD)
 *        other IPv4 multicast    DROP
 *        bad header checksum     DROP (CHECKSUM), any port
 *   3  a routed port's unicast to someone else: DROP
 *   4  the source GLORT of a front-port frame, muxed again here: ISL_SGLORT
 *      is the port's only after set 0 ("post-association")
 *      frames from the CPU (sets 1-3 exclude them)
 *        F64 + DGLORT            CPU_DIRECTED: no lookup, to the tag's DGLORT
 *        F64, none               CPU_SWITCHED: looked up as switched
 *
 * One rule wins per set, so a set's rules carry everything they change
 * and nothing else; the defaults live alone in set 0.
 *
 * A routed port is SRC_PORT_ID4 bit 0 (l3ar.h), which fm_routed_port()
 * writes.
 *
 * Every profile table and every rule slot is written: unused rules unable
 * to match, unused profiles zero.
 */
#include <string.h>

#include "l3ar.h"
#include "pci.h"

/* ---- registers ---- */
#define CAM(s, r, k)		(0x10000u + 0x200u * (s) + 0x10u * (r) + 4u * (k))
#define RAM1(s, r)		(0x11200u + 0x40u * (s) + 2u * (r))
#define RAM2(s, r)		(0x11400u + 0x40u * (s) + 2u * (r))
#define RAM3(s, r)		(0x11600u + 0x20u * (s) + (r))
#define RAM4(s, r)		(0x11800u + 0x40u * (s) + 2u * (r))
#define RAM5(s, r)		(0x11a00u + 0x40u * (s) + 2u * (r))
#define SLICE_CFG		0x11000u
#define KEY_CFG			0x11001u
#define ACTION_CFG(s)		(0x11008u + (s))
#define L2L_CMD_PROFILE(p)	(0x30010u + (p))

struct ptab {
	uint32_t base;
	unsigned width, stride, n;
};
enum { P_DGLORT, P_SGLORT, P_CSGLORT, P_VID, P_MA1, P_MA2, P_FID, P_W16ABC, P_W16DEF, P_W16GH,
       P_W8ABCD, P_W8E, P_W8F, P_QOS, P_ALU13, P_ALU46, P_HASHROT, P_POL1, P_POL2, P_POL3, P_N };
static const struct ptab ptab[P_N] = {
	[P_DGLORT] = { 0x11c00u, 2, 2, 32 }, [P_SGLORT] = { 0x11c40u, 2, 2, 32 },
	[P_CSGLORT] = { 0x11e40u, 2, 2, 32 }, [P_VID] = { 0x11dc0u, 2, 2, 32 },
	[P_MA1] = { 0x11d40u, 2, 2, 32 }, [P_MA2] = { 0x11d80u, 2, 2, 32 },
	[P_FID] = { 0x11e00u, 2, 2, 32 }, [P_W16ABC] = { 0x11e80u, 2, 2, 32 },
	[P_W16DEF] = { 0x11ec0u, 2, 2, 32 }, [P_W16GH] = { 0x11f00u, 2, 2, 32 },
	[P_W8ABCD] = { 0x11c80u, 3, 4, 32 }, [P_W8E] = { 0x11d00u, 1, 1, 32 },
	[P_W8F] = { 0x11d20u, 1, 1, 32 }, [P_QOS] = { 0x120c0u, 2, 2, 32 },
	[P_ALU13] = { 0x11f80u, 4, 4, 32 }, [P_ALU46] = { 0x12000u, 4, 4, 32 },
	[P_HASHROT] = { 0x11f40u, 1, 1, 16 }, [P_POL1] = { 0x12080u, 1, 1, 16 },
	[P_POL2] = { 0x12090u, 1, 1, 16 }, [P_POL3] = { 0x120a0u, 1, 1, 16 },
};

/* ---- key fields (L3AR_CAM_KEYS) ---- */
#define K_FLAGS			0	/* [51:0] */
#define K_SRC_PORT_ID4		59	/* [66:59] */
#define K_NEXTHOP_TAG		172	/* [179:172]; ours is [175:172], the next hop's TAG[3:0] --
					   the rest carries other things (EOS tests 0x40, 0x30) */
#define K_FFU_W16A_TOP		156	/* [159:156] */

/* Flags at L3AR input: the parser's (ucode.c FL_*), mapper, FFU, next hop. */
#define F_ISL		3
#define F_IP		8
#define F_IPV6		9
#define F_DGLORT	10
#define F_MCAST		11
#define F_BCAST		12
#define F_MCIP		13
#define F_TTL_LOW	17
#define F_PAUSE		34
#define F_PAUSE_CBP	35
#define F_CSUM		37	/* set: the header checksum failed */
#define F_ROUTER_DMAC	42	/* mapper L2_DMAC_Flag: the router MAC (or VRRP) */
#define F_FFU_ROUTE	46

/* MOD_FLAGS a routed frame carries (mod.c). */
#define M_TTL		14
#define M_SMAC		16
#define M_DMAC		17

/* ---- profiles ---- */
enum { DG_PASS, DG_FLOOD, DG_CPU, DG_FLOOD_ALL };
enum { SG_PASS, SG_FFU_W16A };
enum { VID_PASS, VID_NEXTHOP };
enum { W16DEF_DMAC, W16DEF_NEXTHOP };

/* ---- a rule ---- */
struct cond {
	uint64_t v[4], m[4];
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

#define FLAG(c, f, val)	want(c, K_FLAGS + (f), 1, val)

struct act {
	uint64_t keep, set;		/* flags: AF & keep | set, 52 bits */
	int l2l, dmask;			/* -1: not set */
	int mux[P_N];			/* profile, -1: not muxed */
	int alu46;			/* ALU46 command profile, -1: not set */
};

static void act_init(struct act *a, uint64_t keep, uint64_t set)
{
	unsigned i;

	a->keep = keep;
	a->set = set;
	a->l2l = a->dmask = a->alu46 = -1;
	for (i = 0; i < P_N; i++)
		a->mux[i] = -1;
}

#define FL52		((1ull << 52) - 1)
#define DISP(cls, why)	((uint64_t)(cls) << FM_DISP_SHIFT | (uint64_t)(why) << FM_DISP_REASON_SHIFT)
#define DISP_BITS	(0xffull << FM_DISP_SHIFT)

static void emit(struct fm_l3ar_image *img, uint32_t a, uint32_t v)
{
	if (img->n < sizeof img->addr / sizeof img->addr[0]) {
		img->addr[img->n] = a;
		img->val[img->n] = v;
	}
	img->n++;
}

static void rule(struct fm_l3ar_image *img, unsigned s, unsigned r, const struct cond *c, const struct act *a)
{
	uint32_t r3 = 0, r4[2] = { 0, 0 }, r5[2] = { 0, 0 };
	unsigned k;

#define BIT64(arr, lo, width, val) do { \
		uint64_t _v = (uint64_t)(val); unsigned _b; \
		for (_b = 0; _b < (width); _b++) \
			if (_v >> _b & 1) (arr)[((lo) + _b) / 32] |= 1u << (((lo) + _b) % 32); \
	} while (0)
	if (a->l2l >= 0)
		r3 |= 1u << 3 | (uint32_t)a->l2l << 4;
	if (a->mux[P_MA1] >= 0)
		r3 |= 1u << 8 | (uint32_t)a->mux[P_MA1] << 9;
	if (a->mux[P_MA2] >= 0)
		r3 |= 1u << 14 | (uint32_t)a->mux[P_MA2] << 15;
	if (a->mux[P_VID] >= 0)
		r3 |= 1u << 20 | (uint32_t)a->mux[P_VID] << 21;
	if (a->mux[P_FID] >= 0)
		r3 |= 1u << 26 | (uint32_t)a->mux[P_FID] << 27;
	if (a->alu46 >= 0) {			/* SetAlu46CmdProfile [16], profile [21:17] */
		BIT64(r4, 16, 1, 1);
		BIT64(r4, 17, 5, a->alu46);
	}
	if (a->mux[P_ALU46] >= 0) {		/* MuxOutput_ALU46_OP [28], profile [33:29] */
		BIT64(r4, 28, 1, 1);
		BIT64(r4, 29, 5, a->mux[P_ALU46]);
	}
	if (a->mux[P_QOS] >= 0) {
		BIT64(r4, 49, 1, 1);
		BIT64(r4, 50, 5, a->mux[P_QOS]);
	}
	if (a->mux[P_DGLORT] >= 0) { BIT64(r5, 0, 1, 1); BIT64(r5, 1, 5, a->mux[P_DGLORT]); }
	if (a->mux[P_SGLORT] >= 0) { BIT64(r5, 6, 1, 1); BIT64(r5, 7, 5, a->mux[P_SGLORT]); }
	if (a->mux[P_CSGLORT] >= 0) { BIT64(r5, 12, 1, 1); BIT64(r5, 13, 5, a->mux[P_CSGLORT]); }
	if (a->dmask >= 0) { BIT64(r5, 18, 1, 1); BIT64(r5, 19, 4, a->dmask); }
	if (a->mux[P_W8ABCD] >= 0) { BIT64(r5, 23, 1, 1); BIT64(r5, 24, 5, a->mux[P_W8ABCD]); }
	if (a->mux[P_W8E] >= 0) { BIT64(r5, 29, 1, 1); BIT64(r5, 30, 5, a->mux[P_W8E]); }
	if (a->mux[P_W8F] >= 0) { BIT64(r5, 35, 1, 1); BIT64(r5, 36, 5, a->mux[P_W8F]); }
	if (a->mux[P_W16ABC] >= 0) { BIT64(r5, 41, 1, 1); BIT64(r5, 42, 5, a->mux[P_W16ABC]); }
	if (a->mux[P_W16DEF] >= 0) { BIT64(r5, 47, 1, 1); BIT64(r5, 48, 5, a->mux[P_W16DEF]); }
	if (a->mux[P_W16GH] >= 0) { BIT64(r5, 53, 1, 1); BIT64(r5, 54, 5, a->mux[P_W16GH]); }

	/* Actions first, then the CAM: the entry cannot match before its
	 * action is in place; every word of each, lowest first. */
	emit(img, RAM1(s, r), (uint32_t)(a->keep & 0x3ffffff));
	emit(img, RAM1(s, r) + 1, (uint32_t)(a->set & 0x3ffffff));
	emit(img, RAM2(s, r), (uint32_t)(a->keep >> 26 & 0x3ffffff));
	emit(img, RAM2(s, r) + 1, (uint32_t)(a->set >> 26 & 0x3ffffff));
	emit(img, RAM3(s, r), r3);
	emit(img, RAM4(s, r), r4[0]);
	emit(img, RAM4(s, r) + 1, r4[1]);
	emit(img, RAM5(s, r), r5[0]);
	emit(img, RAM5(s, r) + 1, r5[1]);
	for (k = 0; k < 4; k++) {
		/* a 1 needs Key, a 0 KeyInvert; a don't-care bit has both */
		uint64_t key = c ? c->v[k] | ~c->m[k] : 0, inv = c ? ~c->v[k] | ~c->m[k] : 0;

		emit(img, CAM(s, r, k), (uint32_t)inv);
		emit(img, CAM(s, r, k) + 1, (uint32_t)(inv >> 32));
		emit(img, CAM(s, r, k) + 2, (uint32_t)key);
		emit(img, CAM(s, r, k) + 3, (uint32_t)(key >> 32));
	}
}

/* ---- routed MTU ---- */
#define ALU46_MTU	1u		/* the ALU46 command profile that checks it */
#define ALU_CMD(alu, c, w)	(0x00c000u + 0x40u * (alu) + 2u * (c) + (w))	/* ALU 1..6 = 0..5 */
#define ALU_Y_TABLE(alu, i)	(0x00c200u + 0x10u * (alu) + (i))
#define ALU_SRC_L3_LENGTH	1u	/* X source (Table 5-44): IPv4 total length, IPv6 payload */
#define ALU_SRC_UNUSED		14u
#define ALU_SRC_CONST		15u
#define IPV6_HEADER		40u

unsigned fm_l3ar_mtu_profile(unsigned cls, unsigned v6)
{
	return 1u + 2u * cls + (v6 ? 1u : 0u);		/* profile 0: no operands */
}

/* ALU46_OP_PROFILE: ALU 4 X = the frame's L3 length, Y = the MTU as the
 * L3 length counts it (IPv6 less its fixed header); ALUs 5, 6 gated.
 * Values X4 [15:0] .. Y4 [63:48] .., selects X4 [99:96] X5 X6 Y4 [111:108]
 * Y5 Y6. */
void fm_l3ar_mtu_words(unsigned cls, unsigned v6, unsigned mtu, uint32_t *addr, uint32_t w[4])
{
	unsigned y = mtu >= FM_MTU_NONE ? FM_MTU_NONE : v6 ? (mtu > IPV6_HEADER ? mtu - IPV6_HEADER : 0) : mtu;

	*addr = ptab[P_ALU46].base + ptab[P_ALU46].stride * fm_l3ar_mtu_profile(cls, v6);
	w[0] = 0;
	w[1] = (uint32_t)y << 16;
	w[2] = 0;
	w[3] = ALU_SRC_L3_LENGTH | ALU_SRC_UNUSED << 4 | ALU_SRC_UNUSED << 8 |
	       ALU_SRC_CONST << 12 | ALU_SRC_UNUSED << 16 | ALU_SRC_UNUSED << 20;
}

/*
 * The ALU command tables: every command a NOP (Function 3, no output) but
 * ALU 4's ALU46_MTU, Y - X after SwapXY with every bit kept: MTU minus
 * length, whose overflow (ALU4_Overflow, flag 60) says the frame is too
 * long. Y tables unused (no MapY).
 */
static void alu_tables(struct fm_l3ar_image *img)
{
	unsigned alu, c, i;

	for (alu = 0; alu < 6; alu++) {
		for (c = 0; c < 32; c++) {
			uint32_t w0 = 0, w1 = 3u << (42 - 32);		/* NOP */

			if (alu == 3 && c == ALU46_MTU) {
				w0 = 1u | 0xffffu << 5 | (0xffffu & 0x7fu) << 25;	/* SwapXY, MaskX, MaskY[6:0] */
				w1 = 0xffffu >> 7 | 1u << (42 - 32);			/* MaskY[15:7], SUB */
			}
			emit(img, ALU_CMD(alu, c, 0), w0);
			emit(img, ALU_CMD(alu, c, 1), w1);
		}
		for (i = 0; i < 16; i++)
			emit(img, ALU_Y_TABLE(alu, i), 0);
	}
}

static void mtu_profiles(struct fm_l3ar_image *img)
{
	unsigned cls, v6, k;

	for (cls = 0; cls < FM_MTU_CLASSES; cls++)
		for (v6 = 0; v6 < 2; v6++) {
			uint32_t a, w[4];

			fm_l3ar_mtu_words(cls, v6, FM_MTU_NONE, &a, w);
			for (k = 0; k < 4; k++)
				emit(img, a + k, w[k]);
		}
}

/* ---- profile contents ---- */
static void profile(struct fm_l3ar_image *img, unsigned t, unsigned p, const uint32_t *w)
{
	unsigned k;

	for (k = 0; k < ptab[t].width; k++)
		emit(img, ptab[t].base + ptab[t].stride * p + k, w[k]);
}

static void profiles(struct fm_l3ar_image *img)
{
	unsigned t, p;

	/* every entry zero first, so an unused profile is defined */
	for (t = 0; t < P_N; t++)
		for (p = 0; p < ptab[t].n; p++) {
			static const uint32_t z[4];

			profile(img, t, p, z);
		}
	{
		/* DGLORT: Value [15:0], Mask [31:16], Select [34:32] */
		const uint32_t pass[2] = { 0xffffu << 16, 0 }, flood[2] = { FM_GLORT_FLOOD, 0 },
			       cpu[2] = { FM_GLORT_CPU, 0 };

		profile(img, P_DGLORT, DG_PASS, pass);
		profile(img, P_DGLORT, DG_FLOOD, flood);
		profile(img, P_DGLORT, DG_CPU, cpu);
		{
			const uint32_t all[2] = { FM_GLORT_FLOOD_ALL, 0 };

			profile(img, P_DGLORT, DG_FLOOD_ALL, all);
		}
	}
	{
		/* SGLORT: the tag's (a frame from the CPU), or a front port's
		 * GLORT from FFU_DATA.W16A[11:0] (Src 2, Mask 0x0fff), which the
		 * FFU writes for every front-port frame. CSGLORT: the SGLORT as
		 * resolved (Src 2) -- what learning writes into the MAC table. */
		const uint32_t pass[2] = { 0xffffu << 16, 0 }, ffu[2] = { 0x0fffu << 16, 2 },
			       cs[2] = { 0xffffu << 16, 2 };

		profile(img, P_SGLORT, SG_PASS, pass);
		profile(img, P_SGLORT, SG_FFU_W16A, ffu);
		profile(img, P_CSGLORT, 0, cs);
	}
	{
		/* VID: Select_IVID1 [50:48] .. Select_EVID2 [59:57]; EVID1 = next
		 * hop W12A for a routed frame. That source is Select 3, measured
		 * (every value 0-7 tried on routed transit: only 3 leaves on the
		 * next hop's VLAN; with 2 EVID1 is 0, so the egress VLAN and STP
		 * stages drop the frame). Our datasheet extraction's Table 5-37 rows
		 * read as Src 2: its columns are misaligned there. */
		const uint32_t pass[2] = { 0, 0 }, nh[2] = { 0, 3u << (54 - 32) };

		profile(img, P_VID, VID_PASS, pass);
		profile(img, P_VID, VID_NEXTHOP, nh);
	}
	{
		/* W16DEF: Select D [50:48], E [53:51], F [56:54]; Src 0 the DMAC,
		 * Src 1 the next hop's W16A/B/C */
		const uint32_t dmac[2] = { 0, 0 },
			       nh[2] = { 0, 1u << (48 - 32) | 1u << (51 - 32) | 1u << (54 - 32) };

		profile(img, P_W16DEF, W16DEF_DMAC, dmac);
		profile(img, P_W16DEF, W16DEF_NEXTHOP, nh);
	}
	{
		/* W8ABCD, W8F, QOS: passed through, masks all ones */
		const uint32_t w8[3] = { 0, 0xffffffffu, 0 }, w8f[1] = { 0xffu << 8 },
			       qos[2] = { 0xfffu << 20, 0xffu };

		profile(img, P_W8ABCD, 0, w8);
		profile(img, P_W8F, 0, w8f);
		profile(img, P_QOS, 0, qos);
	}
	/* MA1/MA2 MAC, FID, W16ABC, W16GH, W8E profile 0: all Src 0, which is
	 * the frame's own field (W8E: constant 0, the CPU code L2AR sets) */
}

static void l2l_profiles(struct fm_l3ar_image *img)
{
	/* MA1_FID1_CMD [0], MA1_FID2_CMD [2:1], MA1_CMD [5:3], MA2_FID1_CMD [6],
	 * MA2_FID2_CMD [8:7], MA2_CMD [11:9], HitPrecMask [15:12], [19:16].
	 * MA_CMD bit 0 look up, bit 1 the DGLORT/SGLORT from a hit. */
	const uint32_t prec = 0xeu << 12 | 0xeu << 16;
	unsigned p;

	for (p = 0; p < 16; p++) {
		uint32_t v = 0;

		if (p == FM_L2L_SWITCH)
			v = 1u << 0 | 3u << 3 | 1u << 6 | 1u << 9 | prec;
		else if (p == FM_L2L_NONE)
			v = prec;
		emit(img, L2L_CMD_PROFILE(p), v);
	}
}

int fm_l3ar_build(struct fm_l3ar_image *img)
{
	/* Kept: the parser's flags in 28..0 (L2AR keys on several -- ARP 26,
	 * multicast 11, broadcast 12 -- and MOD on 3, 4, 8, 9, 23), but not
	 * 14, 16, 17, 20, whose parser meanings (head fragment, TCP control,
	 * TTL low, priority tag) would read at MOD as TTL decrement, SMAC and
	 * DMAC rewrite, and a trap code: routing sets 14/16/17 itself. Kept:
	 * PAUSE (35, 34). Cleared: 33..29 and 43..36, which leave L2AR as
	 * FORWARD and TAIL flags (scheduler, policer credit, MAC writes), and
	 * the disposition. L2AR clears 28..24 before its output. */
	const uint64_t keep_mod = (0x1fffffffull & ~(1ull << 14 | 1ull << 16 | 1ull << 17 | 1ull << 20)) |
				  1ull << F_PAUSE | 1ull << F_PAUSE_CBP;
	const uint64_t keep_all_but_disp = FL52 & ~DISP_BITS;
	/* Sets after routing reclassify a frame: they take back routing's MOD
	 * edits with the class, or a frame routed in set 1 and sent to the CPU
	 * or dropped in set 2 would still carry them. */
	const uint64_t keep_unrouted = keep_all_but_disp & ~(1ull << M_TTL | 1ull << M_SMAC | 1ull << M_DMAC);
	struct cond c;
	struct act a;
	unsigned s, r, used[5] = { 0 };

	memset(img, 0, sizeof *img);
	profiles(img);
	l2l_profiles(img);
	mtu_profiles(img);
	alu_tables(img);

#define RULE(set) do { rule(img, (set), used[set], &c, &a); used[set]++; } while (0)
#define NEW() memset(&c, 0, sizeof c)

	/* set 0 */
	NEW();
	act_init(&a, keep_mod, DISP(FM_DISP_SWITCH, 0));
	for (r = 0; r < P_N; r++)
		if (r != P_ALU13 && r != P_ALU46 && r != P_HASHROT && r != P_POL1 && r != P_POL2 && r != P_POL3)
			a.mux[r] = 0;
	/* Unknown destinations flood: the L2 lookup replaces the DGLORT on a
	 * hit and leaves this on a miss. Every front port and the CPU; VLAN
	 * membership leaves the VLAN's (the CPU only where there is an SVI,
	 * and alone in a routed port's VLAN -- so a routed port's broadcast,
	 * ARP among it, reaches the CPU by flooding). */
	a.mux[P_DGLORT] = DG_FLOOD_ALL;
	a.l2l = FM_L2L_SWITCH;
	a.dmask = FM_DMASK_FULL;
	RULE(0);

	/* set 1: routing */
	/* Forward, one rule per egress MTU class (the next hop's TAG[1:0])
	 * and family: each has ALU 4 compute MTU - L3 length (mtu_profiles),
	 * whose overflow -- flag 60 -- L2AR turns into a punt to the CPU. */
	for (r = 0; r < FM_MTU_CLASSES; r++) {
		unsigned v6;

		for (v6 = 0; v6 < 2; v6++) {
			NEW(); FLAG(&c, F_ISL, 0); FLAG(&c, F_FFU_ROUTE, 1); FLAG(&c, F_ROUTER_DMAC, 1);
			FLAG(&c, F_IPV6, v6);
			want(&c, K_NEXTHOP_TAG + 2, 2, 0);	/* TAG[3:2]: forward, not receive */
			want(&c, K_NEXTHOP_TAG, 2, r);		/* TAG[1:0]: the MTU class */
			act_init(&a, keep_all_but_disp,
				 DISP(FM_DISP_ROUTE, 0) | 1ull << M_TTL | 1ull << M_SMAC | 1ull << M_DMAC);
			a.mux[P_VID] = VID_NEXTHOP;
			a.mux[P_DGLORT] = DG_FLOOD;
			a.mux[P_W16DEF] = W16DEF_NEXTHOP;
			a.l2l = FM_L2L_NONE;
			a.dmask = FM_DMASK_FULL;
			a.alu46 = ALU46_MTU;
			a.mux[P_ALU46] = (int)fm_l3ar_mtu_profile(r, v6);
			RULE(1);
		}
	}
	NEW(); FLAG(&c, F_ISL, 0); FLAG(&c, F_FFU_ROUTE, 1); FLAG(&c, F_ROUTER_DMAC, 1);
	want(&c, K_NEXTHOP_TAG, 4, 4);
	act_init(&a, keep_all_but_disp, DISP(FM_DISP_RECEIVE, 0));
	a.mux[P_DGLORT] = DG_CPU;
	a.l2l = FM_L2L_NONE;
	a.dmask = FM_DMASK_DEST_ONLY;
	RULE(1);
	NEW(); FLAG(&c, F_ISL, 0); FLAG(&c, F_FFU_ROUTE, 1); FLAG(&c, F_ROUTER_DMAC, 1);
	FLAG(&c, F_TTL_LOW, 1); want(&c, K_NEXTHOP_TAG + 2, 2, 0);	/* any MTU class */
	act_init(&a, keep_all_but_disp, DISP(FM_DISP_IP_EXCEPTION, FM_REASON_TTL));
	a.mux[P_DGLORT] = DG_CPU;
	a.l2l = FM_L2L_NONE;
	a.dmask = FM_DMASK_DEST_ONLY;
	RULE(1);

	/* set 2: IP on a routed port; bad checksums anywhere. IPv4 multicast
	 * on a routed port goes to the CPU whatever the group, as IPv6's does:
	 * L3_DIP_ID3 reads 0 for 224.0.0.5 (measured, every bit, with all key
	 * sets on), so the mapper's DIP classes cannot tell link-local groups
	 * from the rest here. */
	NEW(); FLAG(&c, F_ISL, 0); FLAG(&c, F_IP, 1); FLAG(&c, F_IPV6, 0); FLAG(&c, F_MCIP, 1);
	want(&c, K_SRC_PORT_ID4, 1, 1);
	act_init(&a, keep_unrouted, DISP(FM_DISP_IP_CONTROL, FM_REASON_LINK_MCAST));
	a.mux[P_DGLORT] = DG_CPU;
	a.l2l = FM_L2L_NONE;
	a.dmask = FM_DMASK_DEST_ONLY;
	RULE(2);
	NEW(); FLAG(&c, F_ISL, 0); FLAG(&c, F_IP, 1); FLAG(&c, F_IPV6, 1); FLAG(&c, F_MCIP, 1);
	want(&c, K_SRC_PORT_ID4, 1, 1);
	act_init(&a, keep_unrouted, DISP(FM_DISP_IP_CONTROL, FM_REASON_LINK_MCAST));
	a.mux[P_DGLORT] = DG_CPU;
	a.l2l = FM_L2L_NONE;
	a.dmask = FM_DMASK_DEST_ONLY;
	RULE(2);
	NEW(); FLAG(&c, F_ISL, 0); FLAG(&c, F_IP, 1); FLAG(&c, F_CSUM, 1);
	act_init(&a, keep_unrouted, DISP(FM_DISP_DROP, FM_REASON_CHECKSUM));
	a.l2l = FM_L2L_NONE;
	RULE(2);

	/* set 3: a routed port's unicast for someone else */
	NEW(); FLAG(&c, F_ISL, 0); FLAG(&c, F_MCAST, 0); FLAG(&c, F_BCAST, 0); FLAG(&c, F_ROUTER_DMAC, 0);
	want(&c, K_SRC_PORT_ID4, 1, 1);
	act_init(&a, keep_unrouted, DISP(FM_DISP_DROP, 0));
	a.l2l = FM_L2L_NONE;
	RULE(3);

	/* set 4: a front port's source GLORT. ISL_SGLORT is the port's only
	 * "post-association": muxed in set 0 it reads 0 for a frame without an
	 * F64 tag, in a later set the port's GLORT (measured: the capture does
	 * all its SGLORT/CSGLORT muxing in set 1; ours in set 0 read 0, and
	 * disabling the capture's set 1 loses the GLORT). So it is muxed here,
	 * not with the defaults. Exclusive with the CPU rules below (F64 = 0). */
	NEW(); FLAG(&c, F_ISL, 0);
	act_init(&a, FL52, 0);
	a.mux[P_SGLORT] = SG_PASS;
	a.mux[P_CSGLORT] = 0;
	RULE(4);

	/* set 4: frames from the CPU. A set of their own, so set 0's defaults
	 * still apply (one rule wins per set) and this only sets the class
	 * and the lookup. */
	NEW(); FLAG(&c, F_ISL, 1); FLAG(&c, F_DGLORT, 0);
	act_init(&a, keep_all_but_disp, DISP(FM_DISP_CPU_SWITCHED, 0));
	RULE(4);
	NEW(); FLAG(&c, F_ISL, 1); FLAG(&c, F_DGLORT, 1);
	act_init(&a, keep_all_but_disp, DISP(FM_DISP_CPU_DIRECTED, 0));
	a.mux[P_DGLORT] = DG_PASS;	/* the tag's own */
	a.l2l = FM_L2L_NONE;
	RULE(4);

	/* every other slot unable to match */
	for (s = 0; s < 5; s++)
		for (r = used[s]; r < 32; r++) {
			act_init(&a, FL52, 0);
			rule(img, s, r, NULL, &a);
		}
	/* no chaining, no slice disabled, every RAM in every set -- and all
	 * four 64-bit key sets enabled (KEY_CFG.EnableKeySet[3:0]). With 0 only
	 * key set 0 is compared: every condition in key sets 1-3 is ignored,
	 * and ISL_SGLORT reaches the actions as 0 (measured: the CPU's F64
	 * W16A read 0 for every port until this was 0xf). */
	emit(img, SLICE_CFG, 0);
	emit(img, KEY_CFG, 0xf);
	for (s = 0; s < 5; s++)
		emit(img, ACTION_CFG(s), 0x1f);
	return img->n <= sizeof img->addr / sizeof img->addr[0] ? 0 : -1;
}

int fm_l3ar_load(struct fm6000 *d, const struct fm_l3ar_image *img, unsigned *written)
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
