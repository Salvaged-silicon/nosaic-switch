/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NOSaic's FFU, under its own L3AR (the default; not with pipeline-capture): the scenario stage
 * that decides which frames the FIB lookups see, and nothing else.
 *
 * The FFU runs two lookups for NOSaic (routed.c): the IPv4 FIB in BST slice 3
 * (root key 15) and the IPv6 FIB as a 128-bit chain over CAM slices 12..15,
 * whose rules carry case 2 in their top two key bits. Everything else the
 * FFU can do -- ACLs, traps, multicast routing -- NOSaic does not use here:
 * the control plane is classified by our L3AR (l3ar.c). So:
 *
 *   SCENARIO_FLAGS (MAPPER_SCENARIO_FLAGS_CFG, 5.6.8): six of ACTION_FLAGS,
 *       bit 0  8  IP            (parser, ucode.c)
 *       bit 1  9  IPv6
 *       bit 2  13 IP multicast destination
 *       bit 3  40 SRC_PORT_Flag1: a front port (porttab.c, routed.c: set
 *                 for every front port, clear for the CPU's)
 *       bit 4  42 L2_DMAC_Flag: the router MAC (mapper.c)
 *       bit 5  43 L2_VID1_Flag: a VLAN NOSaic configured (routed.c, vlan.c)
 *     the other ten select flag 0 and every scenario ignores them.
 *
 *   The scenario key (Table 5-12): [15:0] SCENARIO_FLAGS, [23:16]
 *   SRC_PORT_ID3, [27:24] L2_DMAC_ID1, [31:28] the VID tags -- only the
 *   flags are used.
 *
 *   One scenario per lookup, entry 0 of the slices' scenario CAMs: unicast
 *   IP of the family, from a front port, to the router MAC, on a configured
 *   VLAN. Every other entry never matches (Key = KeyInvert = 0), so no other
 *   frame is looked up in these slices at all.
 *
 *   IPv6, CAM slices 12..15, case 2: each slice's key is one 32-bit chunk of
 *   the destination address -- byte-mux groups 0, 2, 32 and 34 are DIP
 *   [31:0], [63:32], [95:64] and [127:96], with Top4Mux 1 on the low slice
 *   (measured: routed.c's rules, written for exactly those chunks, match
 *   under this configuration). 12 starts the compare and the exclusion set,
 *   15 carries the one action.
 *
 *   IPv4, BST slice 3: byte-mux group 0 (DIP[31:0]) with Top4Mux 23, root
 *   key 15 valid, every nybble compared, one action, its own chain and set.
 *   BST slices 0-2 are off; routed.c keeps slice 2 empty and never used 0-1.
 *
 *   The replay writes none of the FFU (replay.c), so the IPv4 slice's root
 *   key is written here too.
 *
 *   Slice enables: CAM 12-14 lookup only, 15 lookup and action; BST 3 valid.
 *
 * Every scenario register, the root keys and the enables are shadowed: the
 * writes take effect on the FFU_ATOMIC_APPLY strobes, 1 for the CAM slices
 * and 2 for the BST, written last.
 */
#include <string.h>

#include "ffu_own.h"
#include "pci.h"

#define SFLAGS_CFG(w)		(0x123e00u + (w))		/* 4 words */
#define SLICE_SCN_CAM(s, sc, w)	(0x381800u + 0x4000u * (s) + 2u * (sc) + (w))
#define SLICE_SCN_CFG(s, sc, w)	(0x381840u + 0x4000u * (s) + 2u * (sc) + (w))
#define SLICE_MASTER_VALID(s)	(0x381880u + 0x4000u * (s))
#define BST_SCN_CAM(b, sc, w)	(0x30c000u + 0x10000u * (b) + 2u * (sc) + (w))
#define BST_SCN_CFG1(b, sc)	(0x30c040u + 0x10000u * (b) + (sc))
#define BST_SCN_CFG2(b, sc)	(0x30c060u + 0x10000u * (b) + (sc))
#define BST_MASTER_VALID(b)	(0x30c0a0u + 0x10000u * (b))
#define BST_ROOT_KEYS(b, r, w)	(0x30c080u + 0x10000u * (b) + 2u * (r) + (w))
#define FFU_ATOMIC_APPLY	0x3f0000u
#define FFU_APPLY_CAM		1u
#define FFU_APPLY_BST		2u

/* SCENARIO_FLAGS bits (the order of the table above) */
enum { S_IP, S_IPV6, S_MCIP, S_FRONT, S_RMAC, S_VLAN };
static const uint8_t sflag_src[6] = { 8, 9, 13, 40, 42, 43 };

#define V6_FIRST	12u
#define V6_LAST		15u
#define V6_CASE		2u
#define BST_V4		3u
#define BST_V4_ROOT	15u

/* byte-mux group and Top4Mux per IPv6 slice, 12..15 */
static const struct { uint8_t group, top4; } v6_key[4] = { { 0, 1 }, { 2, 0 }, { 32, 0 }, { 34, 0 } };

static void emit(struct fm_ffu_image *img, uint32_t a, uint32_t v)
{
	if (img->n < sizeof img->addr / sizeof img->addr[0]) {
		img->addr[img->n] = a;
		img->val[img->n] = v;
	}
	img->n++;
}

/* A scenario CAM entry {KeyInvert, Key} wanting the flags in one set and
 * clear in zero, the rest of the key don't-care. */
static void scn_key(uint32_t w[2], unsigned one, unsigned zero)
{
	w[0] = ~one & 0xffffffffu;	/* KeyInvert: 0 where the bit must be 1 */
	w[1] = ~zero & 0xffffffffu;	/* Key: 0 where it must be 0 */
}

static uint32_t mux4(unsigned g)
{
	return (uint32_t)g | (uint32_t)g << 6 | (uint32_t)g << 12 | (uint32_t)g << 18;
}

int fm_ffu_own_build(struct fm_ffu_image *img)
{
	const unsigned routed = 1u << S_IP | 1u << S_FRONT | 1u << S_RMAC | 1u << S_VLAN;
	uint32_t cam[2], w[4] = { 0, 0, 0, 0 };
	unsigned i, s, sc;

	memset(img, 0, sizeof *img);

	for (i = 0; i < sizeof sflag_src; i++)
		w[i / 4] |= (uint32_t)sflag_src[i] << (8 * (i % 4));
	for (i = 0; i < 4; i++)
		emit(img, SFLAGS_CFG(i), w[i]);

	/* IPv6: CAM slices 12..15 */
	scn_key(cam, routed | 1u << S_IPV6, 1u << S_MCIP);
	for (s = V6_FIRST; s <= V6_LAST; s++) {
		unsigned k = s - V6_FIRST;
		uint32_t c0 = mux4(v6_key[k].group) | (uint32_t)v6_key[k].top4 << 24;
		uint32_t c1 = 1u << (34 - 32) | 1u << (35 - 32) | V6_CASE << (36 - 32);	/* ValidLow, ValidHigh, Case */

		if (s == V6_FIRST)
			c0 |= 1u << 29 | 1u << 30;		/* StartCompare, StartSet */
		if (s == V6_LAST)
			c1 |= 1u;				/* ActionLength 1 */
		for (sc = 0; sc < 32; sc++) {
			emit(img, SLICE_SCN_CAM(s, sc, 0), sc == 0 ? cam[0] : 0);
			emit(img, SLICE_SCN_CAM(s, sc, 1), sc == 0 ? cam[1] : 0);
			emit(img, SLICE_SCN_CFG(s, sc, 0), sc == 0 ? c0 : 0);
			emit(img, SLICE_SCN_CFG(s, sc, 1), sc == 0 ? c1 : 0);
		}
		emit(img, SLICE_MASTER_VALID(s), s == V6_LAST ? 3u : 1u);
	}

	/* IPv4: BST slice 3; 0-2 off */
	scn_key(cam, routed, 1u << S_IPV6 | 1u << S_MCIP);
	for (s = 0; s < 4; s++) {
		for (sc = 0; sc < 32; sc++) {
			int on = s == BST_V4 && sc == 0;

			emit(img, BST_SCN_CAM(s, sc, 0), on ? cam[0] : 0);
			emit(img, BST_SCN_CAM(s, sc, 1), on ? cam[1] : 0);
			emit(img, BST_SCN_CFG1(s, sc), on ? mux4(0) | 23u << 24 : 0);
			emit(img, BST_SCN_CFG2(s, sc), on ? 1u << BST_V4_ROOT | 0xffu << 16 |	/* root key, nybbles */
							 1u << 24 | 1u << 26 | 1u << 28	/* ActionLength 1, StartCompare, StartSet */
							 : 0);
		}
		emit(img, BST_MASTER_VALID(s), s == BST_V4 ? 1u : 0u);
	}
	/* Slice 3's root key 15: Key 0, the lowest address, so every key lies
	 * above it; Top4Key 1 / Top4KeyInvert 0xe, the top nibble the scenario's
	 * Top4Mux 23 gives; partition 14. fm_fib_program() keeps the rest and
	 * flips the partition between 14 and 15 on every update. */
	emit(img, BST_ROOT_KEYS(BST_V4, BST_V4_ROOT, 0), 0);
	emit(img, BST_ROOT_KEYS(BST_V4, BST_V4_ROOT, 1), 0xeu | 1u << 4 | 14u << 8);

	/* The strobe is per engine: 1 commits the CAM slices' shadowed
	 * registers, 2 the BST's (routed.c strobes 2 after every IPv4 update).
	 * Measured: with only 1, the BST kept its old scenarios and root key --
	 * and fm_fib_program(), reading the live root key back as 0, wrote its
	 * partition over ours, so no IPv4 route ever matched. */
	emit(img, FFU_ATOMIC_APPLY, FFU_APPLY_CAM);
	emit(img, FFU_ATOMIC_APPLY, FFU_APPLY_BST);
	return img->n <= sizeof img->addr / sizeof img->addr[0] ? 0 : -1;
}

int fm_ffu_own_load(struct fm6000 *d, const struct fm_ffu_image *img, unsigned *written)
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
