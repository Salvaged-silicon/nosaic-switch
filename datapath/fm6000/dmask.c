/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Where a frame may go: the GLORT map and the L2 filtering (L2F) tables.
 *
 * The forwarding stages hand this part of the pipeline a destination GLORT;
 * it turns that into a 76-bit destination port mask and filters it
 * (datasheet 331496-002 sections 5.14 and 5.15). Two structures:
 *
 * GLORT_CAM / GLORT_RAM (5.14.2). The highest matching CAM entry names a
 * template: a base index into the destination-mask tables, plus a sub-index
 * taken from the GLORT's low bits. NOSaic's GLORT plan:
 *
 *   0x0000-0x007f   one per port: GLORT g -> index 1 + g. g = 1..52 is front
 *                   panel port g (the parser's source GLORT, porttab.c);
 *                   53 and 54 the internal ports 3 and 1 (lbs.c)
 *   0xe000/4, 0xff00/8   the CPU (index 257)
 *   0xfff8-0xffff   index 258 + GLORT[2:0]: the flood masks below
 *   0x004c          the CPU (index 266)
 *   0x3000-0x30ff   index 0x2f00 + GLORT[7:0]: flood masks for multicast
 *   0x3100-0x5dff   index GLORT[7:0], one block of 256 per range
 *
 * The last three are destinations L2 and L3 action resolution produce; while
 * those stages are the capture's (todo.md), this plan keeps every range they
 * use, as a forwarding chip maps it.
 *
 * L2F (5.15.3). Twelve stages, each a table lookup feeding a DMASK
 * transformer (Table 5-67), chosen per stage by L2F_PROFILE_TABLE[stage,
 * profile]; the profile is L3 action resolution's SetDestMaskCmdProfile.
 * Stages 0-7 are the 4096-entry tables, 8-11 the 256-entry ones:
 *
 *   0-2   index GLORT_DMASK_IDX, table by its top nibble   A = M   the
 *         destination ports (indices up to 12k span three tables)
 *   3     IVID1                                  (state)   ingress VLAN
 *   4     EVID1                                  A &= M    egress VLAN
 *   5     EVID1                                  B = M
 *   6     IVID2                                  A &= M|B
 *   7     source port                            B = M
 *   8, 9  L2L_IT_IDX                             (state)   ingress STP
 *   10    L2L_ET_IDX                             A &= M    egress STP
 *   11    source port                            A &= M    allowed egress
 *
 * "(state)" stages only report the source port's bit to L2 action
 * resolution (ISTATE), which acts on it. Which profiles use which stages is
 * L3 action resolution's convention and is kept equal to it.
 *
 * The tables' contents are ours, from the port map:
 *
 *   destinations   index 1 + g = port g; the flood masks every front port,
 *                  with or without the CPU, as each flood GLORT asks
 *   VLANs          (stages 3-5) VLAN 1 has no members -- a port with no
 *                  other placement sends nowhere; VLAN 4095, the CPU. Every
 *                  other VLAN is written when it is configured (vlan.c,
 *                  routed.c)
 *   spanning tree  (8-10) one instance: index 1 (routed and user VLANs) and
 *                  2 (VLAN 1) forward on every front port and the CPU;
 *                  index 0, an unconfigured VLAN, the CPU only. NOSaic has no
 *                  spanning tree on this board yet
 *   source ports   (11) every port may send to every front port and the
 *                  CPU, and to internal port 3
 *
 * A forwarding chip restricts the last two to the ports it has configured;
 * a port missing from them can link up and never forward. Here every port
 * can, and VLAN membership (stage 4) is what decides.
 *
 * Every table is zeroed at boot (memfill.c); only entries with content are
 * written, as a forwarding chip writes them. Tables 1, 6 and 7 stay zero.
 */
#include <stdint.h>

#include "dmask.h"
#include "pci.h"
#include "portmap.h"
#include "replay.h"

#define GLORT_CAM(i)		(0x00e000u + (i))
#define GLORT_RAM(i)		(0x00e800u + 2u * (i))
#define L2F_4K(t, i)		(0x180000u + 0x4000u * (t) + 4u * (i))	/* 3 words */
#define L2F_256(t, i)		(0x1a0000u + 0x400u * (t) + 4u * (i))	/* 3 words */
#define L2F_PROFILE(st, p)	(0x1a1000u + 0x10u * (st) + (p))
#define LAG_PROFILE(p)		(0x007080u + (p))
#define LAG_FILTERING_CAM	0x007200u			/* 76 x 4 words */
#define EACL_PROFILE(p)		(0x006800u + (p))
#define LBS_PROFILE(p)		(0x014080u + (p))
#define L2F_PROFILE_DEST_ONLY	5u	/* l3ar.h FM_DMASK_DEST_ONLY: no filter stage */

#define CPU_PORT		0u
#define INTERNAL_PORT3		3u
#define INTERNAL_PORT1		1u

struct mask {
	uint32_t w[3];
};

static void set(struct mask *m, unsigned port)
{
	m->w[port / 32u] |= 1u << (port % 32u);
}

static struct mask front(int with_cpu)
{
	struct mask m = { { 0, 0, 0 } };
	unsigned fp;

	for (fp = 1; fp <= FM6000_FRONT_PORTS; fp++)
		set(&m, fm6000_alta_of[fp]);
	if (with_cpu)
		set(&m, CPU_PORT);
	return m;
}

static struct mask only(unsigned port)
{
	struct mask m = { { 0, 0, 0 } };

	set(&m, port);
	return m;
}

static int put(struct fm6000 *d, uint32_t a, struct mask m, unsigned *n)
{
	unsigned w;
	int rv;

	/* every word, lowest first: the entry commits on the last */
	for (w = 0; w < 3; w++, (*n)++)
		if ((rv = fm_wr(d, a + w, m.w[w])) != FM_OK)
			return rv;
	return FM_OK;
}

/* GLORT CAM/RAM. */
struct glort {
	uint16_t value, mask;
	uint16_t base;
	uint8_t sub_a;		/* RangeSubIndexA: length << 4 | offset */
};

#define SUB(len, off)	((uint8_t)((len) << 4 | (off)))

static int glort_map(struct fm6000 *d, unsigned *n)
{
	static struct glort g[64];
	unsigned i, k = 0;
	int rv;

	g[k++] = (struct glort){ 0x0000, 0xff80, 1, SUB(7, 0) };	/* entry 0: matches all anyway */
	g[k++] = (struct glort){ 0xff00, 0xff00, 257, 0 };
	g[k++] = (struct glort){ 0xe000, 0xf000, 257, 0 };
	g[k++] = (struct glort){ 0xfff8, 0xfff8, 258, SUB(3, 0) };
	g[k++] = (struct glort){ 0x004c, 0xffff, 266, 0 };
	g[k++] = (struct glort){ 0x3000, 0xff00, 0x2f00, SUB(8, 0) };
	for (i = 0x31; i <= 0x5d; i++)
		g[k++] = (struct glort){ (uint16_t)(i << 8), 0xff00, 0, SUB(8, 0) };

	for (i = 0; i < k; i++) {
		/* HashCmd 0, DMaskBaseIdx [17:2], RangeSubIndexA [25:18] */
		uint32_t w0 = (uint32_t)g[i].base << 2 | (uint32_t)g[i].sub_a << 18;
		/* a 1 needs Key, a 0 needs KeyInvert; don't-care both */
		uint32_t key = (g[i].value | (uint16_t)~g[i].mask) & 0xffffu;
		uint32_t inv = ((uint16_t)~g[i].value | (uint16_t)~g[i].mask) & 0xffffu;

		/* the template before the CAM entry that selects it */
		if ((rv = fm_wr(d, GLORT_RAM(i), w0)) != FM_OK ||
		    (rv = fm_wr(d, GLORT_RAM(i) + 1, 0)) != FM_OK ||
		    (rv = fm_wr(d, GLORT_CAM(i), key << 16 | inv)) != FM_OK)
			return rv;
		*n += 3;
	}
	return FM_OK;
}

/* L2F_PROFILE_TABLE. */
enum { IS_SRC_PORT = 0, IS_IVID1 = 1, IS_IVID2 = 2, IS_EVID1 = 3, IS_L2L_ET = 8, IS_L2L_IT = 9,
       IS_GLORT_DMASK = 10 };
enum { TS_GLORT_DMASK = 0, TS_CONST0 = 7 };

#define PROFILE(is, ts, tid, a, b, dc) \
	((uint32_t)(is) | (uint32_t)(ts) << 4 | (uint32_t)(tid) << 7 | 1u << 11 | \
	 (uint32_t)(a) << 12 | (uint32_t)(b) << 16 | (uint32_t)(dc) << 19)

static const struct {
	uint16_t profiles;	/* bit p: profile p uses the stage */
	uint32_t cmd;
} stage[12] = {
	{ 0x0fff, PROFILE(IS_GLORT_DMASK, TS_GLORT_DMASK, 0, 1, 0, 1) },
	{ 0x0fff, PROFILE(IS_GLORT_DMASK, TS_GLORT_DMASK, 1, 1, 0, 1) },
	{ 0x0fff, PROFILE(IS_GLORT_DMASK, TS_GLORT_DMASK, 2, 1, 0, 1) },
	{ 0x0e7f, PROFILE(IS_IVID1, TS_CONST0, 0, 0, 0, 0) },
	{ 0x0644, PROFILE(IS_EVID1, TS_CONST0, 0, 2, 0, 5) },
	{ 0x0c42, PROFILE(IS_EVID1, TS_CONST0, 0, 0, 1, 0) },
	{ 0x0c42, PROFILE(IS_IVID2, TS_CONST0, 0, 4, 0, 0) },
	{ 0x0fde, PROFILE(IS_SRC_PORT, TS_CONST0, 0, 0, 1, 0) },
	{ 0x0e7f, PROFILE(IS_L2L_IT, TS_CONST0, 0, 0, 0, 0) },
	{ 0x0e7f, PROFILE(IS_L2L_IT, TS_CONST0, 0, 0, 0, 0) },
	{ 0x064c, PROFILE(IS_L2L_ET, TS_CONST0, 0, 2, 0, 7) },
	{ 0x0fde, PROFILE(IS_SRC_PORT, TS_CONST0, 0, 2, 0, 9) },
};

int fm_dmask_init(struct fm6000 *d, unsigned *written)
{
	const struct mask all = front(1), fronts = front(0), cpu = only(CPU_PORT), none = { { 0, 0, 0 } };
	const struct mask ones = { { 0xffffffffu, 0xffffffffu, 0xffffffffu } };	/* as vlan.c writes it */
	struct mask src = front(1);
	unsigned n = 0, st, p, fp, t;
	int rv;

	set(&src, INTERNAL_PORT3);

	/* Tables before the profiles that look them up, and both before the
	 * GLORT map that sends frames to them. */
	for (fp = 1; fp <= FM6000_FRONT_PORTS; fp++)
		if ((rv = put(d, L2F_4K(0, 1 + fp), only(fm6000_alta_of[fp]), &n)) != FM_OK)
			return rv;
	if ((rv = put(d, L2F_4K(0, 1 + 53), only(INTERNAL_PORT3), &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(0, 1 + 54), only(INTERNAL_PORT1), &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(0, 257), cpu, &n)) != FM_OK ||
	    /* 0xfff8 + k: fffb, fffd, ffff every port and the CPU; fffe the
	     * front ports alone */
	    (rv = put(d, L2F_4K(0, 258 + 3), all, &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(0, 258 + 5), all, &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(0, 258 + 6), fronts, &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(0, 258 + 7), all, &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(0, 266), cpu, &n)) != FM_OK ||
	    /* 0x3000 + k: k = 1, 4, 6 with the CPU, 0 and 5 without */
	    (rv = put(d, L2F_4K(2, 0xf00 + 0), fronts, &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(2, 0xf00 + 1), all, &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(2, 0xf00 + 4), all, &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(2, 0xf00 + 5), fronts, &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(2, 0xf00 + 6), all, &n)) != FM_OK)
		return rv;

	/* VLANs: 1 with no members, 4095 the CPU's. */
	if ((rv = put(d, L2F_4K(3, 1), none, &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(4, 1), none, &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(5, 1), ones, &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(4, 4095), cpu, &n)) != FM_OK ||
	    (rv = put(d, L2F_4K(5, 4095), ones, &n)) != FM_OK)
		return rv;

	/* Spanning tree: index 0 the CPU; 1 and 2 everything. */
	for (t = 0; t < 3; t++)
		if ((rv = put(d, L2F_256(t, 0), cpu, &n)) != FM_OK ||
		    (rv = put(d, L2F_256(t, 1), all, &n)) != FM_OK ||
		    (rv = put(d, L2F_256(t, 2), all, &n)) != FM_OK)
			return rv;

	/* Allowed egress per source port: the CPU ports, internal port 3, and
	 * every front port. */
	if ((rv = put(d, L2F_256(3, CPU_PORT), src, &n)) != FM_OK ||
	    (rv = put(d, L2F_256(3, INTERNAL_PORT1), src, &n)) != FM_OK ||
	    (rv = put(d, L2F_256(3, INTERNAL_PORT3), src, &n)) != FM_OK)
		return rv;
	for (fp = 1; fp <= FM6000_FRONT_PORTS; fp++)
		if ((rv = put(d, L2F_256(3, fm6000_alta_of[fp]), src, &n)) != FM_OK)
			return rv;

	/*
	 * LAG filtering (5.15.5): the LAG mask the GLORT stage computes is
	 * applied after the EACLs, by the transformer LAG_PROFILE_TABLE gives
	 * each DMASK profile -- A &= M, B = M (0x12) for every profile but the
	 * destination-only one, which no filter touches. The mask comes from
	 * LAG_FILTERING_CAM, one 4-word entry per port (rev B silicon, absent
	 * from the register header; 0x7200): all ones matches every hash, so no
	 * port is pruned. This board has no LAGs; when it does, a member's
	 * entry is where its share of the hash goes.
	 */
	if (!fm_pipeline_nosaic)
		goto profiles;		/* the capture's L3AR: its tables (replay.c) */
	for (p = 0; p < 16; p++, n++)
		if ((rv = fm_wr(d, LAG_PROFILE(p), p == L2F_PROFILE_DEST_ONLY ? 0u : 0x12u)) != FM_OK)
			return rv;
	/*
	 * The EACL permit mask (5.15.4) and loopback suppression (5.15.6) are
	 * applied the same way, by the transformer their profile tables give
	 * each DMASK profile: A &= M (2) for every profile but the
	 * destination-only one. LBS_CAM (lbs.c) gives each port its canonical
	 * GLORT, so a frame does not go back out of the port it came in on;
	 * the EACLs permit everything (inert.c, porttab.c).
	 */
	for (p = 0; p < 16; p++, n += 2)
		if ((rv = fm_wr(d, EACL_PROFILE(p), p == L2F_PROFILE_DEST_ONLY ? 0u : 2u)) != FM_OK ||
		    (rv = fm_wr(d, LBS_PROFILE(p), p == L2F_PROFILE_DEST_ONLY ? 0u : 2u)) != FM_OK)
			return rv;
	for (p = 0; p < 4u * 76u; p++, n++)
		if ((rv = fm_wr(d, LAG_FILTERING_CAM + p, 0xffffffffu)) != FM_OK)
			return rv;

profiles:
	for (st = 0; st < 12; st++)
		for (p = 0; p < 16; p++, n++)
			if ((rv = fm_wr(d, L2F_PROFILE(st, p),
					stage[st].profiles >> p & 1 ? stage[st].cmd : 0)) != FM_OK)
				return rv;

	if ((rv = glort_map(d, &n)) != FM_OK)
		return rv;
	if (written != NULL)
		*written = n;
	return FM_OK;
}
